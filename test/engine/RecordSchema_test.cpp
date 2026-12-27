// The columns that records give to the tables of other formats (RecordSchema): the fields renamed by the config, the
// paths through arrays and symbols (FieldPath), the types of their cells, and their values in a Table

#include "../../src/engine/RecordSchema.hpp"
#include "PathRecords.hpp"

#include <gtest/gtest.h>
#include <native/engine/Config.hpp>
#include <native/engine/RecordText.hpp>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace native::engine;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace {

using pathtest::FlowSym;
using pathtest::OrderMsg;
using pathtest::StockSym;

using Columns = std::vector<std::pair<std::string, std::string>>;

ConfigValue mapOf(const Columns &columns) {
  ConfigValue map = ConfigValue::map();
  for (const auto &[field, column] : columns) {
    map.set(field, column);
  }
  return map;
}

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

/// The text of a cell, "null" for a null one
std::string cellOf(const Table &table, size_t row, std::string_view column) {
  const int c = table.find(column);
  if (c < 0) {
    return "no column " + std::string(column);
  }
  return table.null(row, size_t(c)) ? "null" : table.toText(row, size_t(c));
}

class Paths : public testing::Test, protected pathtest::PathRecords {
protected:
  RecordSchema schema(const Columns &columns, std::string symbol = {}) {
    return RecordSchema(msgInfo<OrderMsg>(), mapOf(columns), tables, "message Order", "here", std::move(symbol));
  }
  /// The cell of a path in a row of the order, in its column c
  std::string value(const std::string &path, uint64_t size = 0) {
    const RecordSchema s = schema({{path, "c"}});
    Table table = s.table("t");
    s.append(table, {}, order.get(), size != 0 ? size : order.size());
    return cellOf(table, 0, "c");
  }
  std::string type(const std::string &path) {
    const RecordSchema s = schema({{path, "c"}});
    for (const RecordSchema::Column &column : s.columns()) {
      if (column.name == "c") {
        return std::string(columnTypeName(column.type));
      }
    }
    return "no column";
  }
  std::string error(std::string_view path, const SymbolTables &in) {
    return errorOf([&] { FieldPath(msgInfo<OrderMsg>(), path, in); });
  }
  std::string error(std::string_view path) { return error(path, tables); }
};

// Fields and the elements of fixed arrays: null past their end. A path that names a field, levels[1], renames it.
TEST_F(Paths, Fields) {
  EXPECT_EQ(value("id"), "9");
  EXPECT_EQ(value("note"), "n,1");
  EXPECT_EQ(value("levels[1]"), "2");
  EXPECT_EQ(value("levels.1"), "2") << "as the column of a CSV";
  EXPECT_EQ(value("levels[3]"), "null") << "past the array";
  EXPECT_EQ(value("levels[]"), "[1,2,3]") << "a JSON array";
  EXPECT_EQ(type("id"), "uint");
  EXPECT_EQ(type("note"), "string");
  EXPECT_EQ(type("levels[2]"), "int");
  EXPECT_EQ(type("levels[]"), "string");
  EXPECT_EQ(type("levels[7]"), "int");
}

// A SymbolIdOf at the end is the name of its symbol; through it, the fields of the symbol, also those of its parent h
TEST_F(Paths, Symbols) {
  EXPECT_EQ(value("flow"), "F1");
  EXPECT_EQ(type("flow"), "string");
  EXPECT_EQ(value("flow.maxQty"), "500");
  EXPECT_EQ(value("flow.name"), "F1") << "a field of h";
  EXPECT_EQ(value("flow.h.name"), "F1");
  EXPECT_EQ(value("flow.stock"), "MSFT");
  EXPECT_EQ(value("flow.stock.lotSize"), "10") << "a chain";
  EXPECT_EQ(value("flow.stock.venue"), "BATS");
  EXPECT_EQ(value("stocks[0]"), "AAPL");
  EXPECT_EQ(value("stocks.0.lotSize"), "100");
  EXPECT_EQ(value("stocks[1]"), "null") << "UndefinedSymbol";
  EXPECT_EQ(value("stocks[1].lotSize"), "null");
  EXPECT_EQ(value("stocks[2].lotSize"), "null") << "past the array";
  EXPECT_EQ(value("stocks[]"), R"(["AAPL",null])");
  EXPECT_EQ(value("stocks[].lotSize"), "[100,null]");
  EXPECT_EQ(type("stocks[].lotSize"), "string");
  EXPECT_EQ(type("flow.stock.lotSize"), "uint");
}

// The fields of a level that the symbol doesn't have filled yet are null; the name is there from the start
TEST_F(Paths, LevelNotFilled) {
  order->flow = f2;
  EXPECT_EQ(value("flow"), "F2");
  EXPECT_EQ(value("flow.name"), "F2");
  EXPECT_EQ(value("flow.maxQty"), "null");
  EXPECT_EQ(value("flow.stock"), "null");
  EXPECT_EQ(value("flow.stock.lotSize"), "null");
  EXPECT_EQ(value("flow.limits[0].qty"), "null") << "no element";
  EXPECT_EQ(value("flow.limits[].qty"), "[]");
  order->flow = {};
  EXPECT_EQ(value("flow"), "null");
  EXPECT_EQ(value("flow.name"), "null");
  EXPECT_EQ(value("flow.limits[].qty"), "null") << "a null before the array: no array";
  order->flow = FlowSym::Id(8);
  EXPECT_EQ(value("flow"), "null") << "an ID past the table";
  EXPECT_EQ(value("flow.maxQty"), "null");
  order->flow = flowStore.size(); // the next one
  EXPECT_EQ(value("flow"), "null");
  EXPECT_EQ(value("flow.limits[].qty"), "null") << "reads no field of the symbol";
}

// The arrays of a vector message and of a vector symbol: null past the elements they have
TEST_F(Paths, Arrays) {
  EXPECT_EQ(value("legs[0].qty"), "20");
  EXPECT_EQ(value("legs[1].tag"), "y z");
  EXPECT_EQ(value("legs[2].qty"), "null") << "two elements";
  EXPECT_EQ(value("legs[0].stock"), "MSFT");
  EXPECT_EQ(value("legs[0].stock.venue"), "BATS");
  EXPECT_EQ(value("legs[1].stock.venue"), "null");
  EXPECT_EQ(value("legs[].qty"), "[20,30]");
  EXPECT_EQ(value("legs[].tag"), R"(["x","y z"])");
  EXPECT_EQ(value("legs[].stock.lotSize"), "[10,null]");
  EXPECT_EQ(value("flow.limits[0].qty"), "7");
  EXPECT_EQ(value("flow.limits[1].prices[1]"), "4");
  EXPECT_EQ(value("flow.limits[1].prices[2]"), "null");
  EXPECT_EQ(value("flow.limits[2].qty"), "null");
  EXPECT_EQ(value("flow.limits[].qty"), "[7,8]");
  EXPECT_EQ(value("flow.limits[0].prices[]"), "[1,2]");
  EXPECT_EQ(value("flow.limits[].stock"), R"(["AAPL",null])");
  EXPECT_EQ(value("flow.limits[].stock.lotSize"), "[100,null]");
  EXPECT_EQ(value("flow.limits[].book"), R"(["a\"b","c\\d"])");
  EXPECT_EQ(value("flow.limits[1].book"), R"(c\d)");
}

// A message cut before its arrays end: the elements past the bytes are null
TEST_F(Paths, ShortMessage) {
  const uint64_t end = order->dims[0].offset + order->dims[0].elemSize; // the first element only
  EXPECT_EQ(value("legs[0].qty", end), "20");
  EXPECT_EQ(value("legs[1].qty", end), "null");
  EXPECT_EQ(value("legs[].qty", end), "[]");
  EXPECT_EQ(value("legs[].qty", end - 1), "[]");
}

// The paths that the order doesn't have
TEST_F(Paths, Errors) {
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
  pathtest::Tables flowsOnly;
  flowsOnly.stores = {&flowStore};
  EXPECT_EQ(error("stocks[0]", flowsOnly), "stocks[0] names symbols of pathtest.Stock, which have no table here");
  EXPECT_EQ(error("flow.stock.lotSize", flowsOnly),
            "flow.stock names symbols of pathtest.Stock, which have no table here");
  EXPECT_EQ(error("flow.maxQty", flowsOnly), "no error");
  EXPECT_EQ(error("flow", pathtest::Tables()), "flow names symbols of pathtest.Flow, which have no table here");
}

// The columns of a schema: the symbol's, the fields renamed by the config in their order, then the paths it adds
TEST_F(Paths, Columns) {
  const RecordSchema s = schema({{"id", "order_id"}, {"flow.maxQty", "max_qty"}, {"legs[].qty", "qtys"}}, "symbol");
  std::string names;
  for (const RecordSchema::Column &column : s.columns()) {
    names += column.name + "=" + column.source + ":" + std::string(columnTypeName(column.type)) +
             (column.added ? "+ " : " ");
  }
  EXPECT_EQ(names, "order_id=id:uint flow=flow:string stocks.0=stocks.0:string stocks.1=stocks.1:string "
                   "levels.0=levels.0:int levels.1=levels.1:int levels.2=levels.2:int note=note:string "
                   "max_qty=flow.maxQty:int+ qtys=legs[].qty:string+ ");
  EXPECT_EQ(RecordSchema::describe(s.columns()[0]), "the field id (uint64_t)");
  EXPECT_EQ(RecordSchema::describe(s.columns()[9]), "legs[].qty (int64_t[])");

  Table table = s.table("orders");
  ASSERT_EQ(table.columns().size(), 11u);
  EXPECT_EQ(table.columns()[0].name, "symbol");
  EXPECT_EQ(table.columns()[0].type, ColumnType::String);
  s.append(table, "S1", order.get(), order.size());
  order->id = 10;
  order->flow = {};
  s.append(table, {}, order.get(), order.size());
  ASSERT_EQ(table.size(), 2u);
  EXPECT_EQ(cellOf(table, 0, "symbol"), "S1");
  EXPECT_EQ(cellOf(table, 0, "order_id"), "9");
  EXPECT_EQ(cellOf(table, 0, "max_qty"), "500");
  EXPECT_EQ(cellOf(table, 0, "qtys"), "[20,30]");
  EXPECT_EQ(cellOf(table, 1, "symbol"), "null") << "no symbol";
  EXPECT_EQ(cellOf(table, 1, "order_id"), "10");
  EXPECT_EQ(cellOf(table, 1, "flow"), "null");
  EXPECT_EQ(cellOf(table, 1, "max_qty"), "null");

  const RecordSchema plain(msgInfo<OrderMsg>(), ConfigValue(), tables, "message Order", "here");
  EXPECT_EQ(plain.columns().size(), 8u) << "without a map: the fields, without the arrays of the message";
  EXPECT_EQ(plain.table("t").columns()[0].name, "id") << "no symbol column";
}

// The config names a field or a path the order doesn't have, or symbols without a table
TEST_F(Paths, ConfigErrors) {
  EXPECT_EQ(errorOf([&] { schema({{"nope.x", "c"}}); }), "columns: message Order: no field nope");
  EXPECT_EQ(errorOf([&] { schema({{"id", "symbol"}}, "symbol"); }).substr(0, 41),
            "message Order: the column symbol is the s");
  pathtest::Tables flowsOnly;
  flowsOnly.stores = {&flowStore};
  EXPECT_EQ(errorOf([&] { RecordSchema(msgInfo<OrderMsg>(), ConfigValue(), flowsOnly, "message Order", "here"); }),
            "here: message Order: the column stocks.0 names symbols of pathtest.Stock, which have no table here");
}

// Another type for a column: those that take the values, converted
struct Kinds {
  bool flag;
  uint32_t small;
  uint64_t big;
  int16_t delta;
  float ratio;
  NanoTimestamp at;
  NanoDuration wait;
  char code[4];
  NN_FIELDS(Kinds, flag, small, big, delta, ratio, at, wait, code)
};

TEST(RecordSchema, Types) {
  const RecordInfo &info = RecordInfoOf<Kinds>::get();
  pathtest::Tables none;
  RecordSchema s(info, ConfigValue(), none, "type Kinds", "here");
  std::string types;
  for (const RecordSchema::Column &column : s.columns()) {
    types += std::string(columnTypeName(column.type)) + " ";
  }
  EXPECT_EQ(types, "bool uint uint int float timestamp duration string ");
  // What each type of column takes: a row of y or n for the fields of Kinds
  std::string takes;
  for (ColumnType to : {ColumnType::Bool, ColumnType::Int, ColumnType::UInt, ColumnType::Float, ColumnType::String,
                        ColumnType::Timestamp, ColumnType::Duration}) {
    for (const RecordSchema::Column &column : s.columns()) {
      takes += RecordSchema::takes(to, column.path.field(), false) ? 'y' : 'n';
    }
    takes += ' ';
  }
  //             flag small big delta ratio at wait code
  EXPECT_EQ(takes, "ynnnnnnn yynynyyn yyynnnnn yyyyynnn yyyyyyyy nnnnnynn nnnnnnyn ");

  EXPECT_EQ(errorOf([&] { s.setType(2, ColumnType::Int); }),
            "the column big (int) can't take the field big (uint64_t)");
  EXPECT_EQ(errorOf([&] { s.setType(7, ColumnType::Float); }),
            "the column code (float) can't take the field code (char[4])");
  s.setType(0, ColumnType::Float);  // flag
  s.setType(1, ColumnType::Int);    // small
  s.setType(3, ColumnType::Float);  // delta
  s.setType(4, ColumnType::String); // ratio
  s.setType(5, ColumnType::Int);    // at: nanoseconds
  s.setType(6, ColumnType::String); // wait
  const Kinds k{true,      7, UINT64_MAX, -3, 0.5f, NanoTimestamp(NanoDuration(1500000000)), NanoDuration(2500000000),
                {'A', 'B'}};
  Table table = s.table("t");
  s.append(table, {}, &k, sizeof(k));
  EXPECT_EQ(table.number(0, 0), 1.0);
  EXPECT_EQ(table.integer(0, 1), 7);
  EXPECT_EQ(table.unsignedInteger(0, 2), UINT64_MAX);
  EXPECT_EQ(table.number(0, 3), -3.0);
  EXPECT_EQ(table.text(0, 4), "0.5");
  EXPECT_EQ(table.integer(0, 5), 1500000000);
  EXPECT_EQ(table.text(0, 6), "2.5s");
  EXPECT_EQ(table.text(0, 7), "AB");
}

} // namespace
