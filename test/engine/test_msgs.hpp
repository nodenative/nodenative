#pragma once

#include <native/engine/Msg.hpp>

namespace test_msgs {

struct OrderMsg {
  NN_MSG("trading.Order", 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;

  int64_t notional() const { return price * qty; }
  NN_FIELDS(OrderMsg, orderId, price, qty)
};

struct OrderV2Msg {
  NN_MSG("trading.Order", 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags;
  uint32_t _pad1;

  /// The default of the new field for a message of an older version, converted
  void upgrade(uint32_t fromVersion) {
    if (fromVersion < 2) {
      flags = 7;
    }
  }
};
static_assert(sizeof(OrderMsg) == offsetof(OrderV2Msg, flags), "v1 has no tail padding a new field could use");

struct BoolMsg {
  NN_MSG("bool", 1)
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
  NN_VMSG("md.Book", 1, (BookLevel, levels), (TradeItem, trades))
  uint64_t instrumentId;
  uint64_t seq;
  NN_FIELDS(BookMsg, instrumentId, seq)
};

struct BookV2Msg {
  NN_VMSG("md.Book", 2, (BookLevelV2, levels), (TradeItem, trades))
  uint64_t instrumentId;
  uint64_t seq;
  uint64_t flags;
};

struct QuoteMsg {
  NN_MSG("md.Quote", 1)
  native::engine::NanoTimestamp time; // the throttle measures its intervals with it
  int64_t price;
  NN_FIELDS(QuoteMsg, time, price)
};

/// A field time of another type is not a time field
struct WrongTimeMsg {
  NN_MSG("test.Other", 1)
  uint64_t time;
};

} // namespace test_msgs
