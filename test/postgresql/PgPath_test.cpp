// The columns of PgPublisher that a path names, without a server: fields, arrays, the symbols of SymbolRef fields

#include "../../src/engine/PgPath.hpp"

#include <gtest/gtest.h>
#include <native/engine/Msg.hpp>
#include <native/engine/Symbol.hpp>

#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using namespace native::engine;

namespace pgpath {

struct StockSym {
  NN_SYM("pgpath.Stock", 1)
  MainSymbol h;
  uint32_t lotSize;
  char venue[4];
  NN_FIELDS(StockSym, h, lotSize, venue)
};

struct Limit {
  int64_t qty;
  char book[8];
  StockSym::Ref stock;
  int32_t prices[2];
  NN_FIELDS(Limit, qty, book, stock, prices)
};

/// A name first, its limits later; its arrays are written after it
struct FlowSym {
  MainSymbol h;
  NN_VSYM("pgpath.Flow", 1, (Limit, limits))
  int64_t maxQty;
  StockSym::Ref stock;
  NN_FIELDS(FlowSym, h, maxQty, stock)
};

struct Leg {
  StockSym::Ref stock;
  int64_t qty;
  char tag[8];
  NN_FIELDS(Leg, stock, qty, tag)
};

struct OrderMsg {
  NN_VMSG("pgpath.Order", 1, (Leg, legs))
  uint64_t id;
  FlowSym::Ref flow;
  StockSym::Ref stocks[2];
  int32_t levels[3];
  char note[12];
  NN_FIELDS(OrderMsg, id, flow, stocks, levels, note)
};

} // namespace pgpath

namespace {

using pgpath::FlowSym;
using pgpath::OrderMsg;
using pgpath::StockSym;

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

class PgPath : public testing::Test {
protected:
  PgPath() {
    tables.stores = {&stockStore, &flowStore};
    aapl = stocks.getIndex(StockSym{MainSymbol::of("AAPL"), 100, {'X', 'N', 'A', 'S'}});
    msft = stocks.getIndex(StockSym{MainSymbol::of("MSFT"), 10, {'B', 'A', 'T', 'S'}});
    FlowSym limits{};
    limits.h = MainSymbol::of("F1");
    limits.maxQty = 500;
    limits.stock = msft;
    f1 = flows.getIndex(limits);
    *flows.at(f1).limits().push() = {7, "a\"b", StockSym::Ref(aapl), {1, 2}};
    *flows.at(f1).limits().push() = {8, "c\\d", StockSym::Ref(), {3, 4}};
    f2 = SymbolTable<MainSymbol>(flowStore).getIndex(MainSymbol::of("F2")); // its name only
    order->id = 9;
    order->flow = f1;
    order->stocks[0] = aapl;
    order->stocks[1] = {}; // 0 is AAPL
    order->levels[0] = 1;
    order->levels[1] = 2;
    order->levels[2] = 3;
    std::memcpy(order->note, "n,1", 3);
    *order->legs().push() = {StockSym::Ref(msft), 20, "x"};
    *order->legs().push() = {StockSym::Ref(), 30, "y z"};
  }

  /// The value of path in the order, as COPY writes it
  std::string value(std::string_view path, uint64_t size = 0, pg::Cast cast = pg::Cast::Text) {
    pg::Path column(msgInfo<OrderMsg>(), path, tables);
    column.setCast(cast);
    std::string out;
    column.append(out, order.get(), size != 0 ? size : order.size());
    return out;
  }
  std::string type(std::string_view path) { return pg::Path(msgInfo<OrderMsg>(), path, tables).columnType(); }
  std::string error(std::string_view path, const SymbolTables &in) {
    try {
      pg::Path(msgInfo<OrderMsg>(), path, in);
    } catch (const std::invalid_argument &e) {
      return e.what();
    }
    return "no error";
  }
  std::string error(std::string_view path) { return error(path, tables); }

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

// Fields and the elements of fixed arrays: NULL past their end
TEST_F(PgPath, Fields) {
  EXPECT_EQ(value("id"), "9");
  EXPECT_EQ(value("note"), "n,1");
  EXPECT_EQ(value("levels[1]"), "2");
  EXPECT_EQ(value("levels.1"), "2") << "as the column of a CSV";
  EXPECT_EQ(value("levels[3]"), "\\N") << "past the array";
  EXPECT_EQ(value("levels[]"), "{1,2,3}");
  EXPECT_EQ(type("id"), "numeric(20,0)");
  EXPECT_EQ(type("levels[2]"), "integer");
  EXPECT_EQ(type("levels[]"), "integer[]");
  EXPECT_EQ(type("levels[7]"), "integer");
}

// A SymbolRef at the end is the name of its symbol; through it, the fields of the symbol, also those of its parent h
TEST_F(PgPath, Symbols) {
  EXPECT_EQ(value("flow"), "F1");
  EXPECT_EQ(type("flow"), "text");
  EXPECT_EQ(value("flow.maxQty"), "500");
  EXPECT_EQ(value("flow.name"), "F1") << "a field of h";
  EXPECT_EQ(value("flow.h.name"), "F1");
  EXPECT_EQ(value("flow.stock"), "MSFT");
  EXPECT_EQ(value("flow.stock.lotSize"), "10") << "a chain";
  EXPECT_EQ(value("flow.stock.venue"), "BATS");
  EXPECT_EQ(value("stocks[0]"), "AAPL");
  EXPECT_EQ(value("stocks.0.lotSize"), "100");
  EXPECT_EQ(value("stocks[1]"), "\\N") << "UndefinedSymbol";
  EXPECT_EQ(value("stocks[1].lotSize"), "\\N");
  EXPECT_EQ(value("stocks[2].lotSize"), "\\N") << "past the array";
  EXPECT_EQ(value("stocks[]"), "{\"AAPL\",NULL}");
  EXPECT_EQ(value("stocks[].lotSize"), "{100,NULL}");
  EXPECT_EQ(type("stocks[].lotSize"), "bigint[]");
  EXPECT_EQ(type("flow.stock.venue"), "text");
}

// The fields of a level that the symbol doesn't have filled yet are NULL; the name is there from the start
TEST_F(PgPath, LevelNotFilled) {
  order->flow = f2;
  EXPECT_EQ(value("flow"), "F2");
  EXPECT_EQ(value("flow.name"), "F2");
  EXPECT_EQ(value("flow.maxQty"), "\\N");
  EXPECT_EQ(value("flow.stock"), "\\N");
  EXPECT_EQ(value("flow.stock.lotSize"), "\\N");
  EXPECT_EQ(value("flow.limits[0].qty"), "\\N") << "no element";
  EXPECT_EQ(value("flow.limits[].qty"), "{}");
  order->flow = {};
  EXPECT_EQ(value("flow"), "\\N");
  EXPECT_EQ(value("flow.name"), "\\N");
  EXPECT_EQ(value("flow.limits[].qty"), "\\N") << "a NULL before the array: no array";
  order->flow = FlowSym::Ref(8);
  EXPECT_EQ(value("flow.maxQty"), "\\N") << "an ID past the table";
  order->flow = flowStore.size(); // the next one
  EXPECT_EQ(value("flow"), "\\N");
  EXPECT_EQ(value("flow.limits[].qty"), "\\N") << "reads no field of the symbol";
}

// The arrays of a vector message and of a vector symbol: NULL past the elements they have
TEST_F(PgPath, Arrays) {
  EXPECT_EQ(value("legs[0].qty"), "20");
  EXPECT_EQ(value("legs[1].tag"), "y z");
  EXPECT_EQ(value("legs[2].qty"), "\\N") << "two elements";
  EXPECT_EQ(value("legs[0].stock"), "MSFT");
  EXPECT_EQ(value("legs[0].stock.venue"), "BATS");
  EXPECT_EQ(value("legs[1].stock.venue"), "\\N");
  EXPECT_EQ(value("legs[].qty"), "{20,30}");
  EXPECT_EQ(value("legs[].tag"), "{\"x\",\"y z\"}");
  EXPECT_EQ(value("legs[].stock.lotSize"), "{10,NULL}");
  EXPECT_EQ(value("flow.limits[0].qty"), "7");
  EXPECT_EQ(value("flow.limits[1].prices[1]"), "4");
  EXPECT_EQ(value("flow.limits[1].prices[2]"), "\\N");
  EXPECT_EQ(value("flow.limits[2].qty"), "\\N");
  EXPECT_EQ(value("flow.limits[].qty"), "{7,8}");
  EXPECT_EQ(value("flow.limits[0].prices[]"), "{1,2}");
  EXPECT_EQ(value("flow.limits[].stock"), "{\"AAPL\",NULL}");
  EXPECT_EQ(value("flow.limits[].stock.lotSize"), "{100,NULL}");
  // In the array \ comes before " and \, then COPY doubles each \: {"a\"b","c\\d"}
  EXPECT_EQ(value("flow.limits[].book"), R"({"a\\"b","c\\\\d"})");
  EXPECT_EQ(value("flow.limits[1].book"), R"(c\\d)");
  EXPECT_EQ(type("legs[].stock"), "text[]");
  EXPECT_EQ(type("flow.limits[].qty"), "bigint[]");
  EXPECT_EQ(type("flow.limits[1].qty"), "bigint");
}

// A message cut before its arrays end: the elements past the bytes are NULL
TEST_F(PgPath, ShortMessage) {
  const uint64_t end = order->dims[0].offset + order->dims[0].elemSize; // the first element only
  EXPECT_EQ(value("legs[0].qty", end), "20");
  EXPECT_EQ(value("legs[1].qty", end), "\\N");
  EXPECT_EQ(value("legs[].qty", end), "{}");
  EXPECT_EQ(value("legs[].qty", end - 1), "{}");
}

// The casts of other types of columns: JSON, IDs, a Bool as a number
TEST_F(PgPath, Casts) {
  EXPECT_EQ(value("legs[].qty", 0, pg::Cast::Json), "[20,30]");
  EXPECT_EQ(value("legs[].tag", 0, pg::Cast::Json), "[\"x\",\"y z\"]");
  EXPECT_EQ(value("legs[].stock", 0, pg::Cast::Json), "[\"MSFT\",null]");
  EXPECT_EQ(value("legs[].stock.lotSize", 0, pg::Cast::Json), "[10,null]");
  EXPECT_EQ(value("legs[].stock", 0, pg::Cast::Id), "{1,NULL}");
  EXPECT_EQ(value("stocks[]", 0, pg::Cast::Id), "{0,NULL}");
  EXPECT_EQ(value("flow.limits[].book", 0, pg::Cast::Json), R"(["a\\"b","c\\\\d"])") << "\\ doubled by COPY";
  EXPECT_EQ(value("flow", 0, pg::Cast::Id), "0");
  EXPECT_EQ(value("flow", 0, pg::Cast::Json), "\"F1\"");
  EXPECT_EQ(value("flow.maxQty", 0, pg::Cast::Json), "500");
  EXPECT_EQ(value("legs[5].qty", 0, pg::Cast::Json), "\\N") << "NULL, not null";
  order->flow = {};
  EXPECT_EQ(value("flow", 0, pg::Cast::Id), "\\N");
  EXPECT_EQ(value("flow.limits[].qty", 0, pg::Cast::Json), "\\N");
}

TEST_F(PgPath, Errors) {
  EXPECT_EQ(error(""), "an empty path");
  EXPECT_EQ(error("nope"), "no field nope");
  EXPECT_EQ(error("id.x"), "id is a value: it has no field x");
  EXPECT_EQ(error("id[1]"), "id is not an array");
  EXPECT_EQ(error("id..x"), "id..x: an empty field");
  EXPECT_EQ(error("levels"), "levels is an array: name an element, levels[1], or all of them, levels[]");
  EXPECT_EQ(error("levels.x"), "levels is an array: name an element, levels[1], or all of them, levels[]");
  EXPECT_EQ(error("levels[x]"), "levels: x is not an index");
  EXPECT_EQ(error("levels[-1]"), "levels: -1 is not an index");
  EXPECT_EQ(error("levels[1"), "levels[1: a segment is name, name[i] or name[]");
  EXPECT_EQ(error("levels[1][2]"), "levels[1][2]: a segment is name, name[i] or name[]");
  EXPECT_EQ(error("[1]"), "[1]: a segment is name, name[i] or name[]");
  EXPECT_EQ(error("2"), "2: 2 is not a field");
  EXPECT_EQ(error("levels.1[2]"), "levels.1[2]: 1 is not a field");
  EXPECT_EQ(error("flow.nope"), "flow has no field nope");
  EXPECT_EQ(error("flow.limits"),
            "flow.limits is an array: name an element, flow.limits[1], or all of them, flow.limits[]");
  EXPECT_EQ(error("flow.limits[1]"), "flow.limits[1] is a struct: name one of its fields");
  EXPECT_EQ(error("flow.limits[].prices[]"), "flow.limits[].prices: one [] in a path");
  EXPECT_EQ(error("legs"), "legs is an array: name an element, legs[1], or all of them, legs[]");
  EXPECT_EQ(error("legs[0].nope"), "legs[0] has no field nope");
  EXPECT_EQ(error("flow.maxQty.x"), "flow.maxQty is a value: it has no field x");
  EXPECT_EQ(error("flow.legs[0].qty"), "flow has no field legs") << "the arrays of the message";
  EXPECT_EQ(error("legs[0].limits[0].qty"), "legs[0] has no field limits");
  Tables flowsOnly;
  flowsOnly.stores = {&flowStore};
  EXPECT_EQ(error("stocks[0]", flowsOnly), "stocks[0] names symbols of pgpath.Stock, which have no table here");
  EXPECT_EQ(error("flow.stock.lotSize", flowsOnly),
            "flow.stock names symbols of pgpath.Stock, which have no table here");
  EXPECT_EQ(error("flow.maxQty", flowsOnly), "no error");
  EXPECT_EQ(error("flow", Tables()), "flow names symbols of pgpath.Flow, which have no table here");
}

} // namespace
