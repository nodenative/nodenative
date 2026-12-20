#pragma once

#include "RecordText.hpp"

/// Messages of the engine: records (Record.hpp) sent between nodes.
///
///   #define APP_MSG_TYPES(X) X(Order, "trading.Order") X(Book, "md.Book")
///   NN_MSG_TYPES(AppMsg, 1, APP_MSG_TYPES)
///
///   struct OrderMsg {
///     NN_MSG(AppMsg::Order, 1)                                  // MSG_ID, MSG_TYPE, MSG_VERSION, MSG_DIMS
///     uint64_t orderId; int64_t price; uint32_t qty; uint32_t _pad0;
///     int64_t notional() const { return price * qty; }
///   };
///
///   struct BookMsg {
///     NN_VMSG(AppMsg::Book, 1, (BookLevel, levels), (TradeItem, trades))
///     uint64_t instrumentId;
///   };
///   for (const BookLevel &level : book.levels()) ...

namespace native::engine {

using MsgId = TypeId;
using MsgInfo = RecordInfo;

/// A struct declared with NN_MSG() or NN_VMSG()
template <typename T>
concept IsMessage = requires {
  { T::MSG_ID } -> std::convertible_to<MsgId>;
  { T::MSG_VERSION } -> std::convertible_to<uint32_t>;
  { T::MSG_DIMS } -> std::convertible_to<uint32_t>;
} && std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T>;

template <IsMessage T> constexpr MsgInfo makeMsgInfo() {
  return makeRecordInfo<T, T::MSG_DIMS>(T::MSG_ID, T::MSG_TYPE, T::MSG_VERSION);
}

template <IsMessage T> const MsgInfo &msgInfo() {
  static constexpr MsgInfo info = makeMsgInfo<T>();
  return info;
}

template <IsMessage T> struct RecordInfoOf<T> {
  static const RecordInfo &get() { return msgInfo<T>(); }
};

/// Bytes for a message with these capacities, one for each array
template <IsMessage T, typename... C> constexpr uint64_t requiredSize(C... capacities) {
  static_assert(sizeof...(C) == T::MSG_DIMS, "one capacity for each array");
  const std::array<uint32_t, sizeof...(C)> values{uint32_t(capacities)...};
  return requiredSize(makeMsgInfo<T>(), values.data());
}

/// Memory for one message with its arrays, allocated once
template <IsMessage T> class MsgBuffer {
public:
  template <typename... C>
  explicit MsgBuffer(C... capacities)
      : _buffer(msgInfo<T>(), std::array<uint32_t, MaxDims>{uint32_t(capacities)...}.data()) {
    static_assert(sizeof...(C) == T::MSG_DIMS, "one capacity for each array");
  }

  T *get() { return static_cast<T *>(_buffer.data()); }
  const T *get() const { return static_cast<const T *>(_buffer.data()); }
  T *operator->() { return get(); }
  T &operator*() { return *get(); }
  uint64_t size() const { return _buffer.size(); }
  /// Empties the arrays for the next message
  void clear() { _buffer.clear(msgInfo<T>()); }

private:
  RecordBuffer _buffer;
};

} // namespace native::engine

/// Message types of an application: see NN_TYPES
#define NN_MSG_TYPES(Enum, First, LIST) NN_TYPES(Enum, First, LIST)

/// First in a message without arrays: NN_MSG(AppMsg::Order, 1)
#define NN_MSG(Type, Version) NNI_RECORD(MSG, Type, Version)

/// First in a message with arrays, one (ElementType, name) for each, at most 8. Declares the descriptors dims[] and a
/// method name() for each array.
#define NN_VMSG(Type, Version, ...) NNI_VRECORD(MSG, Type, Version, __VA_ARGS__)
