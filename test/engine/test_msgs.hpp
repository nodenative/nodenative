#pragma once

#include <native/engine/Msg.hpp>

namespace test_msgs {

// Only add at the end: the position is the ID
#define TEST_MSG_TYPES(X)                                                                                              \
  X(Order, "trading.Order")                                                                                            \
  X(Book, "md.Book")                                                                                                   \
  X(Other, "test.Other")                                                                                               \
  X(Bool, "bool")                                                                                                      \
  X(Quote, "md.Quote")
NN_MSG_TYPES(TestMsg, 100, TEST_MSG_TYPES)

struct OrderMsg {
  NN_MSG(TestMsg::Order, 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;

  int64_t notional() const { return price * qty; }
  NN_FIELDS(OrderMsg, orderId, price, qty)
};

struct OrderV2Msg {
  NN_MSG(TestMsg::Order, 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags;
  uint32_t _pad1;
};
static_assert(sizeof(OrderMsg) == offsetof(OrderV2Msg, flags), "v1 has no tail padding a new field could use");

struct BoolMsg {
  NN_MSG(TestMsg::Bool, 1)
  uint8_t value;
  uint8_t _pad0[7];
};

struct BookLevel {
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  NN_FIELDS(BookLevel, price, qty)
};
struct BookLevelV2 {
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t orders;
  uint32_t _pad1;
};
struct TradeItem {
  int64_t price;
  uint32_t qty;
  uint32_t side;
  NN_FIELDS(TradeItem, price, qty, side)
};

struct BookMsg {
  NN_VMSG(TestMsg::Book, 1, (BookLevel, levels), (TradeItem, trades))
  uint64_t instrumentId;
  uint64_t seq;
  NN_FIELDS(BookMsg, instrumentId, seq)
};

struct BookV2Msg {
  NN_VMSG(TestMsg::Book, 2, (BookLevelV2, levels), (TradeItem, trades))
  uint64_t instrumentId;
  uint64_t seq;
  uint64_t flags;
};

struct QuoteMsg {
  NN_MSG(TestMsg::Quote, 1)
  native::engine::NanoTimestamp time; // the throttle measures its intervals with it
  int64_t price;
  NN_FIELDS(QuoteMsg, time, price)
};

/// A field time of another type is not a time field
struct WrongTimeMsg {
  NN_MSG(TestMsg::Other, 1)
  uint64_t time;
};

} // namespace test_msgs
