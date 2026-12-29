#pragma once

#include "../util/Cpu.hpp"
#include "../util/NanoTime.hpp"
#include "Fields.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

/// Records are the data of messages (Msg.hpp) and symbols (Symbol.hpp): structs of plain data, so that they can be
/// copied, or cast from memory received from the network or shared memory. They can have methods.
///
/// A record type has a name, written in the struct (NN_MSG("trading.Order", 1)), and an ID computed from the name at
/// compile time (typeIdOf()): the same in every process and build, so it can be sent with the data.
///
/// A vector record has arrays after the struct, each aligned to 8 bytes, found through descriptors in the struct
/// (dims[], first in a message, after the parent in a derived symbol). Versions only add fields at the end of the
/// struct or of an element, and a new field means "not set" when it is 0.

namespace native::engine {

static_assert(std::endian::native == std::endian::little, "records are sent as they are in memory: little endian");

using TypeId = uint64_t;
inline constexpr uint32_t MaxDims = 8;
using util::NanoDuration;
using util::NanoTimestamp;
/// RecordInfo::timeOffset of a record without a field `NanoTimestamp time`
inline constexpr uint32_t NoTimeField = UINT32_MAX;

/// Where an array of a vector record is. offset is from the start of the record.
struct Dim {
  uint32_t offset;
  uint32_t count;
  uint32_t capacity;
  uint32_t elemSize;
};

/// Layout of one version of a record type
struct RecordInfo {
  TypeId id;
  std::string_view type;
  uint32_t version;
  uint32_t size; ///< of the struct, without the arrays
  uint32_t dims;
  std::array<uint32_t, MaxDims> elemSize;
  std::array<std::string_view, MaxDims> dimName;
  uint32_t dimsOffset = 0;                        ///< of the descriptors dims[] in the struct
  const RecordInfo *parent = nullptr;             ///< a derived symbol: the layout of its first field h
  TypeId identity = 0;                            ///< a symbol: the type whose hash() and operator== tell symbols apart
  uint32_t timeOffset = NoTimeField;              ///< of a field `NanoTimestamp time`, e.g. for a throttle
  FieldsFn fields = nullptr;                      ///< NN_FIELDS of the struct, for its text forms (RecordText.hpp)
  std::array<FieldsFn, MaxDims> elemFields{};     ///< NN_FIELDS of the elements of each array
  uint64_t (*symbolHash)(const void *) = nullptr; ///< a symbol: hash() of its identity, for any table
  bool (*symbolEqual)(const void *, const void *) = nullptr; ///< a symbol: operator== of its identity
  /// upgrade(fromVersion) of the struct, if it has one: sets the fields of a record converted from an older version
  /// that the older version doesn't have, after convertRecord() gave them their defaults
  void (*upgrade)(void *record, uint32_t fromVersion) = nullptr;
  /// T{}: the defaults of the fields (their member initializers, else 0), which convertRecord() gives to the fields
  /// that an older version doesn't have. nullptr: 0.
  const void *defaults = nullptr;
  std::array<const void *, MaxDims> elemDefaults{}; ///< the same for the elements of each array
};

namespace detail {
/// T{}, at run time: MSVC 19.52 evaluates a char array of a member initializer (char text[6] = "dflt") as zeros when it
/// initializes a constant, but not the other members. A call that isn't inlined isn't a constant.
template <typename T> NN_NOINLINE T defaultRecord() { return T{}; }
/// A record of T with the defaults of its fields: RecordInfo::defaults
template <typename T> inline const T DefaultOf = defaultRecord<T>();
} // namespace detail

/// The descriptors of the arrays of a record
inline Dim *dimsOf(const RecordInfo &info, void *record) {
  return reinterpret_cast<Dim *>(static_cast<std::byte *>(record) + info.dimsOffset);
}
inline const Dim *dimsOf(const RecordInfo &info, const void *record) {
  return reinterpret_cast<const Dim *>(static_cast<const std::byte *>(record) + info.dimsOffset);
}

constexpr uint64_t align8(uint64_t size) { return (size + 7) & ~uint64_t(7); }

/// Bytes for a record with these capacities, one for each array
constexpr uint64_t requiredSize(const RecordInfo &info, const uint32_t *capacities) {
  uint64_t size = align8(info.size);
  for (uint32_t k = 0; k < info.dims; ++k) {
    size += align8(uint64_t(capacities[k]) * info.elemSize[k]);
  }
  return size;
}

/// Gives the record the defaults of its fields (RecordInfo::defaults, else 0) and places its arrays, empty. False if
/// the buffer is too small.
bool initRecord(const RecordInfo &info, void *buffer, uint64_t bufferSize, const uint32_t *capacities);

/// Checks bytes received from outside the process before they are read as a record: the size of the sender's struct
/// (fixedSize), and every array inside the size. dims and dimsOffset are the same in all versions of a type. The buffer
/// must be aligned to 8 bytes.
bool validRecord(uint32_t dims, uint32_t dimsOffset, uint32_t fixedSize, const void *record, uint64_t size);

/// A reader of version `to` can read a record written as `from` as it is: `from` is the same or a newer version
bool readsAsIs(const RecordInfo &from, const RecordInfo &to);

/// The bytes from `from` to the end of the struct of a record of `to`, which an older version doesn't have: the
/// defaults of their fields (RecordInfo::defaults)
inline void setDefaults(const RecordInfo &to, void *record, uint32_t from) {
  auto *out = static_cast<std::byte *>(record) + from;
  if (to.defaults != nullptr) {
    std::memcpy(out, static_cast<const std::byte *>(to.defaults) + from, to.size - from);
  } else {
    std::memset(out, 0, to.size - from);
  }
}

namespace detail {
/// The arrays of convertRecord(), after the struct at offset: out of line
uint64_t convertArrays(const RecordInfo &to, const std::byte *in, std::byte *out, uint64_t offset);
} // namespace detail

/// Copies a record written with a struct of fromSize bytes in the layout of `to`. The arrays are compacted (capacity =
/// count), new fields have their defaults (RecordInfo::defaults). buffer holds at least requiredSize(to, counts).
/// Returns the size. Inline without arrays: a call would cost more than the copy.
inline uint64_t convertRecord(uint32_t fromSize, const RecordInfo &to, const void *record, void *buffer) {
  const auto *in = static_cast<const std::byte *>(record);
  auto *out = static_cast<std::byte *>(buffer);
  const uint32_t head = std::min(fromSize, to.size);
  std::memcpy(out, in, head);
  if (head < to.size) {
    setDefaults(to, out, head); // the fields that the older version doesn't have
  }
  const uint64_t fixed = align8(to.size);
  if (fixed > to.size) {
    std::memset(out + to.size, 0, fixed - to.size);
  }
  return to.dims == 0 ? fixed : detail::convertArrays(to, in, out, fixed);
}

/// The same for a record of version fromVersion: its new fields are then set by the upgrade() of `to` if fromVersion
/// is older and `to` has one. The arrays are in place: upgrade() can set the new fields of their elements too.
inline uint64_t
convertRecord(uint32_t fromSize, uint32_t fromVersion, const RecordInfo &to, const void *record, void *buffer) {
  const uint64_t size = convertRecord(fromSize, to, record, buffer);
  if (fromVersion < to.version && to.upgrade != nullptr) {
    to.upgrade(buffer, fromVersion);
  }
  return size;
}

/// Why two record layouts can't be versions of one type, or empty: one type with two IDs, one ID with two types,
/// different arrays or parents, a newer version that doesn't only add fields at the end
std::string versionConflict(const RecordInfo &a, const RecordInfo &b);

/// "type version N (size bytes)", for errors
std::string describeRecord(const RecordInfo &info);

/// A level of a symbol type: the type, then its parent (its first field h), up to the root. Each is the start of the
/// struct before it. Another process gives those of its table (network: in the Hello; shared memory: in the table's
/// segment), so that a table of another level of the hierarchy reads its symbols.
struct SymbolLevel {
  TypeId type;
  uint32_t version;
  uint32_t size; ///< of its struct
};
static_assert(sizeof(SymbolLevel) == 16);
inline constexpr uint32_t MaxSymbolLevels = 16;

/// The levels of a symbol type, from itself to the root
std::vector<SymbolLevel> symbolLevels(const RecordInfo &info);
/// The index in symbolLevels(info) of the type whose hash() and operator== tell the symbols apart (info.identity)
uint32_t identityLevel(const RecordInfo &info);

/// The bytes at the start of a symbol of another process's table, of the levels `theirs`, that a table of type `ours`
/// reads: the struct of the most detailed type both have, in the smaller of their two versions. identity: the type
/// that tells their symbols apart, or 0 when unknown (that of the common type here). 0 when they have no type in
/// common, or tell symbols apart with another type than ours: a table would merge symbols that the other keeps apart.
uint32_t commonPrefix(std::span<const SymbolLevel> theirs, TypeId identity, const RecordInfo &ours);

/// The ID of a record type: FNV-1a (64 bits) of its name, never 0. Two names with the same ID are refused by the
/// Registry.
constexpr TypeId typeIdOf(std::string_view type) {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (const char c : type) {
    hash = (hash ^ static_cast<unsigned char>(c)) * 0x100000001b3ULL;
  }
  return hash == 0 ? 1 : hash;
}

/// FNV-1a, for the hash() of symbols
constexpr uint64_t hashBytes(const void *data, size_t size, uint64_t hash = 0xcbf29ce484222325ULL) {
  const auto *bytes = static_cast<const unsigned char *>(data);
  for (size_t i = 0; i < size; ++i) {
    hash = (hash ^ bytes[i]) * 0x100000001b3ULL;
  }
  return hash;
}

/// Hash of a text, also of a char array that ends at its first 0
template <size_t N> constexpr uint64_t hashText(const char (&text)[N], uint64_t hash = 0xcbf29ce484222325ULL) {
  size_t size = 0;
  while (size < N && text[size] != 0) {
    ++size;
  }
  return hashBytes(text, size, hash);
}
inline uint64_t hashText(std::string_view text, uint64_t hash = 0xcbf29ce484222325ULL) {
  return hashBytes(text.data(), text.size(), hash);
}

/// Array of a vector record. Steps with the element size of the writer, which may be a newer version of E.
template <typename E, bool Const> class DimView {
public:
  using Base = std::conditional_t<Const, const std::byte, std::byte>;
  using DimT = std::conditional_t<Const, const Dim, Dim>;
  using Elem = std::conditional_t<Const, const E, E>;

  DimView(Base *record, DimT *dim) : _record(record), _dim(dim) {}

  uint32_t size() const { return _dim->count; }
  uint32_t capacity() const { return _dim->capacity; }
  bool empty() const { return _dim->count == 0; }
  Elem &operator[](uint32_t i) const {
    return *reinterpret_cast<Elem *>(_record + _dim->offset + uint64_t(i) * _dim->elemSize);
  }

  /// Adds an element with the defaults of its fields: E{}. nullptr when the array is full.
  E *push() const
    requires(!Const)
  {
    if (_dim->count >= _dim->capacity) {
      return nullptr;
    }
    std::byte *elem = _record + _dim->offset + uint64_t(_dim->count) * _dim->elemSize;
    if (_dim->elemSize == sizeof(E)) [[likely]] {
      std::memcpy(elem, &detail::DefaultOf<E>, sizeof(E)); // a copy of a known size: a few moves
    } else {
      // A record of another version: its elements are larger or smaller than E
      const uint32_t known = std::min<uint32_t>(_dim->elemSize, sizeof(E));
      std::memcpy(elem, &detail::DefaultOf<E>, known);
      std::memset(elem + known, 0, _dim->elemSize - known);
    }
    ++_dim->count;
    return reinterpret_cast<E *>(elem);
  }

  class iterator {
  public:
    iterator(const DimView *view, uint32_t i) : _view(view), _i(i) {}
    Elem &operator*() const { return (*_view)[_i]; }
    iterator &operator++() {
      ++_i;
      return *this;
    }
    bool operator==(const iterator &other) const { return _i == other._i; }

  private:
    const DimView *_view;
    uint32_t _i;
  };
  iterator begin() const { return iterator(this, 0); }
  iterator end() const { return iterator(this, size()); }

private:
  Base *_record;
  DimT *_dim;
};

/// Layout of a record type T with these constants
template <typename T, uint32_t Dims>
constexpr RecordInfo makeRecordInfo(TypeId id, std::string_view type, uint32_t version) {
  static_assert(std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>, "a record is plain data");
  static_assert(alignof(T) <= 8, "a record is aligned to 8 bytes at most");
  RecordInfo info{id, type, version, uint32_t(sizeof(T)), Dims, {}, {}};
  if constexpr (requires { requires std::same_as<std::remove_cv_t<decltype(T::time)>, NanoTimestamp>; }) {
    info.timeOffset = uint32_t(offsetof(T, time));
  }
  info.fields = fieldsFnOf<T>();
  if constexpr (requires(T &record, uint32_t fromVersion) { record.upgrade(fromVersion); }) {
    info.upgrade = [](void *record, uint32_t fromVersion) { static_cast<T *>(record)->upgrade(fromVersion); };
  }
  if constexpr (std::is_default_constructible_v<T>) {
    info.defaults = &detail::DefaultOf<T>;
  }
  if constexpr (Dims > 0) {
    info.dimsOffset = uint32_t(offsetof(T, dims));
    for (uint32_t k = 0; k < Dims; ++k) {
      info.elemSize[k] = T::ELEM_SIZES[k];
      info.dimName[k] = T::DIM_NAMES[k];
      info.elemFields[k] = T::ELEM_FIELDS[k];
      info.elemDefaults[k] = T::ELEM_DEFAULTS[k];
    }
  }
  return info;
}

/// Memory for one record with its arrays, allocated once
class RecordBuffer {
public:
  RecordBuffer(const RecordInfo &info, const uint32_t *capacities)
      : _size(requiredSize(info, capacities)), _data(std::make_unique<uint64_t[]>((_size + 7) / 8)) {
    initRecord(info, _data.get(), _size, capacities);
  }
  void *data() { return _data.get(); }
  const void *data() const { return _data.get(); }
  uint64_t size() const { return _size; }
  /// Empties the arrays
  void clear(const RecordInfo &info) {
    for (uint32_t k = 0; k < info.dims; ++k) {
      dimsOf(info, _data.get())[k].count = 0;
    }
  }

private:
  uint64_t _size;
  std::unique_ptr<uint64_t[]> _data;
};

} // namespace native::engine

// Implementation of the macros

#define NNI_NARGS(...) NNI_NARGS_(__VA_ARGS__, 8, 7, 6, 5, 4, 3, 2, 1, 0)
#define NNI_NARGS_(_1, _2, _3, _4, _5, _6, _7, _8, N, ...) N
#define NNI_CAT(a, b) NNI_CAT_(a, b)
#define NNI_CAT_(a, b) a##b
#define NNI_ELEM(E, F) E
#define NNI_FIELD(E, F) F

/// M(index, (Elem, field)) for each array
#define NNI_EACH(M, ...) NNI_CAT(NNI_EACH_, NNI_NARGS(__VA_ARGS__))(M, __VA_ARGS__)
#define NNI_EACH_1(M, a) M(0, a)
#define NNI_EACH_2(M, a, b) NNI_EACH_1(M, a) M(1, b)
#define NNI_EACH_3(M, a, b, c) NNI_EACH_2(M, a, b) M(2, c)
#define NNI_EACH_4(M, a, b, c, d) NNI_EACH_3(M, a, b, c) M(3, d)
#define NNI_EACH_5(M, a, b, c, d, e) NNI_EACH_4(M, a, b, c, d) M(4, e)
#define NNI_EACH_6(M, a, b, c, d, e, f) NNI_EACH_5(M, a, b, c, d, e) M(5, f)
#define NNI_EACH_7(M, a, b, c, d, e, f, g) NNI_EACH_6(M, a, b, c, d, e, f) M(6, g)
#define NNI_EACH_8(M, a, b, c, d, e, f, g, h) NNI_EACH_7(M, a, b, c, d, e, f, g) M(7, h)

#define NNI_ELEM_SIZE(K, T) uint32_t(sizeof(NNI_ELEM T)),
#define NNI_ELEM_FIELDS(K, T) ::native::engine::fieldsFnOf<NNI_ELEM T>(),
#define NNI_ELEM_HAS_FIELDS(K, T) ::native::engine::HasFields<NNI_ELEM T>,
#define NNI_ELEM_DEFAULTS(K, T) static_cast<const void *>(&::native::engine::detail::DefaultOf<NNI_ELEM T>),
#define NNI_DIM_NAME(K, T) NNI_DIM_NAME_(NNI_FIELD T)
#define NNI_DIM_NAME_(F) NNI_DIM_NAME__(F)
#define NNI_DIM_NAME__(F) std::string_view(#F),
#define NNI_ACCESSOR(K, T) NNI_ACCESSOR_(K, NNI_ELEM T, NNI_FIELD T)
#define NNI_ACCESSOR_(K, E, F)                                                                                         \
  static_assert(alignof(E) <= 8, "elements are aligned to 8 bytes at most");                                           \
  ::native::engine::DimView<E, false> F() { return {reinterpret_cast<std::byte *>(this), &dims[K]}; }                  \
  ::native::engine::DimView<E, true> F() const { return {reinterpret_cast<const std::byte *>(this), &dims[K]}; }

/// Constants P_TYPE, P_ID, P_VERSION, P_DIMS of a record without arrays. Type is the name, a string literal.
#define NNI_RECORD(P, Type, Version)                                                                                   \
  static constexpr std::string_view P##_TYPE = (Type);                                                                 \
  static_assert(!P##_TYPE.empty(), "a record type has a name");                                                        \
  static constexpr ::native::engine::TypeId P##_ID = ::native::engine::typeIdOf(P##_TYPE);                             \
  static constexpr uint32_t P##_VERSION = (Version);                                                                   \
  static constexpr uint32_t P##_DIMS = 0;

/// The same with arrays: the descriptors dims[] and a method for each array
#define NNI_VRECORD(P, Type, Version, ...)                                                                             \
  static constexpr std::string_view P##_TYPE = (Type);                                                                 \
  static_assert(!P##_TYPE.empty(), "a record type has a name");                                                        \
  static constexpr ::native::engine::TypeId P##_ID = ::native::engine::typeIdOf(P##_TYPE);                             \
  static constexpr uint32_t P##_VERSION = (Version);                                                                   \
  static constexpr uint32_t P##_DIMS = NNI_NARGS(__VA_ARGS__);                                                         \
  static constexpr uint32_t ELEM_SIZES[] = {NNI_EACH(NNI_ELEM_SIZE, __VA_ARGS__)};                                     \
  static constexpr std::string_view DIM_NAMES[] = {NNI_EACH(NNI_DIM_NAME, __VA_ARGS__)};                               \
  static constexpr ::native::engine::FieldsFn ELEM_FIELDS[] = {NNI_EACH(NNI_ELEM_FIELDS, __VA_ARGS__)};                \
  static constexpr bool ELEM_HAS_FIELDS[] = {NNI_EACH(NNI_ELEM_HAS_FIELDS, __VA_ARGS__)};                              \
  static constexpr const void *ELEM_DEFAULTS[] = {NNI_EACH(NNI_ELEM_DEFAULTS, __VA_ARGS__)};                           \
  ::native::engine::Dim dims[NNI_NARGS(__VA_ARGS__)];                                                                  \
  NNI_EACH(NNI_ACCESSOR, __VA_ARGS__)
