#pragma once

#include "../util/Cpu.hpp"
#include "../util/LastValueCache.hpp"
#include "../util/SpscRing.hpp" // detail::AlignedBytes
#include "MessageFilter.hpp"
#include "Node.hpp"
#include "RecordText.hpp"
#include "SharedMemory.hpp"

#include <atomic>
#include <deque>
#include <memory>
#include <new>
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
  SymbolId resolve(SymbolId local) const { return resolve(local, 0); }
  // depth: of the symbol ID fields of identities that led here
  SymbolId resolve(SymbolId local, uint32_t depth) const;
  SymbolId remoteAt(SymbolId local, uint32_t depth) const;

  const SymbolStore *_store = nullptr;  // the local table
  const ShmSegment *_segment = nullptr; // its table (in the run)
  const std::atomic<uint64_t> *_size = nullptr;
  uint64_t _capacity = 0, _slotSize = 0;
  uint32_t _recordSize = 0; // of its struct
  uint32_t _prefix = 0;     // of its struct, what our table reads: all of it, or the struct of a parent (levels)
  uint32_t _dims = 0;       // of our arrays whose descriptors the prefix has, to check them
  // The symbol ID fields of the identity, and the map of the table each names (nullptr if the instance has none): a
  // local key gets their remote IDs before it is looked for
  uint32_t _identity = 0;
  std::vector<SymbolIdPlace> _places;
  std::vector<const LvcRemoteSymbols *> _maps;
  // Local ID -> Found | remote ID, or the size of its table when it was not found
  std::unique_ptr<std::atomic<uint64_t>[]> _map;
  // The cold path: its symbols looked at, by hash
  mutable util::SpinMutex _lock;
  mutable uint64_t _scanned = 0;
  mutable std::unordered_multimap<uint64_t, SymbolId> _index;
  mutable std::vector<uint64_t> _key;
};

/// With from: the symbols of a table of one run of the other instance that symbol ID fields name, and the local ID of
/// each: the symbol of the local table with the same identity. Never added to the local table.
class LvcRemoteRefs {
public:
  /// The local ID of a remote symbol: UndefinedSymbol for UndefinedSymbol, and for a symbol that the local table
  /// doesn't have
  SymbolId local(SymbolId remote) const {
    if (remote >= _capacity) [[unlikely]] {
      return UndefinedSymbol;
    }
    const uint64_t entry = _map[remote].load(std::memory_order_acquire);
    if ((entry & Found) != 0) [[likely]] {
      return entry & ~Found;
    }
    // Not found when the index of the local table had entry - 1 symbols: looked at again once it has more
    if (entry == _store->indexed() + 1) {
      return UndefinedSymbol;
    }
    return resolve(remote, 0);
  }

private:
  friend class engine::LvcNode;
  static constexpr uint64_t Found = uint64_t(1) << 63;
  SymbolId resolve(SymbolId remote, uint32_t depth) const;
  SymbolId localAt(SymbolId remote, uint32_t depth) const;

  const SymbolStore *_store = nullptr; // the local table
  const std::byte *_slots = nullptr;   // its table, in a segment of the run
  const std::atomic<uint64_t> *_size = nullptr;
  uint64_t _capacity = 0, _slotSize = 0;
  uint32_t _identity = 0;                        // the bytes of a symbol that tell it apart, in both tables
  std::vector<SymbolIdPlace> _places;            // symbol ID fields in the identity, which name symbols too
  std::vector<const LvcRemoteRefs *> _maps;      // the map of each, nullptr when the instance has no table of it
  std::unique_ptr<std::atomic<uint64_t>[]> _map; // remote ID -> Found | local ID, local size + 1 if not found, 0
};

/// With from: the cells of a message name in one run of the other instance
struct LvcRemoteCells {
  /// A read of a record of an older version than the local message name: through a buffer of the thread, then
  /// convertRecord() into out, with the upgrade() of the local version. Cut to capacity when it doesn't fit. known: as
  /// in util::LastValueCache::Subscriber::readChanged().
  util::LastValueCache::Value
  readConverted(uint32_t remote, void *out, uint32_t capacity, uint64_t known = UINT64_MAX) const;
  /// The reads of slow, out of line: converted, or with symbol ID fields
  util::LastValueCache::Value readSlow(uint32_t remote, void *out, uint32_t capacity, uint64_t known) const {
    return slow == Slow::Refs ? readRefs(remote, out, capacity, known) : readConverted(remote, out, capacity, known);
  }
  /// A read, converted if older, whose symbol ID fields get the local IDs
  util::LastValueCache::Value readRefs(uint32_t remote, void *out, uint32_t capacity, uint64_t known) const;
  bool hasRefs() const { return !fixedRefs.empty() || !arrayRefs.empty(); }
  /// The symbol ID fields of the elements of the arrays of a record read into out, size bytes of it, whose struct has
  /// fixed bytes: the local IDs. end: where the struct's fields stop. Returns the misses.
  uint32_t translateArrays(void *out, uint32_t size, uint32_t fixed, uint32_t end) const;

  ShmSegment segment;
  std::unique_ptr<util::LastValueCache> cache;
  std::optional<util::LastValueCache::Subscriber> reader;
  const LvcRemoteSymbols *symbols;
  uint64_t cells;
  enum class Slow : uint8_t { No, Converted, Refs };
  Slow slow = Slow::No;                  ///< convertTo, or refs: readSlow() (next to what each read loads)
  const RecordInfo *convertTo = nullptr; ///< the local version of the name when the records of this run are older
  uint32_t version = 0, recordSize = 0;  ///< of the records of this run
  // The symbol ID fields of the records the readers get (in refsInfo), with the map of the table each names (nullptr
  // when the instance has no table of its type): each value of the struct, then the fields of the arrays' elements
  struct RefValue {
    uint32_t offset;
    const LvcRemoteRefs *map;
  };
  const RecordInfo *refsInfo = nullptr;
  std::vector<RefValue> fixedRefs;
  std::vector<SymbolIdPlace> arrayRefs;
  std::vector<const LvcRemoteRefs *> arrayMaps;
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
    if (cells->slow != LvcRemoteCells::Slow::No) [[unlikely]] {
      return cells->readSlow(uint32_t(remote), buffer, capacity, UINT64_MAX);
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
  uint32_t typeVersion = 0, dims = 0; // of the first run
  // What the readers get: the version of the first run, or the local one when it is newer (the reads convert), and
  // the size of its records
  uint32_t readVersion = 0, valueSize = 0;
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
  /// message name, its arrays compacted (capacity = count). buffer is aligned to 8 bytes. With from, the version of the
  /// other instance, or the local one when it is newer: its older records are converted, with upgrade().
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
  friend class LvcCycleCache;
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

/// An LvcSubscriber in cycles: the latest messages as one thread sees them in one cycle of its loop, like
/// util::LvcCycleCache. In a cycle, the first get() of a symbol copies its message if it changed since the last cycle
/// that read it, and the next ones return that copy: a symbol read several times costs one copy, one that didn't
/// change costs a load of its version.
///
///   void init() override { _quotes = LvcCycleCache(engine().addLvcSubscriber<StockSym>(this, "Quotes")); }
///   void onTimer() {
///     auto cycle = _quotes.begin();                      // the cycle ends with this guard
///     const QuoteMsg &eur = cycle.get<QuoteMsg>(eurusd);
///   }
///
/// The symbols are read when they are first asked for, at different moments. A message returned stays where it is
/// after its cycle, but the next cycle may change it: don't keep a reference across cycles. With from, a cycle reads
/// the run of the other instance that ran at begin(); when it runs again, the next cycle copies every symbol again,
/// since their versions start again. One thread uses it, after the engine started. It holds a copy of each symbol of
/// the table, from the first cycle: (cells + 1) * (32 + valueSize rounded up to 8) bytes.
class alignas(util::CacheLineSize) LvcCycleCache {
public:
  using ReadStatus = LvcReadStatus;

  /// A symbol as the cycle saw it: version 0 (and size 0) when nothing was published
  struct View {
    const void *data; ///< valueSize() bytes, aligned to 8: the record, its arrays compacted, then zeros or what an
                      ///< older, longer message left
    uint32_t size;    ///< the size published
    uint64_t version;
  };

  LvcCycleCache() = default;
  explicit LvcCycleCache(LvcSubscriber subscriber) : _subscriber(std::move(subscriber)) {}

private:
  struct Entry;

public:
  /// One cycle, from begin() to the end of its scope. Not copied, not moved.
  class Cycle {
  public:
    Cycle(const Cycle &) = delete;
    Cycle &operator=(const Cycle &) = delete;
    ~Cycle() { _cache.close(); }

    View get(SymbolId symbol) {
      const Entry &entry = fresh(symbol);
      return {entry.value(), entry.size, entry.version};
    }
    /// The latest message of a symbol, zeros with status Unset when there is none. T as in LvcSubscriber::get().
    template <IsMessage T> const T &get(SymbolId symbol, ReadStatus *status = nullptr) {
      static_assert(T::MSG_DIMS == 0, "a vector message: get(symbol) gives its record");
      static_assert(alignof(T) <= 8, "records are aligned to 8 bytes");
      if (T::MSG_ID != _id || T::MSG_VERSION > _version || sizeof(T) > _valueSize) [[unlikely]] {
        _cache._subscriber.wrongType(msgInfo<T>());
      }
      const Entry &entry = fresh(symbol);
      if (status != nullptr) {
        *status = entry.version == 0 ? ReadStatus::Unset : ReadStatus::Ok;
      }
      return *std::launder(reinterpret_cast<const T *>(entry.value()));
    }
    /// The version of the message of the cycle, 0 when there is none
    uint64_t version(SymbolId symbol) { return fresh(symbol).version; }
    /// True when the message of the cycle is newer than the one read in the last cycle that read the symbol (true at
    /// the first read of a symbol with a message, and after the instance of from ran again; with from, also when the
    /// local tables have since found a symbol that a symbol ID field of the message names)
    bool changed(SymbolId symbol) {
      const Entry &entry = fresh(symbol);
      return entry.version != entry.previous;
    }

  private:
    friend class LvcCycleCache;
    explicit Cycle(LvcCycleCache &cache)
        : _cache(cache), _entries(cache._entries.get()), _stride(cache._stride), _cells(cache._cells),
          _cycle(cache._cycle), _id(cache._subscriber._id), _version(cache._subscriber._version),
          _valueSize(cache._valueSize) {}

    // The entry of a symbol, read in this cycle. A symbol outside the table has the last entry: always zeros. Inlined:
    // a further read of a symbol in a cycle is a compare, the first one calls read().
    NN_ALWAYS_INLINE Entry &fresh(SymbolId symbol) {
      Entry &e = *reinterpret_cast<Entry *>(_entries + (symbol < _cells ? symbol : _cells) * _stride);
      if (e.cycle != _cycle) {
        if (symbol >= _cells) [[unlikely]] {
          return e;
        }
        _cache.read(e, symbol);
      }
      return e;
    }

    // Copies of what doesn't change during the cycle: the Cycle is a local of its caller, so they stay in registers
    // across the calls to read(), which could change the cache's own
    LvcCycleCache &_cache;
    std::byte *_entries;
    uint64_t _stride;
    uint64_t _cells;
    uint64_t _cycle;
    TypeId _id;
    uint32_t _version;
    uint32_t _valueSize;
  };

  /// Starts a cycle. Throws std::logic_error while another one is open, or before the engine started.
  Cycle begin() {
    const void *source = current();
    if (_open || source != _source || source == nullptr) [[unlikely]] {
      prepare();
    }
    _open = true;
    return Cycle(*this);
  }

  const LvcSubscriber &subscriber() const { return _subscriber; }
  /// The record of the message name, as LvcSubscriber::valueSize()
  uint32_t valueSize() const { return _valueSize; }
  /// The first reads of a symbol in a cycle that found it changed (and copied it), and those that found it unchanged
  uint64_t copies() const { return _copies; }
  uint64_t unchanged() const { return _unchanged; }

private:
  struct Entry {
    uint64_t cycle;    ///< the last cycle that read the symbol
    uint64_t version;  ///< of the record below
    uint64_t previous; ///< the version before the last cycle that read the symbol
    uint32_t size;
    uint32_t misses; ///< with from: symbol ID fields of the record that the local tables didn't have
    // then the record, valueSize rounded up to 8 bytes
    std::byte *value() { return reinterpret_cast<std::byte *>(this + 1); }
    const std::byte *value() const { return reinterpret_cast<const std::byte *>(this + 1); }
  };
  static_assert(sizeof(Entry) == 32);

  /// What the cycles read: the local cache, or with from the cells of the run of the other instance
  const void *current() const {
    return _subscriber._from != nullptr
               ? static_cast<const void *>(_subscriber._from->current.load(std::memory_order_acquire))
           : _subscriber._reader ? static_cast<const void *>(&_subscriber._reader->cache())
                                 : nullptr;
  }
  /// The entries for what the cycles read now, all to read again if it changed; or the error of begin()
  void prepare();
  void close() noexcept {
    ++_cycle;
    _open = false;
  }

  // The first read of a symbol in a cycle: copies its message if its version changed
  void read(Entry &e, SymbolId symbol);
  // With from: cells older than the local version, cells with symbol ID fields (maybe older too)
  void readConverted(Entry &e, SymbolId symbol);
  void readRefs(Entry &e, SymbolId symbol);
  void settle(Entry &e, util::LastValueCache::Value value);

  LvcSubscriber _subscriber;
  const detail::LvcRemoteCells *_remote = nullptr; // with from: the run that the cycles read
  const void *_source = nullptr;                   // current() when the entries were made
  uint64_t _cells = 0;
  uint64_t _stride = 0;
  uint32_t _valueSize = 0;
  uint64_t _cycle = 1; // entries start at cycle 0: not read yet
  uint64_t _copies = 0, _unchanged = 0;
  bool _open = false;
  util::detail::AlignedBytes _entries;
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
  /// The maps of the IDs of the symbol ID fields of the run's cells and of the identities of its symbols
  void mapSymbolIds(Run &run, const std::string &folder, const std::string &of);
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

template <IsMsgSymbol S> LvcSubscriber Engine::addLvcSubscriber(NodeBase *node, std::string_view message) {
  return addLvcSubscriber(node, message, msgSymbols<S>());
}

} // namespace native::engine
