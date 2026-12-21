#pragma once

#include "../util/LastValueCache.hpp"
#include "MessageFilter.hpp"
#include "Node.hpp"

#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

class LvcNode;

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
    if (symbol >= _cells) [[unlikely]] {
      if (status != nullptr) {
        *status = ReadStatus::Unset;
      }
      return 0;
    }
    const auto value = _reader->read(uint32_t(symbol), buffer, capacity);
    if (status != nullptr) {
      *status = value.version == 0 ? ReadStatus::Unset : ReadStatus::Ok;
    }
    return value.version;
  }

  /// The version of the latest message of a symbol, 0 if none: tells if it changed since the last get()
  uint64_t version(SymbolId symbol) const { return symbol < _cells ? _reader->version(uint32_t(symbol)) : 0; }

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
class LvcNode : public NodeBase {
public:
  using ReadStatus = LvcReadStatus;

  LvcNode(Engine &engine, const NodeConfig &config);
  ~LvcNode() override;

  void onRegisterMsg(Dispatcher &dispatcher) override;
  void preStartReceive() override;

  /// See Engine::addLvcSubscriber()
  LvcSubscriber addSubscriber(NodeBase &node, std::string_view message);

  const MessageFilter &filter() const { return _filter; }
  /// Cells per message name: the capacity of the symbol table
  uint64_t cells() const { return _cells; }
  uint32_t copies() const { return _copies; }
  /// The cells are in shared memory
  bool shared() const { return _shm; }
  /// The message names it carries, in the order they were registered
  std::vector<std::string> messages() const;
  /// The cache of a message name after the start, nullptr if it doesn't carry it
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
  static void forward(void *context, SymbolId symbol, const void *msg);
  void startShared(Cache &cache);
  Cache *find(std::string_view message);

  MessageFilter _filter;
  std::string _symbolType;
  uint64_t _cells;
  uint32_t _copies;
  bool _shm;
  std::deque<Cache> _caches;                 // stable: the dispatchers keep pointers to them
  std::vector<LvcSubscriber *> _subscribers; // alive
};

} // namespace native::engine
