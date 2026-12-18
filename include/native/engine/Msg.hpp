#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <type_traits>

/// Messages of the engine.
///
/// A message is a struct of plain data, so that it can be copied, or cast from memory received from the network or
/// shared memory. It can have methods. Its type comes from a list of the application; the position in the list is the
/// ID, so the list only grows at the end:
///
///   #define APP_MSG_TYPES(X) X(Order, "trading.Order") X(Book, "md.Book")
///   NN_MSG_TYPES(AppMsg, 1, APP_MSG_TYPES)                     // AppMsg::Order = 1, AppMsg::Book = 2
///
///   struct OrderMsg {
///     NN_MSG(AppMsg::Order, 1)                                  // MSG_ID, MSG_TYPE, MSG_VERSION, MSG_DIMS
///     uint64_t orderId; int64_t price; uint32_t qty; uint32_t _pad0;
///     int64_t notional() const { return price * qty; }
///   };
///
/// A vector message has arrays after the struct, each aligned to 8 bytes. NN_VMSG declares the descriptors, so it comes
/// first, and a method for each array:
///
///   struct BookMsg {
///     NN_VMSG(AppMsg::Book, 1, (BookLevel, levels), (TradeItem, trades))
///     uint64_t instrumentId;
///   };
///   for (const BookLevel &level : book.levels()) ...
///
/// Versions of a message have the same type and arrays. A new version only adds fields at the end of the struct or of
/// an element, and a new field means "not set" when it is 0.

namespace native::engine {

static_assert(std::endian::native == std::endian::little, "messages are sent as they are in memory: little endian");

using MsgId = uint64_t;
inline constexpr uint32_t MaxDims = 8;

/// Where an array of a vector message is. offset is from the start of the message.
struct Dim {
  uint32_t offset;
  uint32_t count;
  uint32_t capacity;
  uint32_t elemSize;
};

/// Layout of one version of a message
struct MsgInfo {
  MsgId id;
  std::string_view type;
  uint32_t version;
  uint32_t size; ///< of the struct, without the arrays
  uint32_t dims;
  std::array<uint32_t, MaxDims> elemSize;
};

constexpr uint64_t align8(uint64_t size) { return (size + 7) & ~uint64_t(7); }

/// Bytes for a message with these capacities, one for each array
constexpr uint64_t requiredSize(const MsgInfo &info, const uint32_t *capacities) {
  uint64_t size = align8(info.size);
  for (uint32_t k = 0; k < info.dims; ++k) {
    size += align8(uint64_t(capacities[k]) * info.elemSize[k]);
  }
  return size;
}

/// Clears the message and places its arrays. False if the buffer is too small.
bool initMsg(const MsgInfo &info, void *buffer, uint64_t bufferSize, const uint32_t *capacities);

/// Checks bytes received from outside the process before they are read as a message: the size of the sender's struct
/// (fixedSize), and every array inside the size. The buffer must be aligned to 8 bytes.
bool validMsg(uint32_t dims, uint32_t fixedSize, const void *msg, uint64_t size);

/// Array of a vector message. Steps with the element size of the sender, which may be a newer version of E.
template <typename E, bool Const> class DimView {
public:
  using Base = std::conditional_t<Const, const std::byte, std::byte>;
  using DimT = std::conditional_t<Const, const Dim, Dim>;
  using Elem = std::conditional_t<Const, const E, E>;

  DimView(Base *msg, DimT *dim) : _msg(msg), _dim(dim) {}

  uint32_t size() const { return _dim->count; }
  uint32_t capacity() const { return _dim->capacity; }
  bool empty() const { return _dim->count == 0; }
  Elem &operator[](uint32_t i) const {
    return *reinterpret_cast<Elem *>(_msg + _dim->offset + uint64_t(i) * _dim->elemSize);
  }

  /// Adds a zeroed element. nullptr when the array is full.
  E *push() const
    requires(!Const)
  {
    if (_dim->count >= _dim->capacity) {
      return nullptr;
    }
    std::byte *elem = _msg + _dim->offset + uint64_t(_dim->count) * _dim->elemSize;
    std::memset(elem, 0, _dim->elemSize);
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
  Base *_msg;
  DimT *_dim;
};

/// A struct declared with NN_MSG() or NN_VMSG()
template <typename T>
concept IsMessage = requires {
  { T::MSG_ID } -> std::convertible_to<MsgId>;
  { T::MSG_VERSION } -> std::convertible_to<uint32_t>;
  { T::MSG_DIMS } -> std::convertible_to<uint32_t>;
} && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

template <IsMessage T> constexpr MsgInfo makeMsgInfo() {
  static_assert(alignof(T) <= 8, "a message is aligned to 8 bytes at most");
  MsgInfo info{T::MSG_ID, T::MSG_TYPE, T::MSG_VERSION, uint32_t(sizeof(T)), T::MSG_DIMS, {}};
  if constexpr (T::MSG_DIMS > 0) {
    static_assert(offsetof(T, dims) == 0, "NN_VMSG must come before the fields");
    for (uint32_t k = 0; k < T::MSG_DIMS; ++k) {
      info.elemSize[k] = T::ELEM_SIZES[k];
    }
  }
  return info;
}

template <IsMessage T> const MsgInfo &msgInfo() {
  static constexpr MsgInfo info = makeMsgInfo<T>();
  return info;
}

/// Bytes for a message with these capacities, one for each array
template <IsMessage T, typename... C> constexpr uint64_t requiredSize(C... capacities) {
  static_assert(sizeof...(C) == T::MSG_DIMS, "one capacity for each array");
  const std::array<uint32_t, sizeof...(C)> values{uint32_t(capacities)...};
  return requiredSize(makeMsgInfo<T>(), values.data());
}

/// Memory for one message with its arrays, allocated once
template <IsMessage T> class MsgBuffer {
public:
  template <typename... C> explicit MsgBuffer(C... capacities) {
    static_assert(sizeof...(C) == T::MSG_DIMS, "one capacity for each array");
    const std::array<uint32_t, sizeof...(C)> values{uint32_t(capacities)...};
    _size = requiredSize(msgInfo<T>(), values.data());
    _data = std::make_unique<uint64_t[]>((_size + 7) / 8);
    initMsg(msgInfo<T>(), _data.get(), _size, values.data());
  }

  T *get() { return reinterpret_cast<T *>(_data.get()); }
  const T *get() const { return reinterpret_cast<const T *>(_data.get()); }
  T *operator->() { return get(); }
  T &operator*() { return *get(); }
  uint64_t size() const { return _size; }
  /// Empties the arrays for the next message
  void clear() {
    for (uint32_t k = 0; k < T::MSG_DIMS; ++k) {
      reinterpret_cast<Dim *>(_data.get())[k].count = 0;
    }
  }

private:
  std::unique_ptr<uint64_t[]> _data;
  uint64_t _size = 0;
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
#define NNI_ACCESSOR(K, T) NNI_ACCESSOR_(K, NNI_ELEM T, NNI_FIELD T)
#define NNI_ACCESSOR_(K, E, F)                                                                                         \
  static_assert(alignof(E) <= 8, "elements are aligned to 8 bytes at most");                                           \
  ::native::engine::DimView<E, false> F() { return {reinterpret_cast<std::byte *>(this), &dims[K]}; }                  \
  ::native::engine::DimView<E, true> F() const { return {reinterpret_cast<const std::byte *>(this), &dims[K]}; }

#define NNI_TYPE_ENUM(Name, Text) Name,
#define NNI_TYPE_CASE(Name, Text)                                                                                      \
  case Name:                                                                                                           \
    return Text;

#define NNI_MSG_CONSTANTS(Type, Version)                                                                               \
  static constexpr ::native::engine::MsgId MSG_ID = static_cast<::native::engine::MsgId>(Type);                        \
  static constexpr std::string_view MSG_TYPE = msgTypeText(Type);                                                      \
  static constexpr uint32_t MSG_VERSION = (Version);

/// The message types of an application, from an X-macro list of X(Name, "text"). The first gets the ID First (at least
/// 1), the next ones count up. Only add types at the end: the ID is sent with the messages.
#define NN_MSG_TYPES(Enum, First, LIST)                                                                                \
  enum class Enum : ::native::engine::MsgId { NNI_BeforeFirst = (First) - 1, LIST(NNI_TYPE_ENUM) };                    \
  static_assert((First) >= 1, "the ID 0 is not used");                                                                 \
  constexpr std::string_view msgTypeText(Enum type) {                                                                  \
    using enum Enum;                                                                                                   \
    switch (type) {                                                                                                    \
      LIST(NNI_TYPE_CASE)                                                                                              \
    default:                                                                                                           \
      return {};                                                                                                       \
    }                                                                                                                  \
  }

/// First in a message without arrays: NN_MSG(AppMsg::Order, 1)
#define NN_MSG(Type, Version)                                                                                          \
  NNI_MSG_CONSTANTS(Type, Version)                                                                                     \
  static constexpr uint32_t MSG_DIMS = 0;

/// First in a message with arrays, one (ElementType, name) for each, at most 8. Declares the descriptors dims[] and a
/// method name() for each array.
#define NN_VMSG(Type, Version, ...)                                                                                    \
  NNI_MSG_CONSTANTS(Type, Version)                                                                                     \
  static constexpr uint32_t MSG_DIMS = NNI_NARGS(__VA_ARGS__);                                                         \
  static constexpr uint32_t ELEM_SIZES[] = {NNI_EACH(NNI_ELEM_SIZE, __VA_ARGS__)};                                     \
  ::native::engine::Dim dims[NNI_NARGS(__VA_ARGS__)];                                                                  \
  NNI_EACH(NNI_ACCESSOR, __VA_ARGS__)
