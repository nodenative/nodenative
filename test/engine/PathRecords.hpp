#pragma once

// Records for the tests of paths (FieldPath): an order with fixed arrays, an array of legs, and symbol ID fields of
// symbols with arrays of their own

#include <native/engine/Msg.hpp>
#include <native/engine/Symbol.hpp>

#include <cstring>
#include <vector>

namespace pathtest {

using namespace native::engine;

struct StockSym {
  NN_SYM("pathtest.Stock", 1)
  MainSymbol h;
  uint32_t lotSize;
  char venue[4];
  NN_FIELDS(StockSym, h, lotSize, venue)
};

struct Limit {
  int64_t qty;
  char book[8];
  StockSym::Id stock;
  int32_t prices[2];
  NN_FIELDS(Limit, qty, book, stock, prices)
};

/// A name first, its limits later; its arrays are written after it
struct FlowSym {
  MainSymbol h;
  NN_VSYM("pathtest.Flow", 1, (Limit, limits))
  int64_t maxQty;
  StockSym::Id stock;
  NN_FIELDS(FlowSym, h, maxQty, stock)
};

struct Leg {
  StockSym::Id stock;
  int64_t qty;
  char tag[8];
  NN_FIELDS(Leg, stock, qty, tag)
};

struct OrderMsg {
  NN_VMSG("pathtest.Order", 1, (Leg, legs))
  uint64_t id;
  FlowSym::Id flow;
  StockSym::Id stocks[2];
  int32_t levels[3];
  char note[12];
  NN_FIELDS(OrderMsg, id, flow, stocks, levels, note)
};

} // namespace pathtest

namespace pathtest {

/// The tables of an engine, by their type
class Tables : public SymbolTables {
public:
  const SymbolStore *find(const RecordInfo &type) const override {
    for (const SymbolStore *store : stores) {
      if (store->info().type == type.type) {
        return store;
      }
    }
    return nullptr;
  }
  std::vector<const SymbolStore *> stores;
};

/// An order whose paths lead through its arrays and the symbols it names
class PathRecords {
protected:
  PathRecords() {
    tables.stores = {&stockStore, &flowStore};
    aapl = stocks.getIndex(StockSym{MainSymbol::of("AAPL"), 100, {'X', 'N', 'A', 'S'}});
    msft = stocks.getIndex(StockSym{MainSymbol::of("MSFT"), 10, {'B', 'A', 'T', 'S'}});
    FlowSym limits{};
    limits.h = MainSymbol::of("F1");
    limits.maxQty = 500;
    limits.stock = msft;
    f1 = flows.getIndex(limits);
    *flows.at(f1).limits().push() = {7, "a\"b", StockSym::Id(aapl), {1, 2}};
    *flows.at(f1).limits().push() = {8, "c\\d", StockSym::Id(), {3, 4}};
    f2 = SymbolTable<MainSymbol>(flowStore).getIndex(MainSymbol::of("F2")); // its name only
    order->id = 9;
    order->flow = f1;
    order->stocks[0] = aapl;
    order->stocks[1] = {}; // 0 is AAPL
    order->levels[0] = 1;
    order->levels[1] = 2;
    order->levels[2] = 3;
    std::memcpy(order->note, "n,1", 3);
    *order->legs().push() = {StockSym::Id(msft), 20, "x"};
    *order->legs().push() = {StockSym::Id(), 30, "y z"};
  }

  const uint32_t noDims[1] = {0};
  const uint32_t flowDims[1] = {4};
  SymbolStore stockStore{SymInfo<StockSym>, 8, noDims};
  SymbolStore flowStore{SymInfo<FlowSym>, 8, flowDims};
  SymbolTable<StockSym> stocks{stockStore};
  SymbolTable<FlowSym> flows{flowStore};
  Tables tables;
  SymbolId aapl = 0, msft = 0, f1 = 0, f2 = 0;
  MsgBuffer<OrderMsg> order{4};
};

} // namespace pathtest
