// The messages of the desk sample: quotes, orders from the UI, executions, positions.
#pragma once

#include <native/engine/Node.hpp>
#include <native/util/NanoTime.hpp>

#include <algorithm>
#include <cstring>
#include <string_view>

namespace desk {

using native::util::NanoTimestamp;

/// The price of an instrument: published by QuoteSimulator for each symbol
struct QuoteMsg {
  NN_MSG("desk.Quote", 1)
  NanoTimestamp time;
  double bid;
  double ask;
  double last;     ///< the price of the last trade on the market
  uint64_t volume; ///< traded on the market since the start
  NN_FIELDS(QuoteMsg, time, bid, ask, last, volume)
};

enum class Side : int32_t { Buy = 1, Sell = -1 };

/// An order of the UI, published by the MsgPublisher plugin: {"orderId": 7, "side": 1, "qty": 100, "price": 0}
struct OrderMsg {
  NN_MSG("desk.Order", 1)
  uint64_t orderId; ///< chosen by the client, given back in its executions
  double price;     ///< 0: at the market, else a limit
  uint32_t qty;
  Side side;
  char trader[16]; ///< who sent it, as the UI says
  NN_FIELDS(OrderMsg, orderId, price, qty, side, trader)
};

enum class ExecStatus : int32_t { Accepted = 0, Filled = 1, Rejected = 2 };

/// What happened to an order: accepted (a limit that waits), filled, or rejected with a text
struct ExecutionMsg {
  NN_MSG("desk.Execution", 1)
  NanoTimestamp time;
  uint64_t orderId;
  double price; ///< of the fill, else of the order
  uint32_t qty;
  Side side;
  ExecStatus status;
  uint32_t _pad0;
  char trader[16];
  char text[48]; ///< why it was rejected
  NN_FIELDS(ExecutionMsg, time, orderId, price, qty, side, status, trader, text)
};

/// The desk's position in an instrument, published at each fill and each quote that changes its value
struct PositionMsg {
  NN_MSG("desk.Position", 1)
  NanoTimestamp time;
  int64_t qty;       ///< bought less sold
  double avgPrice;   ///< of the open quantity
  double realized;   ///< profit of the closed quantities
  double unrealized; ///< of the open quantity at the middle of the quote
  NN_FIELDS(PositionMsg, time, qty, avgPrice, realized, unrealized)
};

/// A row of the table instruments
struct Instrument {
  char name[16];
  double refPrice; ///< the first price of the simulator
  double tick;     ///< prices are multiples of it
  uint32_t lot;    ///< quantities are multiples of it
  uint32_t _pad0;
  NN_FIELDS(Instrument, name, refPrice, tick, lot)
};

/// Copies a text into a char array, cut at its size, the rest zeros
template <size_t N> void setText(char (&out)[N], std::string_view text) {
  const size_t size = std::min(text.size(), N);
  std::memcpy(out, text.data(), size);
  std::memset(out + size, 0, N - size);
}

} // namespace desk
