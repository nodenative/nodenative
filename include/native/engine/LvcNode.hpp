#pragma once

#include "../util/LastValueCache.hpp"
#include "MessageFilter.hpp"
#include "Node.hpp"
#include "SharedMemory.hpp"

#include <atomic>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace native::engine {

class LvcNode;

namespace detail {

/// With from (LvcNode): the symbols of one run of the other instance, and the remote ID of each local symbol
class LvcRemoteSymbols {
public:
  /// The remote ID of a local symbol (< capacity of the local table), UndefinedSymbol if the instance doesn't have it
  SymbolId remote(SymbolId local) const {
    const uint64_t entry = _map[local].load(std::memory_order_acquire);
    if ((entry & Found) != 0) [[likely]] {
      return entry & ~Found;
    }
    // Not found when the instance had entry symbols: it has no more of them, or the new ones are looked at once
    if (_size->load(std::memory_order_acquire) == entry) {
      return UndefinedSymbol;
    }
    return resolve(local);
  }

private:
  friend class engine::LvcNode;
  static constexpr uint64_t Found = uint64_t(1) << 63;
  SymbolId resolve(SymbolId local) const;

  SymbolStore *_store = nullptr; // the local table
  ShmSegment _segment;           // its table
  const std::atomic<uint64_t> *_size = nullptr;
  uint64_t _capacity = 0, _slotSize = 0;
  uint32_t _recordSize = 0;
  // Local ID -> Found | remote ID, or the size of its table when it was not found
  std::unique_ptr<std::atomic<uint64_t>[]> _map;
  // The cold path: its symbols looked at, by hash
  mutable util::SpinMutex _lock;
  mutable uint64_t _scanned = 0;
  mutable std::unordered_multimap<uint64_t, SymbolId> _index;
  mutable std::vector<uint64_t> _key;
};

/// With from: the cells of a message name in one run of the other instance
struct LvcRemoteCells {
  ShmSegment segment;
  std::unique_ptr<util::LastValueCache> cache;
  std::optional<util::LastValueCache::Subscriber> reader;
  const LvcRemoteSymbols *symbols;
  uint64_t cells;
};

/// With from: a message name of the other instance, whose cells change when it runs again
struct LvcRemoteName {
  static constexpr uint32_t ReadAttempts = 100000; // then its publisher is taken for dead in the middle of a write

  util::LastValueCache::Value read(SymbolId local, void *buffer, uint32_t capacity) const {
    const LvcRemoteCells *cells = current.load(std::memory_order_acquire);
    const SymbolId remote = cells->symbols->remote(local);
    if (remote >= cells->cells) {
      return {0, 0};
    }
    const auto value = cells->reader->tryRead(uint32_t(remote), buffer, capacity, ReadAttempts);
    return value.size == UINT32_MAX ? util::LastValueCache::Value{0, 0} : value;
  }
  uint64_t version(SymbolId local) const {
    const LvcRemoteCells *cells = current.load(std::memory_order_acquire);
    const SymbolId remote = cells->symbols->remote(local);
    return remote < cells->cells ? cells->reader->version(uint32_t(remote)) : 0;
  }

  std::string name;
  TypeId type = 0;
  uint32_t typeVersion = 0, dims = 0, valueSize = 0;
  std::atomic<const LvcRemoteCells *> current{nullptr}; // never null after the start
};

} // namespace detail

/// What LvcSubscriber::get() found
enum class LvcReadStatus {
  Ok,    ///< the latest message of the symbol
  Unset, ///< nothing was published for the symbol (or the symbol is not in the table)
};

/// A node's reader of one message name in a last value cache node (Engine::addLvcSubscriber): get() copies the latest
/// message of a symbol. It never waits for a publisher and never writes shared memory; messages replaced before it
/// reads are missed. Move only.
class LvcSubscriber {
public:
  using ReadStatus = LvcReadStatus;

  LvcSubscriber() = default;
  LvcSubscriber(LvcSubscriber &&other) noexcept;
  LvcSubscriber &operator=(LvcSubscriber &&other) noexcept;
  ~LvcSubscriber() { reset(); }

  /// Copies the latest message of a symbol into msg and returns its version: it increases with each message of the
  /// symbol, 0 when there is none (status Unset). The copy is checked against the version of the cell before and after
  /// it, and made again if a publisher wrote meanwhile: msg is only valid once get() returns. T is the type of the
  /// message name, in its version or an older one; a vector message is read with read(). After the engine started.
  template <IsMessage T> uint64_t get(SymbolId symbol, T &msg, ReadStatus *status = nullptr) const {
    static_assert(T::MSG_DIMS == 0, "a vector message: read() it into a buffer of valueSize() bytes");
    if (T::MSG_ID != _id || T::MSG_VERSION > _version) [[unlikely]] {
      wrongType(msgInfo<T>());
    }
    return read(symbol, &msg, uint32_t(sizeof(T)), status);
  }

  /// Copies the latest message of a symbol into buffer, at most capacity bytes: the record in the version of the
  /// message name, its arrays compacted (capacity = count). buffer is aligned to 8 bytes.
  uint64_t read(SymbolId symbol, void *buffer, uint32_t capacity, ReadStatus *status = nullptr) const {
    util::LastValueCache::Value value{0, 0};
    if (symbol < _cells) [[likely]] {
      value =
          _from == nullptr ? _reader->read(uint32_t(symbol), buffer, capacity) : _from->read(symbol, buffer, capacity);
    }
    if (status != nullptr) {
      *status = value.version == 0 ? ReadStatus::Unset : ReadStatus::Ok;
    }
    return value.version;
  }

  /// The version of the latest message of a symbol, 0 if none: tells if it changed since the last get()
  uint64_t version(SymbolId symbol) const {
    if (symbol >= _cells) [[unlikely]] {
      return 0;
    }
    return _from == nullptr ? _reader->version(uint32_t(symbol)) : _from->version(symbol);
  }

  /// The message name
  const std::string &message() const { return _message; }
  /// The largest message, after the start: the buffer of read()
  uint32_t valueSize() const { return _valueSize; }
  const NodeBase *node() const { return _node; }
  /// nullptr once removed, or when the node of the cache is gone
  LvcNode *cache() const { return _lvc; }
  void reset();

private:
  friend class LvcNode;
  LvcSubscriber(LvcNode *lvc, NodeBase *node, std::string message);
  [[noreturn]] void wrongType(const MsgInfo &info) const;

  LvcNode *_lvc = nullptr;
  NodeBase *_node = nullptr;
  std::string _message;
  // From the start
  std::optional<util::LastValueCache::Subscriber> _reader;
  const detail::LvcRemoteName *_from = nullptr; // instead of _reader, with from
  uint64_t _cells = 0;
  TypeId _id = 0;
  uint32_t _version = 0;
  uint32_t _valueSize = 0;
};

/// Keeps the latest message of each symbol for message names that match a list, in a util::LastValueCache per name:
///
///   nodes:
///     - type: LVC
///       name: prices
///       params:
///         symbols: main                   # the symbol type: its table's capacity is the number of cells
///         messages: [Quotes, "/Status.*/"]
///         copies: 2                       # of each cell, 1 to 4 (default 2)
///         shm: true                       # the cells in shared memory (default false), see doc/engine/shm.md
///
/// When a message name that matches gets its first publisher (onRegisterMsg), the node subscribes to it: each message
/// published replaces the cell of its symbol, on the thread of its publisher. Nodes on other threads read cells with
/// Engine::addLvcSubscriber(). A message for a symbol outside the table is dropped.
///
/// When the engine starts (preStartReceive), it fails if no message name matched, no node subscribed, or a subscriber
/// reads a name it doesn't carry. A cell holds the largest message, with the capacities of its arrays. With publishers
/// on several threads, a publisher locks the cell (SpinMutex) while it writes; with one, nothing is locked.
///
/// With shm: true (and shm in the config), the cells of each name are in a segment "lvc.<node>.<message>" of the
/// shared memory of the instance, which other processes read: then the node needs no subscriber.
///
/// With from, the node keeps nothing: its readers read the cells of an LVC node of another instance on the same host,
/// in its shared memory (that node has shm: true), and nothing is published here:
///
///       params:
///         symbols: main                   # the local table: readers give its IDs
///         messages: [Quotes]              # optional: the names it routes to it (default: all)
///         from:
///           instance: md                  # the other instance (-i md)
///           node: prices                  # its LVC node
///           wait: 10s                     # optional: how long the start waits for it (default 0)
///           dir: /dev/shm                 # optional: where its shared memory is (default: this engine's)
///
/// At the start, after init(), it maps the names its readers read, with the types of the registry of this process, and
/// fails if the instance doesn't run, or doesn't keep them, when wait is over. A reader gives local symbol IDs: the
/// remote ID of each is looked up once, when it is first read, in a vector of the size of the local table. A symbol
/// the instance doesn't have reads Unset; when its table grows, the next read of such a symbol looks at the new
/// symbols. Nothing locks when the ID is known, and the cells are read as in the instance, without writing.
///
/// A thread of the node checks every second whether the instance stopped or runs again. While it is stopped, readers
/// read its last values. When it runs again, it maps its new cells and symbols (their IDs changed, the versions start
/// again) and switches the readers to them; the memory of the earlier run stays mapped until the node is gone.
class LvcNode : public NodeBase {
public:
  using ReadStatus = LvcReadStatus;

  LvcNode(Engine &engine, const NodeConfig &config);
  ~LvcNode() override;

  void onRegisterMsg(Dispatcher &dispatcher) override;
  void preStartReceive() override;
  void startReceive() override;
  void stopReceive() override;

  /// See Engine::addLvcSubscriber()
  LvcSubscriber addSubscriber(NodeBase &node, std::string_view message);

  const MessageFilter &filter() const { return _filter; }
  /// Cells per message name: the capacity of the symbol table
  uint64_t cells() const { return _cells; }
  uint32_t copies() const { return _copies; }
  /// The cells are in shared memory
  bool shared() const { return _shm; }
  /// It reads the LVC of another instance (from)
  bool remote() const { return _from != nullptr; }
  /// With from: whether the instance runs, and how many times it mapped it (1, and 1 more after each restart)
  bool attached() const { return _attached.load(std::memory_order_acquire); }
  uint64_t attaches() const { return _attaches.load(std::memory_order_relaxed); }
  /// The message names it carries, in the order they were registered (with from: that its readers read)
  std::vector<std::string> messages() const;
  /// The cache of a message name after the start, nullptr if it doesn't carry it (or with from)
  const util::LastValueCache *cache(std::string_view message) const;
  /// "lvc prices (symbols main, 1000 cells, 2 copies): Quotes published by feed, read by strategy, risk"
  std::string describe() const;

private:
  friend class LvcSubscriber;
  struct Cache {
    LvcNode *node;
    Dispatcher *dispatcher;
    ShmSegment segment;                        // with shm: the memory of lvc
    std::unique_ptr<util::LastValueCache> lvc; // from the start
    std::optional<util::LastValueCache::Publisher> publisher;
  };
  struct From;
  struct Run;
  static void forward(void *context, SymbolId symbol, const void *msg);
  void startShared(Cache &cache);
  Cache *find(std::string_view message);
  void startRemote();
  /// Maps a run of the instance, or says why it can't now. Throws for what waiting doesn't fix.
  std::string attach(bool first);
  bool runs(const Run &run) const;
  void watch();

  MessageFilter _filter;
  std::string _symbolType;
  uint64_t _cells;
  uint32_t _copies;
  bool _shm;
  std::deque<Cache> _caches;                 // stable: the dispatchers keep pointers to them
  std::vector<LvcSubscriber *> _subscribers; // alive
  // With from
  std::unique_ptr<From> _from;
  std::deque<detail::LvcRemoteName> _names; // stable: the readers keep pointers to them
  std::vector<std::unique_ptr<Run>> _runs;  // all of them: readers may still read an earlier one
  std::atomic<bool> _attached{false};
  std::atomic<uint64_t> _attaches{0};
};

} // namespace native::engine
