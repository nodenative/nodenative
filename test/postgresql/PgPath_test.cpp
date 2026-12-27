// The columns of PgPublisher that a path names, without a server: their types, and their values in the text of COPY
// (the paths themselves: test/engine/RecordSchema_test.cpp)

#include "../../src/engine/PgPath.hpp"
#include "../engine/PathRecords.hpp"

#include <gtest/gtest.h>

#include <string>

using namespace native::engine;

namespace {

using pathtest::FlowSym;
using pathtest::OrderMsg;
using pathtest::StockSym;

class PgPath : public testing::Test, protected pathtest::PathRecords {
protected:
  /// The value of path in the order, as COPY writes it
  std::string value(std::string_view path, uint64_t size = 0, pg::Cast cast = pg::Cast::Text) {
    const FieldPath column(msgInfo<OrderMsg>(), path, tables);
    std::string out, array;
    pg::appendPath(out, column, cast, order.get(), size != 0 ? size : order.size(), array);
    return out;
  }
  std::string type(std::string_view path) { return pg::columnType(FieldPath(msgInfo<OrderMsg>(), path, tables)); }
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

// A SymbolIdOf at the end is the name of its symbol; through it, the fields of the symbol, also those of its parent h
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
  order->flow = FlowSym::Id(8);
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

} // namespace
