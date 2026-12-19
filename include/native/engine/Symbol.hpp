#pragma once

#include "Record.hpp"

#include <limits>
#include <memory>
#include <vector>

/// Symbols: records (Record.hpp) kept in a table for the whole run, e.g. instruments or venues. The engine creates one
/// table for each symbol type of the config, with a capacity (number of symbols) and the capacities of the arrays of
/// each symbol. getIndex() gives the ID of a symbol: a new one the first time, then always the same one.
///
///   #define APP_SYM_TYPES(X) X(Venue, "venue") X(Stock, "equity.Stock")
///   NN_SYM_TYPES(AppSym, 1, APP_SYM_TYPES)
///
///   struct VenueSym {
///     NN_SYM(AppSym::Venue, 1)                                  // SYM_ID, SYM_TYPE, SYM_VERSION, SYM_DIMS
///     char name[16];
///     uint64_t hash() const { return native::engine::hashText(name); }
///     bool operator==(const VenueSym &other) const { return std::strncmp(name, other.name, sizeof(name)) == 0; }
///   };
///
///   SymbolId bloomberg = engine.getSymbolTable<VenueSym>().getIndex(VenueSym{.name = "bloomberg"});
///
/// hash() and operator== must look at the same fields: the ones that tell the symbols apart. A vector symbol (NN_VSYM)
/// writes its own operator==: the descriptors differ between the table and the symbol given to getIndex().

namespace native::engine {

using SymbolId = uint64_t;
inline constexpr SymbolId UndefinedSymbol = std::numeric_limits<SymbolId>::max();

/// A struct declared with NN_SYM() or NN_VSYM(), with hash() and operator==
template <typename T>
concept IsSymbol = requires(const T &a, const T &b) {
  { T::SYM_ID } -> std::convertible_to<TypeId>;
  { T::SYM_VERSION } -> std::convertible_to<uint32_t>;
  { T::SYM_DIMS } -> std::convertible_to<uint32_t>;
  { a.hash() } -> std::convertible_to<uint64_t>;
  { a == b } -> std::convertible_to<bool>;
} && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

template <IsSymbol T> constexpr RecordInfo makeSymInfo() {
  return makeRecordInfo<T, T::SYM_DIMS>(T::SYM_ID, T::SYM_TYPE, T::SYM_VERSION);
}

template <IsSymbol T> const RecordInfo &symInfo() {
  static constexpr RecordInfo info = makeSymInfo<T>();
  return info;
}

/// The symbols of one type, allocated once: capacity slots of the same size
class SymbolStore {
public:
  using Equal = bool (*)(const void *a, const void *b);

  SymbolStore(const RecordInfo &info, uint64_t capacity, const uint32_t *maxDims);

  const RecordInfo &info() const { return _info; }
  uint64_t size() const { return _size; }
  uint64_t capacity() const { return _capacity; }
  uint64_t slotSize() const { return _slotSize; }
  uint32_t maxDim(uint32_t k) const { return _maxDims[k]; }

  void *slot(SymbolId id) { return reinterpret_cast<std::byte *>(_data.get()) + id * _slotSize; }
  const void *slot(SymbolId id) const { return reinterpret_cast<const std::byte *>(_data.get()) + id * _slotSize; }

  /// ID of the symbol equal to key, added if there is none. key is a struct of keySize bytes, which may be an older
  /// version than the table: the newer fields are 0. UndefinedSymbol when the table is full.
  SymbolId intern(const void *key, uint32_t keySize, uint64_t hash, Equal equal);
  /// ID of the symbol equal to key, or UndefinedSymbol
  SymbolId find(const void *key, uint64_t hash, Equal equal) const;

private:
  struct Entry {
    uint64_t hash;
    SymbolId id;
  };

  RecordInfo _info;
  std::array<uint32_t, MaxDims> _maxDims{};
  uint64_t _capacity;
  uint64_t _slotSize;
  uint64_t _size = 0;
  std::unique_ptr<uint64_t[]> _data;
  std::vector<Entry> _index; // open addressing, hash -> id
  uint64_t _mask = 0;
};

/// The table of symbol type T, a view of the store of the engine. The store has the newest version of the type known to
/// the process; T may be an older version, which reads the symbols as they are.
template <IsSymbol T> class SymbolTable {
public:
  explicit SymbolTable(SymbolStore &store) : _store(&store) {}

  /// ID of the symbol: a new one the first time, then the same one. The fields of the struct are copied, the arrays
  /// get the capacities of the config and are filled with at(id). UndefinedSymbol when the table is full.
  SymbolId getIndex(const T &symbol) { return _store->intern(&symbol, sizeof(T), uint64_t(symbol.hash()), &equal); }
  /// ID of the symbol, or UndefinedSymbol
  SymbolId find(const T &symbol) const { return _store->find(&symbol, uint64_t(symbol.hash()), &equal); }

  /// A symbol of the table: id < size()
  T &at(SymbolId id) { return *static_cast<T *>(_store->slot(id)); }
  const T &at(SymbolId id) const { return *static_cast<const T *>(_store->slot(id)); }
  /// nullptr for an ID that is not in the table
  T *get(SymbolId id) { return id < _store->size() ? &at(id) : nullptr; }

  uint64_t size() const { return _store->size(); }
  uint64_t capacity() const { return _store->capacity(); }
  SymbolStore &store() { return *_store; }

private:
  static bool equal(const void *a, const void *b) { return *static_cast<const T *>(a) == *static_cast<const T *>(b); }
  SymbolStore *_store;
};

} // namespace native::engine

/// Symbol types of an application: see NN_TYPES. A separate list from the messages.
#define NN_SYM_TYPES(Enum, First, LIST) NN_TYPES(Enum, First, LIST)

/// First in a symbol without arrays: NN_SYM(AppSym::Venue, 1)
#define NN_SYM(Type, Version) NNI_RECORD(SYM, Type, Version)

/// First in a symbol with arrays, one (ElementType, name) for each, at most 8. Declares the descriptors dims[] and a
/// method name() for each array.
#define NN_VSYM(Type, Version, ...) NNI_VRECORD(SYM, Type, Version, __VA_ARGS__)
