#pragma once

#include "../util/Cpu.hpp"
#include "../util/SpinMutex.hpp"
#include "RecordText.hpp"
#include "SharedMemory.hpp"

#include <atomic>
#include <compare>
#include <concepts>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <vector>

/// Symbols: records (Record.hpp) kept in a table for the whole run, e.g. instruments or venues. The engine creates one
/// table for each symbol type of the config, with a capacity (number of symbols) and the capacities of the arrays of
/// each symbol. getIndex() gives the ID of a symbol: a new one the first time, then always the same one.
///
/// A symbol type adds attributes to its parent, which is its first field h. A base symbol has no h. MainSymbol, a name
/// of up to 64 characters, is the usual base:
///
///   struct StockSym {
///     NN_SYM("equity.Stock", 1)                                 // SYM_TYPE, SYM_ID, SYM_VERSION, SYM_DIMS
///     native::engine::MainSymbol h;                             // the parent, first
///     uint32_t currency;
///     uint32_t lotSize;
///   };
///
///   SymbolId aapl = engine.getSymbolTable<StockSym>().getIndex(StockSym{.h = MainSymbol::of("AAPL")});
///   SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();  // the same table, seen as its parent
///
/// hash() and operator== tell symbols apart, and look at the same fields. A type without them has those of its parent.
/// A vector symbol (NN_VSYM, after h) writes its own operator==: the descriptors differ between the table and the
/// symbol given to getIndex(). Only one type of a hierarchy declares arrays; its derived types have them through h.

namespace native::engine {

using SymbolId = uint64_t;
inline constexpr SymbolId UndefinedSymbol = std::numeric_limits<SymbolId>::max();

/// What a node that gets symbols from another process (a publisher of the network, an instance in shared memory, a
/// database) does with a symbol that our table doesn't have: its param unknownSymbols
enum class UnknownSymbols : uint8_t {
  Add,    ///< adds it to our table, as the other process has it (the default)
  Ignore, ///< drops the messages that name it, counted
  Fail,   ///< fails the engine (Engine::fail()) at the first message that names it
};

/// A struct declared with NN_SYM() or NN_VSYM()
template <typename T>
concept IsSymbolLayout = requires {
  { T::SYM_ID } -> std::convertible_to<TypeId>;
  { T::SYM_VERSION } -> std::convertible_to<uint32_t>;
  { T::SYM_DIMS } -> std::convertible_to<uint32_t>;
} && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

/// The parent of a derived symbol: the type of its first field h
template <typename T> using ParentSymbol = std::remove_cvref_t<decltype(std::declval<const T &>().h)>;

template <typename T>
concept HasParentSymbol = requires(const T &symbol) { symbol.h; } && IsSymbolLayout<ParentSymbol<T>>;

template <typename T>
concept HasOwnIdentity = requires(const T &a, const T &b) {
  { a.hash() } -> std::convertible_to<uint64_t>;
  { a == b } -> std::convertible_to<bool>;
};

/// T or a parent has hash() and operator==
template <typename T> constexpr bool hasIdentity() {
  if constexpr (HasOwnIdentity<T>) {
    return true;
  } else if constexpr (HasParentSymbol<T>) {
    return hasIdentity<ParentSymbol<T>>();
  } else {
    return false;
  }
}

/// A symbol type: NN_SYM() or NN_VSYM(), and hash() and operator== of its own or of a parent
template <typename T>
concept IsSymbol = IsSymbolLayout<T> && hasIdentity<T>();

/// The hash() of the symbol, or of its parent
template <IsSymbol T> uint64_t symbolHash(const T &symbol) {
  if constexpr (HasOwnIdentity<T>) {
    return uint64_t(symbol.hash());
  } else {
    return symbolHash(symbol.h);
  }
}
template <IsSymbol T> bool symbolEqual(const T &a, const T &b) {
  if constexpr (HasOwnIdentity<T>) {
    return bool(a == b);
  } else {
    return symbolEqual(a.h, b.h);
  }
}

template <IsSymbol T> constexpr TypeId identityOf() {
  if constexpr (HasOwnIdentity<T>) {
    return T::SYM_ID;
  } else {
    return identityOf<ParentSymbol<T>>();
  }
}

template <IsSymbol T> constexpr RecordInfo makeSymInfo();

/// The layout of a symbol type, a constant
template <IsSymbol T> inline constexpr RecordInfo SymInfo = makeSymInfo<T>();

template <IsSymbol T> constexpr RecordInfo makeSymInfo() {
  RecordInfo info = makeRecordInfo<T, T::SYM_DIMS>(T::SYM_ID, T::SYM_TYPE, T::SYM_VERSION);
  info.identity = identityOf<T>();
  info.symbolHash = [](const void *symbol) { return symbolHash(*static_cast<const T *>(symbol)); };
  info.symbolEqual = [](const void *a, const void *b) {
    return symbolEqual(*static_cast<const T *>(a), *static_cast<const T *>(b));
  };
  if constexpr (HasParentSymbol<T>) {
    using Parent = ParentSymbol<T>;
    static_assert(IsSymbol<Parent>, "the parent h is a symbol type");
    static_assert(offsetof(T, h) == 0, "the parent h is the first field");
    const RecordInfo &parent = SymInfo<Parent>;
    info.parent = &parent;
    if (parent.dims > 0) {
      static_assert(T::SYM_DIMS == 0 || Parent::SYM_DIMS == 0, "only one type of a hierarchy declares arrays");
      info.dims = parent.dims;
      info.elemSize = parent.elemSize;
      info.dimName = parent.dimName;
      info.elemFields = parent.elemFields;
      info.dimsOffset = parent.dimsOffset; // h is at 0
    }
  }
  // No defaults: the levels that a table hasn't filled are 0, which tells them from the filled ones
  info.defaults = nullptr;
  info.elemDefaults = {};
  return info;
}

template <IsSymbol T> const RecordInfo &symInfo() { return SymInfo<T>; }

template <IsSymbol T> struct RecordInfoOf<T> {
  static const RecordInfo &get() { return SymInfo<T>; }
};

/// A field that names a symbol of the table of T, or of a type derived from T, without its fields: its ID, 8 bytes.
/// NN_FIELDS declares T::Id, this type. Made from a SymbolId or assigned one, UndefinedSymbol by default, compared
/// with another of its type; read its ID in id.
///
///   struct OrderRequestMsg {
///     NN_MSG("trading.OrderRequest", 1)
///     uint64_t orderId;
///     RiskFlowSym::Id riskFlow;   // its parameters, kept once in their table
///     NN_FIELDS(OrderRequestMsg, orderId, riskFlow)
///   };
///   request.riskFlow = flows.getIndex(flow);
///   const RiskFlowSym *flow = flows.get(request.riskFlow.id);   // nullptr for UndefinedSymbol
///
/// A symbol that names its own table writes SymbolIdOf<T>: T::Id is declared after its fields. A record made from
/// bytes has their value, as its other fields. A field that an older version of a message doesn't have gets its
/// default when the message is converted: UndefinedSymbol.
///
/// The text forms (RecordText.hpp) write the symbol's text (symbolText()) when they have the tables of an engine
/// (Engine::symbolTables()), else its ID. PgPublisher writes its name, or fields of the symbol. An ID is one of this
/// process: network nodes, the ShmSubscriber with symbols and an LVC with from write the reader's IDs.
template <typename T> struct SymbolIdOf {
  SymbolId id = UndefinedSymbol;

  constexpr SymbolIdOf() = default;
  constexpr explicit SymbolIdOf(SymbolId symbol) : id(symbol) {}
  /// A SymbolId only: a template, so that field = {} is the default, UndefinedSymbol, not the ID 0
  template <std::same_as<SymbolId> I> constexpr SymbolIdOf &operator=(I symbol) {
    id = symbol;
    return *this;
  }
  constexpr auto operator<=>(const SymbolIdOf &) const = default;

  static constexpr bool SYMBOL_ID_OF = true;
  static const RecordInfo &symbolType() {
    static_assert(IsSymbol<T>, "a SymbolIdOf names a symbol type");
    return SymInfo<T>;
  }
};

/// The level of a symbol layout, or of its parents, with this type ID: nullptr if none
inline const RecordInfo *symbolLevel(const RecordInfo &info, TypeId id) {
  for (const RecordInfo *level = &info; level != nullptr; level = level->parent) {
    if (level->id == id) {
      return level;
    }
  }
  return nullptr;
}

/// The symbols of one type, allocated once: capacity slots of the same size.
///
/// Any thread can add symbols and look them up. Looking up a symbol that is there takes no lock: the index never grows
/// and loses no entry, and an entry gets its ID (release) after the symbol and its hash are written. Adding a new
/// symbol takes a SpinMutex, which only the threads that add symbols wait for.
///
/// The fields of a symbol are filled once, level by level: a key of a parent type (or an older version) fills the
/// first bytes of the struct, since a parent is the first field h and versions add fields at the end. The first key
/// that is longer than what a symbol has filled fills the rest (under the SpinMutex), and later keys don't change it.
/// filled(id) is the bytes filled, set (release) after they are written.
class SymbolStore {
public:
  using Equal = bool (*)(const void *a, const void *b);
  /// Fills a new symbol before its ID is visible to other threads
  using Fill = void (*)(void *slot, const void *context);

  /// With shm, the slots are in its segment "symbols.<type>" (ShmKind::Symbols), which other processes read: a new
  /// symbol is written there, then the size of the table.
  SymbolStore(const RecordInfo &info, uint64_t capacity, const uint32_t *maxDims, SharedMemory *shm = nullptr);
  ~SymbolStore();

  const RecordInfo &info() const { return _info; }
  /// Symbols with an ID: each of them is fully written
  uint64_t size() const { return _size.load(std::memory_order_acquire); }
  /// Those that find() finds: the symbols below it. The last one of size() is in the index a moment later, after its
  /// ID is given: a lookup that misses it may count it only once indexed() does.
  uint64_t indexed() const { return _indexed.load(std::memory_order_acquire); }
  uint64_t capacity() const { return _capacity; }
  uint64_t slotSize() const { return _slotSize; }
  uint32_t maxDim(uint32_t k) const { return _maxDims[k]; }

  void *slot(SymbolId id) { return _data + id * _slotSize; }
  const void *slot(SymbolId id) const { return _data + id * _slotSize; }
  /// The segment of the table, if in shared memory
  const ShmSegment *segment() const { return _segment.mapped() ? &_segment : nullptr; }

  /// ID of the symbol equal to key, added if there is none. key is a struct of keySize bytes: the table's type, an
  /// older version or a parent. A new symbol gets its fields, the others 0; a symbol that is there gets the fields it
  /// didn't have filled yet, and keeps those it has: a key with other values for them is logged (logger "symbols"), a
  /// warning once per symbol and key size. UndefinedSymbol when the table is full. From any thread.
  SymbolId intern(const void *key, uint32_t keySize, uint64_t hash, Equal equal, Fill fill = nullptr,
                  const void *fillContext = nullptr);
  /// Adds a symbol that comes from another process, maybe in another version or of another level of the hierarchy:
  /// fixedSize bytes of its struct are those of the table's type (all of them for the same type, else commonPrefix()),
  /// and the record's own filled() bytes are set; its arrays, which validRecord() checked, follow its struct. Fields
  /// the table's version doesn't have are dropped, those the record doesn't have or didn't fill are 0 and not filled.
  /// The arrays of a new symbol are copied up to the capacities of the table, when fixedSize holds their descriptors (a
  /// parent's struct has none); a symbol that is there keeps its own.
  /// key: a buffer of info().size bytes, aligned to 8.
  SymbolId internRecord(const void *record, uint32_t fixedSize, void *key, uint32_t filled = UINT32_MAX);
  /// internRecord() of a symbol that the table has: fills it the same way, but adds none. UndefinedSymbol for one that
  /// the table doesn't have (a node's unknownSymbols: ignore or fail).
  SymbolId fillRecord(const void *record, uint32_t fixedSize, void *key, uint32_t filled = UINT32_MAX);
  /// internRecord(), except for a record with other values than its symbol for fields the symbol filled: it changes
  /// nothing, not even the levels the symbol didn't fill, and differs is true. The rows of an outside source that
  /// changed a symbol (the SymbolSubscriber node). Still logged like intern() does.
  SymbolId internRecordIfSame(const void *record, uint32_t fixedSize, uint32_t filled, void *key, bool &differs);
  /// ID of the symbol equal to key, or UndefinedSymbol
  SymbolId find(const void *key, uint64_t hash, Equal equal) const;
  /// Bytes of the struct of a symbol that keys filled: the fields of its levels (and versions) up to there are set,
  /// and don't change anymore. id < size().
  uint32_t filled(SymbolId id) const { return std::atomic_ref<uint32_t>(_filled[id]).load(std::memory_order_acquire); }
  /// Copies the first size bytes of the struct of a symbol, without the bytes a fill may write meanwhile: those
  /// filled, the rest 0. The descriptors of the arrays are 0 in the copy (their offsets are from the slot): read the
  /// arrays in slot(). Returns filled(id). From any thread, id < size().
  uint32_t read(SymbolId id, void *out, uint32_t size) const;
  /// Keys that had other values than their symbol for fields it had filled: the warnings logged, one per symbol and
  /// key size
  uint64_t kept() const { return _keptCount.load(std::memory_order_relaxed); }

  /// The changes that SymbolChanges reads from the log: a reader further behind reads the whole table again
  static constexpr uint64_t ChangeLogSize = 4096;
  /// Symbols added and fills so far: each is a change, and the log keeps the IDs of the last ChangeLogSize of them.
  /// From any thread.
  uint64_t changes() const { return _changeCount.load(std::memory_order_acquire); }

private:
  friend class SymbolChanges;
  struct Entry {
    std::atomic<uint64_t> hash{0};
    std::atomic<SymbolId> id{UndefinedSymbol}; ///< UndefinedSymbol: empty
  };
  struct Probe {
    const Entry *entry; ///< of key, or the empty one where it would go; nullptr when the probe went around
    SymbolId id;        ///< the ID the probe read in it: UndefinedSymbol for an empty entry
  };
  Probe probe(const void *key, uint64_t hash, Equal equal) const;
  /// intern(), or with differs a key that differs from what its symbol filled changes nothing: *differs is then true
  SymbolId internKey(
      const void *key, uint32_t keySize, uint64_t hash, Equal equal, Fill fill, const void *fillContext, bool *differs);
  /// A key longer than what its symbol filled: fills the rest unless the key differs from what is filled
  NN_NOINLINE SymbolId fillIfSame(SymbolId id, const void *key, uint32_t size, bool &differs);
  /// Copies the bytes [begin, end) of the struct from key, without the descriptors of the arrays
  void copyFields(void *slot, const void *key, uint32_t begin, uint32_t end) const;
  /// Fills the bytes of a symbol from what it filled up to size, under _adding. Returns the bytes of the key that were
  /// filled before: min(size, filled before).
  uint32_t fillLocked(SymbolId id, const void *key, uint32_t size);
  /// The key has other values than the symbol for its fields after the identity, up to end: bytes the symbol has
  /// filled, which don't change anymore
  bool keptDiffers(SymbolId id, const void *key, uint32_t end) const;
  /// Logs the fields of keptDiffers(), once per symbol and key size
  NN_NOINLINE NN_COLD void warnKept(SymbolId id, const void *key, uint32_t size);
  /// A change of a symbol, an add or a fill, under _adding: its ID in the log, before the change
  void beginChange(SymbolId id);
  /// After the change: readers read its entry
  void endChange() { _changeCount.store(_changeCount.load(std::memory_order_relaxed) + 1, std::memory_order_release); }

  RecordInfo _info;
  std::array<uint32_t, MaxDims> _maxDims{};
  uint64_t _capacity;
  uint64_t _slotSize;
  std::atomic<uint64_t> _size{0};
  std::atomic<uint64_t> _indexed{0}; // after the entries of the index
  std::byte *_data;
  std::unique_ptr<uint64_t[]> _local;
  ShmSegment _segment;
  std::atomic<uint64_t> *_sharedSize = nullptr; // in the segment
  std::unique_ptr<Entry[]> _index;              // open addressing, hash -> id, never resized
  uint64_t _mask = 0;
  uint32_t *_filled = nullptr; // per symbol (atomic_ref), in the segment with shm
  std::unique_ptr<uint32_t[]> _localFilled;
  // The smallest filled() of the symbols: a key no longer than it fills nothing, without a look at its symbol. Only
  // decreases, before the entry of the symbol gets its ID (release).
  std::atomic<uint32_t> _minFilled;
  // min(_minFilled, _identitySize): a key no longer than it, e.g. a name, has nothing to fill or compare. The same
  // order as _minFilled.
  std::atomic<uint32_t> _quiet;
  uint32_t _identitySize; // bytes of the level that tells symbols apart: written before the ID, never changed
  uint32_t _dimsBegin;    // the descriptors of the arrays, which a key doesn't fill: UINT32_MAX without arrays
  uint32_t _dimsEnd;
  struct Kept; // the warnings of keys that differ from what is filled
  std::unique_ptr<Kept> _kept;
  std::atomic<uint64_t> _keptCount{0};
  std::unique_ptr<std::atomic<SymbolId>[]> _changeLog; // the IDs of the last ChangeLogSize changes
  // The threads that add a symbol, or fill one: on its own line, which lookups (_index, _mask, _quiet...) don't share
  alignas(util::CacheLineSize) util::SpinMutex _adding;
  // Written under _adding: the changes in the log, and the change being made, whose entry may have replaced one that a
  // reader reads (SymbolChanges::poll)
  std::atomic<uint64_t> _changeCount{0};
  std::atomic<uint64_t> _changeClaim{0};
};

/// A symbol of a table that was added, or more of whose levels were filled
struct SymbolChange {
  SymbolId id;
  uint32_t filled; ///< SymbolStore::filled(id) when it was read
};

/// Reads the changes of a table on one thread, e.g. to publish them (SymbolPublisherNode): each symbol when it is
/// added, then again each time more of its levels are filled (two fills between polls come as one), first the symbols
/// in the table when it is created. It takes no lock, and costs the threads that add and fill symbols nothing: they
/// write the log of the table anyway. A reader that falls more than SymbolStore::ChangeLogSize changes behind reads the
/// whole table again (rescans()), and gets each symbol that changed meanwhile, as it is now.
class SymbolChanges {
public:
  explicit SymbolChanges(const SymbolStore &store);

  /// The next changes, at most out.size() of them: returns how many it put in out
  size_t poll(std::span<SymbolChange> out);
  /// Times it fell behind the log and read the whole table again
  uint64_t rescans() const { return _rescans; }

private:
  void rescan();
  /// Whether the symbol changed since it was last given: then its change
  bool take(SymbolId id, SymbolChange &change);

  const SymbolStore *_store;
  uint64_t _next = 0;     // the next change of the log to read
  SymbolId _scanNext = 0; // the symbols [_scanNext, _scanEnd) are still to be read, after a rescan()
  SymbolId _scanEnd = 0;
  uint64_t _rescans = 0;
  std::vector<uint32_t> _given; // filled(id) of each symbol when it was last given, UINT32_MAX if never
};

namespace detail {

/// The names of the columns (the alias in a symbol) whose values differ between two records of their type, in their
/// bytes [begin, end): "currency, lotSize". A text ends at its first 0. Empty when only padding differs.
std::string
differentFields(std::span<const RecordColumn> columns, const void *a, const void *b, uint32_t begin, uint32_t end);

} // namespace detail

/// Why a table of store can't be seen as T, or empty: T is not its type or a parent of it, T is a newer version than
/// the table (the config), or T has another hash() than the table
template <IsSymbol T> std::string symbolViewError(const RecordInfo &store) {
  const RecordInfo &view = symInfo<T>();
  const RecordInfo *level = symbolLevel(store, view.id);
  if (level == nullptr) {
    return std::string(store.type) + " is not a " + std::string(view.type);
  }
  if (view.version > level->version || !readsAsIs(*level, view)) {
    return describeRecord(view) + " is newer than the version of the table, " + describeRecord(*level);
  }
  if (view.identity != store.identity) {
    return std::string(store.type) + " tells its symbols apart with the hash() of " +
           std::string(symbolLevel(store, store.identity)->type) + ", " + std::string(view.type) + " with another";
  }
  return {};
}

/// The table of symbol type T, a view of the store of the engine. The store has the version of the config; T may be an
/// older version, or a parent type, which read the symbols as they are.
template <IsSymbol T> class SymbolTable {
public:
  /// Throws std::logic_error if T can't see the store (symbolViewError)
  explicit SymbolTable(SymbolStore &store) : _store(&store) {
    if (std::string error = symbolViewError<T>(store.info()); !error.empty()) {
      throw std::logic_error(error);
    }
  }

  /// ID of the symbol: a new one the first time, then the same one. The fields of the struct are copied, the arrays
  /// get the capacities of the config and are filled with at(id). Fields of a derived type stay 0 until a getIndex()
  /// of that type fills them: the first one does, later ones keep them. UndefinedSymbol when the table is full.
  SymbolId getIndex(const T &symbol) { return _store->intern(&symbol, sizeof(T), symbolHash(symbol), &equal); }
  /// ID of the symbol, or UndefinedSymbol
  SymbolId find(const T &symbol) const { return _store->find(&symbol, symbolHash(symbol), &equal); }

  /// A symbol of the table: id < size(). The fields of the levels of T that no getIndex() filled yet are 0, and the
  /// first getIndex() of such a level may write them while they are read: a data race. Read them once filled(id) is
  /// true, or after a getIndex() of T on this thread; read() gives a copy without the race. Fill the arrays on the
  /// thread that added the symbol, before it gives the ID to others.
  T &at(SymbolId id) { return *static_cast<T *>(_store->slot(id)); }
  const T &at(SymbolId id) const { return *static_cast<const T *>(_store->slot(id)); }
  /// nullptr for an ID that is not in the table
  T *get(SymbolId id) { return id < _store->size() ? &at(id) : nullptr; }
  /// The fields of T are filled: set by a getIndex() of T, or of a derived type. id < size().
  bool filled(SymbolId id) const { return _store->filled(id) >= sizeof(T); }
  /// A copy of a symbol that doesn't race with the fill of a level, from any thread: the fields of the levels filled,
  /// the others 0. The arrays are not in the copy, which has no elements: read them with at(). id < size().
  T read(SymbolId id) const {
    T copy;
    _store->read(id, &copy, sizeof(T));
    return copy;
  }

  uint64_t size() const { return _store->size(); }
  uint64_t capacity() const { return _store->capacity(); }
  SymbolStore &store() { return *_store; }

private:
  static bool equal(const void *a, const void *b) {
    return symbolEqual(*static_cast<const T *>(a), *static_cast<const T *>(b));
  }
  SymbolStore *_store;
};

} // namespace native::engine

/// First in a symbol without arrays: NN_SYM("venue", 1). The name is the type of the config, and gives the ID.
#define NN_SYM(Type, Version) NNI_RECORD(SYM, Type, Version)

/// First in a symbol with arrays, one (ElementType, name) for each, at most 8. Declares the descriptors dims[] and a
/// method name() for each array.
#define NN_VSYM(Type, Version, ...) NNI_VRECORD(SYM, Type, Version, __VA_ARGS__)

namespace native::engine {

/// The usual base symbol: a name of up to 64 characters, which tells symbols apart. Registered in every Registry.
struct MainSymbol {
  NN_SYM("main", 1)
  char name[64]; ///< ends at its first 0, or after 64 characters

  std::string_view nameView() const { return {name, strnlen(name, sizeof(name))}; }
  /// False if the name is longer than 64 characters
  bool setName(std::string_view text) {
    if (text.size() > sizeof(name)) {
      return false;
    }
    std::memset(name, 0, sizeof(name));
    std::memcpy(name, text.data(), text.size());
    return true;
  }
  /// Throws std::length_error for a name longer than 64 characters
  static MainSymbol of(std::string_view text) {
    MainSymbol symbol{};
    if (!symbol.setName(text)) {
      throw std::length_error("a symbol name has 64 characters at most: " + std::string(text));
    }
    return symbol;
  }

  uint64_t hash() const { return hashText(nameView()); }
  bool operator==(const MainSymbol &other) const { return nameView() == other.nameView(); }
  NN_FIELDS(MainSymbol, name)
};

/// The symbol tables of a process, for the symbol ID fields of records in their text forms: Engine::symbolTables()
class SymbolTables {
public:
  /// The table of a symbol type, or the only table of a type derived from it: nullptr if there is none
  virtual const SymbolStore *find(const RecordInfo &type) const = 0;

protected:
  ~SymbolTables() = default;
};

/// The text of a symbol for logs and tools: the name of a MainSymbol or of a type derived from it, else the JSON
/// (NN_FIELDS) of the level that tells symbols apart, else empty. Both are written before the symbol has an ID, and
/// don't change: the fields of the other levels may be filled while they are read.
inline std::string symbolName(const RecordInfo &info, const void *symbol) {
  if (symbolLevel(info, MainSymbol::SYM_ID) != nullptr) {
    // MainSymbol is the first field of every symbol derived from it
    return std::string(static_cast<const MainSymbol *>(symbol)->nameView());
  }
  const RecordInfo *identity = symbolLevel(info, info.identity);
  const RecordInfo &level = identity != nullptr ? *identity : info;
  return level.fields != nullptr ? toJson(level, symbol) : std::string();
}

/// The ID of a symbol from its text, e.g. in a URL: the name of a MainSymbol in a table whose symbols MainSymbol tells
/// apart (main, or a type derived from it), else the ID in decimal. UndefinedSymbol if there is none.
SymbolId findSymbolText(const SymbolStore &store, std::string_view text);
/// The text findSymbolText() reads back: the name, else the ID in decimal
std::string symbolText(const SymbolStore &store, SymbolId id);

/// The bytes of the symbols of another instance's table in shared memory that a table of type `ours` reads:
/// commonPrefix() of its levels, from the type alone in segments of older builds. 0 when none, or levels that are not
/// valid.
uint32_t sharedPrefix(const ShmSegment &symbols, const RecordInfo &ours);
/// Whether the symbols of another instance's table are of a type, or of a type derived from it (its levels)
bool symbolsOfType(const ShmSegment &symbols, TypeId type);
/// The bytes at the start of a symbol that tell it apart: the struct of its identity type (info.identity)
uint32_t identitySize(const RecordInfo &info);

} // namespace native::engine
