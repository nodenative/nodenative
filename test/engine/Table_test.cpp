#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/Table.hpp>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using namespace native::engine;
using native::util::NanoDuration;
using native::util::NanoTimestamp;
using namespace std::chrono_literals;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

std::string typesOf(const Table &table) {
  std::string text;
  for (const Table::Column &column : table.columns()) {
    text += (text.empty() ? "" : " ") + column.name + ":" + std::string(columnTypeName(column.type));
  }
  return text;
}

std::string rowOf(const Table &table, size_t row) {
  std::string text;
  for (size_t column = 0; column < table.columns().size(); ++column) {
    text += (column == 0 ? "" : "|") + (table.null(row, column) ? "null" : table.toText(row, column));
  }
  return text;
}

struct Times {
  char when[32];
  char wait[8];
  int64_t nanos;
  NanoTimestamp at;
  NN_FIELDS(Times, when, wait, nanos, at)
};

struct Inner {
  int32_t x;
  int32_t y;
  NN_FIELDS(Inner, x, y)
};

struct Limit {
  char symbol[8];
  int64_t max;
  double ratio;
  NanoDuration window;
  Inner inner;
  uint16_t levels[2];
  bool active;
  uint8_t _pad[3];
  NN_FIELDS(Limit, symbol, max, ratio, window, inner, levels, active)
};

struct Lot {
  int64_t id;
  int64_t qty = 100;
  NN_FIELDS(Lot, id, qty)
};

struct DeskSym {
  NN_SYM("test.Desk", 1)
  MainSymbol h;
  int64_t limit = 1000; // not given to the symbols: their unfilled levels are 0
  NN_FIELDS(DeskSym, h, limit)
};

struct VenueSym {
  NN_SYM("test.Venue", 1)
  MainSymbol h;
  char country[4];
  uint32_t lotSize;
  double tickSize;
  NN_FIELDS(VenueSym, h, country, lotSize, tickSize)
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<VenueSym>();
    return r;
  }();
  return registry;
}

class TempDir {
public:
  TempDir() : _dir("nntable"), _path(_dir.path()) {}
  const std::string &path() const { return _path; }
  void write(const std::string &name, const std::string &text) const { std::ofstream(_path + "/" + name) << text; }

private:
  nntest::TempDir _dir;
  std::string _path;
};

} // namespace

TEST(Table, Csv) {
  const Table table = parseCsv("venues", "\xEF\xBB\xBF"
                                         "name,code,lot,tick,open,big,note\r\n"
                                         "XLON,007,100,0.5,true,18446744073709551615,\"a, \"\"quoted\"\"\nnote\"\r\n"
                                         "\n"
                                         "XNYS,12,,1,false,1,plain\n");
  EXPECT_EQ(table.name(), "venues");
  EXPECT_EQ(table.size(), 2u);
  EXPECT_EQ(typesOf(table), "name:string code:string lot:int tick:float open:bool big:uint note:string");
  EXPECT_EQ(rowOf(table, 0), "XLON|007|100|0.5|true|18446744073709551615|a, \"quoted\"\nnote");
  EXPECT_EQ(rowOf(table, 1), "XNYS|12|null|1|false|1|plain") << "the texts of the numbers of a text column";
  EXPECT_EQ(table.find("tick"), 3);
  EXPECT_EQ(table.find("none"), -1);
  EXPECT_DOUBLE_EQ(table.number(1, 3), 1.0);
  EXPECT_EQ(table.text(0, 0), "XLON");

  EXPECT_EQ(typesOf(parseCsv("t", "a;b\n-1;x\n", ';')), "a:int b:string");
  EXPECT_EQ(typesOf(parseCsv("t", "a\n-1\n18446744073709551615\n")), "a:float") << "no integer type has both";
  EXPECT_EQ(typesOf(parseCsv("t", "a\n1\ntrue\n")), "a:string");
  EXPECT_EQ(parseCsv("t", "a,b\n").size(), 0u);
  EXPECT_EQ(errorOf([] { parseCsv("t", "a,b\n1\n", ',', "f.csv"); }), "f.csv:2: 1 cell, the header has 2");
  EXPECT_EQ(errorOf([] { parseCsv("t", "a,a\n"); }), "csv:1: two columns a");
  EXPECT_EQ(errorOf([] { parseCsv("t", "a\n\"x\n"); }), "csv:2: a quoted cell has no end quote");
  EXPECT_EQ(errorOf([] { parseCsv("t", ""); }), "csv: no header");
}

TEST(Table, Json) {
  const Table array = parseJsonRows("t", R"([
    {"name": "XLON", "lot": 100, "inner": {"x": 1}, "levels": [5, 6]},
    {"name": "XNYS", "lot": 1.5, "inner": {"x": 2, "y": 3}, "flag": true, "code": "007"},
    {"name": null, "lot": 2}
  ])");
  EXPECT_EQ(typesOf(array), "name:string lot:float inner.x:int levels.0:int levels.1:int inner.y:int flag:bool "
                            "code:string");
  EXPECT_EQ(rowOf(array, 0), "XLON|100|1|5|6|null|null|null");
  EXPECT_EQ(rowOf(array, 1), "XNYS|1.5|2|null|null|3|true|007");
  EXPECT_EQ(rowOf(array, 2), "null|2|null|null|null|null|null|null");

  const Table lines = parseJsonRows("t", "{\"a\": 1, \"b\": \"x\"}\n\n{\"a\": \"two\"}\n");
  EXPECT_EQ(typesOf(lines), "a:string b:string");
  EXPECT_EQ(rowOf(lines, 1), "two|null");
  EXPECT_EQ(errorOf([] { parseJsonRows("t", "{\"a\": 1}\n{\"a\": }\n", "f.json"); }).substr(0, 10), "f.json:2: ");
  EXPECT_EQ(errorOf([] { parseJsonRows("t", "[1]"); }), "json: a row is an object");
}

TEST(Table, Convert) {
  Table table = parseCsv("t", "time,wait,n,f,s\n2025-12-20T10:00:00.5Z,1.5s,3,2.0,4\n,,,,\n");
  table.convert(0, ColumnType::Timestamp);
  table.convert(1, ColumnType::Duration);
  table.convert(2, ColumnType::Float);
  table.convert(3, ColumnType::Int);
  table.convert(4, ColumnType::UInt);
  EXPECT_EQ(typesOf(table), "time:timestamp wait:duration n:float f:int s:uint");
  EXPECT_EQ(rowOf(table, 0), "2025-12-20T10:00:00.5Z|1.5s|3|2|4");
  EXPECT_EQ(rowOf(table, 1), "null|null|null|null|null");
  EXPECT_EQ(table.integer(0, 1), 1500000000);
  table.convert(0, ColumnType::String);
  EXPECT_EQ(table.text(0, 0), "2025-12-20T10:00:00.5Z");

  Table wrong = parseCsv("t", "f,s\n2.5,abc\n");
  EXPECT_EQ(errorOf([&] { wrong.convert(0, ColumnType::Int); }),
            "table t, row 1, column f: 2.5 doesn't convert to int");
  EXPECT_EQ(errorOf([&] { wrong.convert(1, ColumnType::Timestamp); }).substr(0, 30), "table t, row 1, column s: abc ");
  EXPECT_EQ(errorOf([&] { wrong.setInt(0, 0, 1); }), "table t: column f is float, not int");
}

TEST(Table, Columns) {
  Table table("t");
  const size_t b = table.addColumn("b", ColumnType::Bool);
  const size_t i = table.addColumn("i", ColumnType::Int);
  const size_t u = table.addColumn("u", ColumnType::UInt);
  const size_t f = table.addColumn("f", ColumnType::Float);
  const size_t s = table.addColumn("s", ColumnType::String);
  const size_t t = table.addColumn("t", ColumnType::Timestamp);
  const size_t d = table.addColumn("d", ColumnType::Duration);
  EXPECT_EQ(table.addRows(200), 0u);
  EXPECT_EQ(table.addRow(), 200u);
  ASSERT_EQ(table.size(), 201u);
  EXPECT_EQ(table.nullCount(i), 201u);
  ASSERT_EQ(table.validity(i).size(), 4u) << "a bit per row";
  EXPECT_EQ(table.validity(i)[3], 0u);

  // From the row 3, 130 values: one of 3 is null
  std::vector<int64_t> ints(130);
  std::vector<uint64_t> valid(3);
  size_t values = 0;
  for (size_t k = 0; k < ints.size(); ++k) {
    ints[k] = int64_t(k) * 10 - 500;
    if (k % 3 != 0) {
      valid[k / 64] |= uint64_t(1) << (k % 64);
      ++values;
    }
  }
  table.setCells<int64_t>(i, 3, ints, valid.data());
  EXPECT_EQ(table.nullCount(i), 201 - values);
  const ColumnCells<int64_t> cells = table.cells<int64_t>(i);
  ASSERT_EQ(cells.size(), 201u);
  for (size_t row = 0; row < table.size(); ++row) {
    const bool set = row >= 3 && row < 133 && (row - 3) % 3 != 0;
    EXPECT_EQ(table.null(row, i), !set) << row;
    EXPECT_EQ((table.validity(i)[row / 64] >> (row % 64) & 1) != 0, set) << row;
    EXPECT_EQ(cells[row], set ? int64_t(row - 3) * 10 - 500 : 0) << "a null cell has 0: " << row;
    EXPECT_EQ(table.integer(row, i), cells[row]);
  }
  // Again, all with values
  table.setCells<int64_t>(i, 0, std::vector<int64_t>(201, 7));
  EXPECT_EQ(table.nullCount(i), 0u);
  EXPECT_TRUE(table.validity(i).empty()) << "empty without nulls";
  EXPECT_EQ(table.integer(200, i), 7);
  table.setCells<int64_t>(i, 199, std::vector<int64_t>{1, 2}, std::vector<uint64_t>{2}.data());
  EXPECT_EQ(table.nullCount(i), 1u);
  EXPECT_TRUE(table.null(199, i) && !table.null(200, i));
  EXPECT_EQ(table.cells<int64_t>(i)[199], 0);
  table.setInt(199, i, -1);
  EXPECT_EQ(table.nullCount(i), 0u);

  const bool bools[] = {true, false, true};
  table.setCells<bool>(b, 10, bools, std::vector<uint64_t>{3}.data());
  EXPECT_EQ(table.nullCount(b), 199u);
  EXPECT_TRUE(table.cells<bool>(b)[10] && !table.cells<bool>(b)[11] && !table.cells<bool>(b)[12]);
  EXPECT_TRUE(table.boolean(10, b) && table.null(12, b));
  table.setCells<uint64_t>(u, 0, std::vector<uint64_t>{UINT64_MAX});
  EXPECT_EQ(table.unsignedInteger(0, u), UINT64_MAX);
  EXPECT_EQ(table.cells<uint64_t>(u)[0], UINT64_MAX);
  table.setCells<double>(f, 200, std::vector<double>{0.25});
  EXPECT_EQ(table.number(200, f), 0.25);
  EXPECT_EQ(table.cells<double>(f)[200], 0.25);
  table.setCells<std::string_view>(s, 5, std::vector<std::string_view>{"abc", "not kept", "x"},
                                   std::vector<uint64_t>{5}.data());
  EXPECT_EQ(table.text(5, s), "abc");
  EXPECT_TRUE(table.null(6, s) && table.text(6, s).empty()) << "a null cell has no text, whatever came with it";
  EXPECT_EQ(table.cells<std::string_view>(s)[7], "x");
  table.setCells<int64_t>(t, 0, std::vector<int64_t>{1500000000});
  table.setCells<int64_t>(d, 0, std::vector<int64_t>{1500000000});
  EXPECT_EQ(table.toText(0, t), "1970-01-01T00:00:01.5Z");
  EXPECT_EQ(table.toText(0, d), "1.5s");

  EXPECT_EQ(errorOf([&] { table.cells<int64_t>(f); }), "table t: column f is float, not kept as int64_t");
  EXPECT_EQ(errorOf([&] { table.cells<int64_t>(u); }), "table t: column u is uint, not kept as int64_t");
  EXPECT_EQ(errorOf([&] { table.cells<std::string_view>(b); }), "table t: column b is bool, not kept as texts");
  EXPECT_EQ(errorOf([&] { table.setCells<double>(i, 0, std::vector<double>{1}); }),
            "table t: column i is int, not kept as double");
  EXPECT_EQ(errorOf([&] { table.setCells<int64_t>(i, 200, std::vector<int64_t>{1, 2}); }),
            "table t: rows 200 to 202 of 201");
  EXPECT_EQ(table.integer(200, i), 2) << "unchanged";

  // A column may be the bytes of a buffer, not aligned
  alignas(8) std::byte bytes[17] = {};
  const int64_t two[] = {-3, 1LL << 40};
  std::memcpy(bytes + 1, two, sizeof(two));
  const ColumnCells<int64_t> unaligned(bytes + 1, 2);
  EXPECT_EQ(unaligned[0], -3);
  EXPECT_EQ(unaligned[1], 1LL << 40);
}

TEST(Table, Texts) {
  const auto textOf = [](size_t row) {
    return row == 1000 ? std::string(100000, 'L') : std::string(row % 300, char('a' + row % 26)) + std::to_string(row);
  };
  Table table("t");
  table.addColumn("s", ColumnType::String);
  table.addRows(5000);
  for (size_t row = 0; row < table.size(); ++row) {
    if (row % 9 != 4) {
      table.setText(row, 0, textOf(row)); // copied: the string dies here
    }
  }
  table.setText(7, 0, "again");
  std::vector<Table> moved;
  moved.push_back(std::move(table));
  moved.emplace_back("other"); // the vector grows
  const Table &kept = moved[0];
  EXPECT_EQ(kept.nullCount(0), 5000u / 9 + 1);
  for (size_t row = 0; row < kept.size(); ++row) {
    ASSERT_EQ(kept.text(row, 0), row == 7 ? "again" : row % 9 == 4 ? "" : textOf(row)) << row;
    ASSERT_EQ(kept.null(row, 0), row % 9 == 4) << row;
  }
  EXPECT_EQ(kept.toText(1000, 0).size(), 100000u);
}

// Columns that keep a buffer, such as a kdb+ message: their cells are its bytes, not aligned, kept with the table and
// not copied; texts are views of it. A write copies the cells of the column first, and the buffer stays as it was.
TEST(Table, BorrowedColumns) {
  constexpr size_t Rows = 130;
  struct Buffer {
    std::vector<std::byte> bytes;
    bool *freed;
    ~Buffer() { *freed = true; }
  };
  bool freed = false;
  auto buffer = std::make_shared<Buffer>(std::vector<std::byte>(1 + Rows * 8 + Rows * 8 + Rows + 1000), &freed);
  std::byte *at = buffer->bytes.data() + 1; // not aligned
  std::byte *ints = at, *floats = at + Rows * 8, *bools = at + Rows * 16;
  char *texts = reinterpret_cast<char *>(at + Rows * 17);
  std::vector<std::string_view> views(Rows);
  std::vector<uint64_t> valid(3);
  for (size_t row = 0; row < Rows; ++row) {
    const int64_t i = row % 7 == 3 ? 0 : int64_t(row) * 1000 - 50; // null: 0
    const double f = double(row) / 4;
    std::memcpy(ints + row * 8, &i, 8);
    std::memcpy(floats + row * 8, &f, 8);
    bools[row] = std::byte(row % 2);
    if (row % 7 != 3) {
      valid[row / 64] |= uint64_t(1) << (row % 64);
    }
    if (row % 10 != 0) { // an empty one is null
      views[row] = std::string_view(texts + row, row % 5 + 1);
      std::memset(texts + row, 'a' + int(row % 26), 1);
    }
  }
  std::optional<Table> table(std::in_place, "t");
  table->addRows(Rows);
  const size_t i = table->addColumn("i", ColumnType::Int, buffer, ints, valid);
  const size_t f = table->addColumn("f", ColumnType::Float, buffer, floats);
  const size_t b = table->addColumn("b", ColumnType::Bool, buffer, bools);
  const size_t d = table->addColumn("d", ColumnType::Duration, buffer, ints);
  const size_t s = table->addColumn("s", views, buffer);
  const size_t owned = table->addColumn("o", ColumnType::Int);
  buffer.reset(); // the table keeps it

  EXPECT_EQ(table->cells<int64_t>(i).data(), ints) << "not copied";
  EXPECT_EQ(table->cells<double>(f).data(), floats);
  EXPECT_EQ(table->cells<bool>(b).data(), bools);
  EXPECT_EQ(table->nullCount(i), Rows / 7 + 1);
  EXPECT_EQ(table->nullCount(f), 0u);
  EXPECT_TRUE(table->validity(f).empty());
  EXPECT_EQ(table->validity(i)[2] >> 2, 0u) << "no bit after the last row";
  EXPECT_EQ(table->nullCount(s), Rows / 10);
  EXPECT_EQ(table->nullCount(owned), Rows);
  for (size_t row = 0; row < Rows; ++row) {
    ASSERT_EQ(table->null(row, i), row % 7 == 3) << row;
    ASSERT_EQ(table->integer(row, i), row % 7 == 3 ? 0 : int64_t(row) * 1000 - 50) << row;
    ASSERT_EQ(table->number(row, f), double(row) / 4) << row;
    ASSERT_EQ(table->boolean(row, b), row % 2 == 1) << row;
    ASSERT_EQ(table->null(row, s), row % 10 == 0) << row;
    ASSERT_EQ(table->text(row, s).data(), row % 10 == 0 ? nullptr : texts + row) << "a view of the buffer: " << row;
  }
  EXPECT_EQ(table->toText(4, d), "3.95us");

  // A write copies the column, whose other cells stay; the buffer doesn't change
  table->setInt(3, i, 42);
  EXPECT_NE(table->cells<int64_t>(i).data(), ints);
  EXPECT_EQ(table->integer(3, i), 42);
  EXPECT_EQ(table->integer(4, i), 3950);
  EXPECT_EQ(table->nullCount(i), Rows / 7);
  EXPECT_EQ(table->integer(3, d), 0) << "the buffer as it was";
  table->setCells<double>(f, 1, std::vector<double>{-1});
  EXPECT_NE(table->cells<double>(f).data(), floats);
  EXPECT_EQ(table->number(1, f), -1);
  EXPECT_EQ(table->number(2, f), 0.5);
  table->setText(0, s, "new");
  EXPECT_EQ(table->text(0, s), "new");
  EXPECT_EQ(table->text(1, s).data(), texts + 1) << "the other texts are still views";
  table->addRow();
  EXPECT_NE(table->cells<bool>(b).data(), bools) << "copied to grow";
  EXPECT_TRUE(table->boolean(1, b) && table->null(Rows, b));
  EXPECT_EQ(table->integer(Rows - 2, d), int64_t(Rows - 2) * 1000 - 50);
  table->convert(d, ColumnType::String);
  EXPECT_EQ(table->text(5, d), "4.95us");

  // The table moves, the buffer with it, and goes when the table goes
  std::vector<Table> moved;
  moved.push_back(std::move(*table));
  table.reset();
  moved.emplace_back("other");
  EXPECT_EQ(moved[0].text(1, s).data(), texts + 1);
  EXPECT_FALSE(freed);
  moved.erase(moved.begin());
  EXPECT_TRUE(freed);

  Table again("again");
  again.addRows(2);
  auto bytes = std::make_shared<std::vector<std::byte>>(16);
  again.addColumn("i", ColumnType::Int, bytes, bytes->data());
  const std::weak_ptr<std::vector<std::byte>> held = bytes;
  bytes.reset(); // the table has the last one: clearRows() must not read the cells it lets go (ASan)
  again.clearRows();
  EXPECT_TRUE(held.expired()) << "clearRows() lets the buffer go";
  bytes = std::make_shared<std::vector<std::byte>>(16);
  EXPECT_EQ(again.size(), 0u);
  again.addRows(1);
  again.setInt(0, 0, 5);
  EXPECT_EQ(again.integer(0, 0), 5);

  EXPECT_EQ(errorOf([&] { again.addColumn("s", ColumnType::String, bytes, bytes->data()); }),
            "table again: column s: the texts of a buffer are views of it");
  EXPECT_EQ(errorOf([&] { again.addColumn("i", ColumnType::Int, bytes, bytes->data()); }),
            "table again has two columns i");
  EXPECT_EQ(errorOf([&] { again.addColumn("v", ColumnType::Int, bytes, bytes->data(), std::vector<uint64_t>(2)); }),
            "table again: column v: 2 words of validity for 1 rows");
  EXPECT_EQ(errorOf([&] { again.addColumn("t", std::vector<std::string_view>(3), bytes); }),
            "table again: column t: 3 texts for 1 rows");
}

// A null cell leaves the default of the field, 0 in a symbol
TEST(Table, RowsKeepDefaults) {
  const Table lots = parseCsv("lots", "id,qty\n1,5\n2,\n");
  const std::vector<Lot> read = lots.rows<Lot>();
  ASSERT_EQ(read.size(), 2u);
  EXPECT_EQ(read[0].qty, 5);
  EXPECT_EQ(read[1].qty, 100);

  const Table desks = parseCsv("desks", "name,limit\nD1,\n");
  const std::vector<DeskSym> symbols = desks.rows<DeskSym>();
  ASSERT_EQ(symbols.size(), 1u);
  EXPECT_EQ(symbols[0].limit, 0) << "rows<T>() made it T{}, the reader gives it 0";
}

// A batch: the rows go, the columns stay, and the table is filled again
TEST(Table, ClearRows) {
  Table table("t");
  table.addColumn("i", ColumnType::Int);
  table.addColumn("s", ColumnType::String);
  const auto fill = [&](size_t rows, int64_t base) {
    table.addRows(rows);
    for (size_t row = 0; row < rows; ++row) {
      if (row % 5 != 2) {
        table.setInt(row, 0, base + int64_t(row));
        table.setText(row, 1, row == 3 ? std::string(5000, 'L') : "t" + std::to_string(base + int64_t(row)));
      }
    }
  };
  fill(300, 0);
  table.clearRows();
  EXPECT_EQ(table.size(), 0u);
  ASSERT_EQ(table.columns().size(), 2u);
  EXPECT_EQ(table.columns()[1].name, "s");
  EXPECT_EQ(table.nullCount(0), 0u);
  EXPECT_TRUE(table.validity(1).empty());
  fill(70, 1000);
  ASSERT_EQ(table.size(), 70u);
  EXPECT_EQ(table.nullCount(0), 14u);
  EXPECT_EQ(table.nullCount(1), 14u);
  ASSERT_EQ(table.validity(0).size(), 2u);
  EXPECT_EQ(table.validity(0)[1] >> 6, 0u) << "no bit after the last row";
  for (size_t row = 0; row < 70; ++row) {
    ASSERT_EQ(table.null(row, 1), row % 5 == 2) << row;
    if (row % 5 != 2) {
      ASSERT_EQ(table.integer(row, 0), 1000 + int64_t(row)) << row;
      ASSERT_EQ(table.text(row, 1), row == 3 ? std::string(5000, 'L') : "t" + std::to_string(1000 + row)) << row;
    }
  }
}

TEST(Table, Rows) {
  const Table table = parseCsv("limits", "symbol,max,ratio,window,inner.x,inner.y,levels.0,levels.1,active,extra\n"
                                         "AAPL,100,0.25,1.5s,1,2,3,4,true,x\n"
                                         "MSFT,,7,500ms,,,,,false,\n");
  const std::vector<Limit> limits = table.rows<Limit>();
  ASSERT_EQ(limits.size(), 2u);
  EXPECT_EQ(Limit::ToJson(limits[0]),
            R"({"symbol":"AAPL","max":100,"ratio":0.25,"window":"1.5s","inner":{"x":1,"y":2},)"
            R"("levels":[3,4],"active":true})");
  EXPECT_EQ(Limit::ToJson(limits[1]), R"({"symbol":"MSFT","max":0,"ratio":7,"window":"500ms","inner":{"x":0,"y":0},)"
                                      R"("levels":[0,0],"active":false})")
      << "null cells leave 0";

  EXPECT_EQ(errorOf([] { parseCsv("t", "symbol\nA\n").rows<Limit>(); }),
            "table t has no column max, ratio, window, inner.x, inner.y, levels.0, levels.1, active for Limit");
  const Table big = parseCsv("t", "symbol,max,ratio,window,inner.x,inner.y,levels.0,levels.1,active\n"
                                  "TOOLONGNAME,1,1,1s,1,1,70000,1,true\n");
  EXPECT_EQ(errorOf([&] { big.rows<Limit>(); }), "table t, row 1, column symbol: a text of 11 bytes, at most 8");
  const Table levels = parseCsv("t", "symbol,max,ratio,window,inner.x,inner.y,levels.0,levels.1,active\n"
                                     "A,1,1,1s,1,1,70000,1,true\n");
  EXPECT_EQ(errorOf([&] { levels.rows<Limit>(); }), "table t, row 1, column levels.0: 70000 doesn't fit in 2 bytes");
  const Table late = parseCsv("t", "symbol,max,ratio,window,inner.x,inner.y,levels.0,levels.1,active\n"
                                   "A,1,1,1s,1,1,1,1,true\n"
                                   "B,1,1,1s,1,1,1,1,true\n"
                                   "C,1,1,1s,1,3000000000,1,1,true\n");
  EXPECT_EQ(errorOf([&] { late.rows<Limit>(); }), "table t, row 3, column inner.y: 3000000000 doesn't fit in 4 bytes");
}

TEST(Table, TimesIntoOtherFields) {
  Table table = parseCsv("t", "when,wait,nanos,at\n2025-12-20T10:00:00.5Z,1.5s,1.5s,2025-12-20T10:00:00Z\n");
  table.convert(0, ColumnType::Timestamp);
  table.convert(1, ColumnType::Duration);
  table.convert(2, ColumnType::Duration);
  table.convert(3, ColumnType::Timestamp);
  const std::vector<Times> rows = table.rows<Times>();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_STREQ(rows[0].when, "2025-12-20T10:00:00.5Z") << "a string field gets the text";
  EXPECT_STREQ(rows[0].wait, "1.5s");
  EXPECT_EQ(rows[0].nanos, 1500000000);
  EXPECT_EQ(rows[0].at.time_since_epoch().count(), table.integer(0, 3));

  Table wrong = parseCsv("t", "when,wait,nanos,at\nx,1s,1s,2s\n");
  for (size_t column = 1; column < 4; ++column) {
    wrong.convert(column, ColumnType::Duration);
  }
  EXPECT_EQ(errorOf([&] { wrong.rows<Times>(); }), "table t, row 1, column at: 2s is not a time");
}

TEST(Table, EngineConfig) {
  TempDir dir;
  dir.write("venues.csv", "name,country,lotSize,tickSize\nXLON,GB,100,0.5\nXNYS,US,1,0.01\n");
  dir.write("fees.jsonl", "{\"venue\": \"XLON\", \"fee\": 1}\n{\"venue\": \"XNYS\", \"fee\": 2.5}\n");
  Engine engine(registry());
  engine.configure(parseYaml(R"(
tables:
  - { name: venues, csv: venues.csv }
  - { name: fees, json: fees.jsonl, types: { fee: float } }
  - name: limits
    rows:
      - { symbol: AAPL, max: 100, window: 1s }
      - { symbol: "007", max: 5 }
symbols:
  - { type: test.Venue, capacity: 4, table: venues }
)",
                             dir.path() + "/engine.yaml"));
  EXPECT_EQ(engine.tableNames(), (std::vector<std::string>{"venues", "fees", "limits"}));
  EXPECT_EQ(typesOf(engine.table("fees")), "venue:string fee:float");
  EXPECT_EQ(typesOf(engine.table("limits")), "symbol:string max:int window:string");
  EXPECT_EQ(rowOf(engine.table("limits"), 1), "007|5|null");
  EXPECT_EQ(engine.findTable("none"), nullptr);
  EXPECT_EQ(errorOf([&] { engine.table("none"); }), "no table none: the tables are venues, fees, limits");

  SymbolTable<VenueSym> venues = engine.getSymbolTable<VenueSym>();
  ASSERT_EQ(venues.size(), 2u);
  EXPECT_EQ(VenueSym::ToJson(venues.at(1)), R"({"h":{"name":"XNYS"},"country":"US","lotSize":1,"tickSize":0.01})");
  EXPECT_EQ(venues.find(VenueSym{.h = MainSymbol::of("XLON")}), 0u);
}

TEST(Table, ConfigErrors) {
  TempDir dir;
  dir.write("venues.csv", "name,country,lotSize,tickSize\nXLON,GB,100,0.5\nXLON,FR,1,1\n");
  const auto configError = [&](const std::string &config) {
    return errorOf([&] {
      Engine engine(registry());
      engine.configure(parseYaml(config, dir.path() + "/engine.yaml"));
    });
  };
  const auto has = [](const std::string &error, const std::string &part) {
    return error.find(part) != std::string::npos;
  };
  std::string error = configError("tables: [{ name: t }]");
  EXPECT_TRUE(has(error, "table t has no format: csv, json, rows")) << error;
  error = configError("tables: [{ name: t, csv: a.csv, json: b.json }]");
  EXPECT_TRUE(has(error, "table t has two formats, csv and json")) << error;
  error = configError("tables: [{ name: t, json: a.json, delimiter: ';' }]");
  EXPECT_TRUE(has(error, "unknown key delimiter in table t: name, json, columns, types")) << error;
  error = configError("tables: [{ name: t, csv: none.csv }]");
  EXPECT_TRUE(has(error, "table t: can't read " + dir.path() + "/none.csv")) << error;
  error = configError("tables: [{ name: t, csv: venues.csv, delimiter: ';;' }]");
  EXPECT_TRUE(has(error, "delimiter: one character")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1 }], types: { b: int } }]");
  EXPECT_TRUE(has(error, "table t has no column b")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1 }], types: { a: decimal } }]");
  EXPECT_TRUE(has(error, "unknown type decimal")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1 }] }, { name: t, rows: [] }]");
  EXPECT_TRUE(has(error, "two tables t")) << error;
  error = configError("tables: [{ name: t, csv: venues.csv }]\nsymbols: [{ type: test.Venue, capacity: 4, table: t }]");
  EXPECT_TRUE(has(error, "table t, row 2: symbol XLON is there already, in row 1")) << error;
  error = configError("tables: [{ name: t, csv: venues.csv }]\nsymbols: [{ type: test.Venue, capacity: 1, table: t }]");
  EXPECT_TRUE(has(error, "table t has 2 symbols, the symbol table test.Venue has room for 1")) << error;
  error = configError("symbols: [{ type: test.Venue, capacity: 1, table: none }]");
  EXPECT_TRUE(has(error, "no table none")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1 }], columns: [a] }]");
  EXPECT_TRUE(has(error, "columns: a map of fields and their columns")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1 }], columns: { b: c } }]");
  EXPECT_TRUE(has(error, "table t has no column c")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1, b: 2 }], columns: { b: a } }]");
  EXPECT_TRUE(has(error, "table t would have two columns b")) << error;
  error = configError("tables: [{ name: t, rows: [{ a: 1, b: 2 }], columns: { c: a, d: a } }]");
  EXPECT_TRUE(has(error, "table t: the column a is renamed twice")) << error;
  error = configError("tables: [{ name: t, rows: [{ px: 1 }], columns: { price: px }, types: { px: float } }]");
  EXPECT_TRUE(has(error, "table t has no column px")) << error; // types name the columns after columns
}

// The columns of a table named for the fields that read them: a file from elsewhere, without renaming its header
TEST(Table, ColumnsOfTheConfig) {
  TempDir dir;
  dir.write("venues.csv", "mic,cc,lot,tick\nXLON,GB,100,0.5\nXNYS,US,1,0.01\n");
  Engine engine(registry());
  engine.configure(parseYaml(R"(
tables:
  - name: venues
    csv: venues.csv
    columns: { name: mic, country: cc, lotSize: lot, tickSize: tick }
    types: { lotSize: float }
symbols:
  - { type: test.Venue, capacity: 4, table: venues }
)",
                             dir.path() + "/engine.yaml"));
  EXPECT_EQ(typesOf(engine.table("venues")), "name:string country:string lotSize:float tickSize:float");
  SymbolTable<VenueSym> venues = engine.getSymbolTable<VenueSym>();
  ASSERT_EQ(venues.size(), 2u);
  EXPECT_EQ(VenueSym::ToJson(venues.at(0)), R"({"h":{"name":"XLON"},"country":"GB","lotSize":100,"tickSize":0.5})");

  // All at once: two columns swap their names
  Engine swapped(registry());
  swapped.configure(
      parseYaml("tables: [{ name: t, rows: [{ a: 1, b: x }], columns: { a: b, b: a } }]", dir.path() + "/engine.yaml"));
  EXPECT_EQ(typesOf(swapped.table("t")), "b:int a:string");
}

// The columns of a record, renamed by the map of a config: what the nodes of PostgreSQL use
TEST(Table, RenameColumns) {
  const auto names = [](const std::vector<detail::RecordColumn> &columns) {
    std::string text;
    for (const detail::RecordColumn &column : columns) {
      text += (text.empty() ? "" : " ") + column.name;
    }
    return text;
  };
  const auto renamed = [&](const RecordInfo &info, const std::string &yaml, std::string_view symbol = {}) {
    std::vector<detail::RecordColumn> columns = detail::recordColumns(info);
    const ConfigValue config = parseYaml(yaml, "test.yaml");
    renameColumns(columns, config["columns"], "type T", "test.yaml:1", symbol);
    return names(columns);
  };
  const RecordInfo &limit = RecordInfoOf<Limit>::get();
  const RecordInfo &venue = RecordInfoOf<VenueSym>::get();
  // Without a map, or an empty one: the names of the fields
  EXPECT_EQ(renamed(limit, "a: 1"), "symbol max ratio window inner.x inner.y levels.0 levels.1 active");
  EXPECT_EQ(renamed(limit, "columns: {}"), "symbol max ratio window inner.x inner.y levels.0 levels.1 active");
  EXPECT_EQ(renamed(limit, "columns: { max: limit_max, inner.x: ix, levels.1: l1 }"),
            "symbol limit_max ratio window ix inner.y levels.0 l1 active");
  EXPECT_EQ(renamed(limit, "columns: { 'levels[1]': l1, 'levels[0]': l0 }"),
            "symbol max ratio window inner.x inner.y l0 l1 active");
  // A field of a symbol's parent by its short name, or its whole one
  EXPECT_EQ(renamed(venue, "columns: { name: mic }"), "mic country lotSize tickSize");
  EXPECT_EQ(renamed(venue, "columns: { h.name: mic }"), "mic country lotSize tickSize");
  // All at once: two fields swap their columns
  EXPECT_EQ(renamed(limit, "columns: { max: ratio, ratio: max }"),
            "symbol ratio max window inner.x inner.y levels.0 levels.1 active");
  // A field that takes the symbol's column is moved away from it
  EXPECT_EQ(renamed(limit, "columns: { symbol: code }", "symbol"),
            "code max ratio window inner.x inner.y levels.0 levels.1 active");

  EXPECT_EQ(errorOf([&] { renamed(limit, "columns: [max]"); }),
            "test.yaml:1:10: columns: a map of fields and their columns, e.g. {price: px}");
  EXPECT_EQ(errorOf([&] { renamed(limit, "columns: { price: px }"); }),
            "test.yaml:1:19: columns: type T has no field price");
  EXPECT_EQ(errorOf([&] { renamed(limit, "columns: { max: '' }"); }), "test.yaml:1:17: columns: max: an empty column");
  EXPECT_EQ(errorOf([&] { renamed(venue, "columns: { name: mic, h.name: code }"); }),
            "test.yaml:1:31: columns: the field h.name is named twice");
  EXPECT_EQ(errorOf([&] { renamed(limit, "columns: { max: ratio }"); }),
            "test.yaml:1:10: columns: two fields of type T have the column ratio");
  EXPECT_EQ(errorOf([&] { renamed(limit, "a: 1", "symbol"); }),
            "test.yaml:1: type T: the column symbol is the symbol's name: give the field another column with columns, "
            "or the symbol's column another name with symbol");
  EXPECT_EQ(errorOf([&] { renamed(limit, "columns: { max: sym }", "sym"); }),
            "test.yaml:1:10: type T: the column sym is the symbol's name: give the field another column with "
            "columns, or the symbol's column another name with symbol");
  EXPECT_EQ(errorOf([&] { renamed(limit, "columns: { 'levels[2]': l2 }"); }),
            "test.yaml:1:25: columns: type T has no field levels[2]");

  // What isn't a column of the record goes to others (PgPublisher: a path), which may refuse it
  const auto withOthers = [&](const std::string &yaml) {
    std::vector<detail::RecordColumn> columns = detail::recordColumns(limit);
    std::string added;
    renameColumns(columns, parseYaml(yaml, "test.yaml")["columns"], "type T", "test.yaml:1", "sym",
                  [&](const std::string &field, const std::string &column) {
                    if (field == "bad") {
                      throw std::invalid_argument("bad is no path");
                    }
                    added += " " + field + ">" + column;
                  });
    return names(columns) + " +" + added;
  };
  EXPECT_EQ(withOthers("columns: { max: m, 'levels[]': all, flow.maxQty: q, 'levels[1]': l1 }"),
            "symbol m ratio window inner.x inner.y levels.0 l1 active + levels[]>all flow.maxQty>q");
  EXPECT_EQ(errorOf([&] { withOthers("columns: { bad: b }"); }), "test.yaml:1:17: columns: type T: bad is no path");
  EXPECT_EQ(errorOf([&] { withOthers("columns: { bad: '' }"); }), "test.yaml:1:17: columns: bad: an empty column");
  EXPECT_EQ(errorOf([&] { withOthers("columns: { x.y: max }"); }),
            "test.yaml:1:10: columns: two fields of type T have the column max");
  EXPECT_EQ(errorOf([&] { withOthers("columns: { x.y: z, a.b: z }"); }),
            "test.yaml:1:10: columns: two fields of type T have the column z");
  EXPECT_EQ(errorOf([&] { withOthers("columns: { x.y: sym }"); }),
            "test.yaml:1:10: type T: the column sym is the symbol's name: give the field another column with "
            "columns, or the symbol's column another name with symbol");
}

namespace {

// A format of a test: "a,b" gives a column per letter, one row
Table readLetters(const TableSource &source) {
  TableBuilder builder(source.name);
  builder.addRow();
  for (const char c : source.value.asString()) {
    if (c != ',') {
      builder.setInt(builder.column(std::string(1, c)), source.entry["value"].asInt());
    }
  }
  return builder.finish();
}

} // namespace

TEST(Table, RegisteredFormat) {
  Registry types;
  types.addTableFormat("letters", &readLetters, {"value"});
  Engine engine(types);
  engine.configure(parseYaml("tables: [{ name: t, letters: 'a,b', value: 7 }]", "test.yaml"));
  EXPECT_EQ(typesOf(engine.table("t")), "a:int b:int");
  EXPECT_EQ(rowOf(engine.table("t"), 0), "7|7");
  types.addTableFormat("letters", &readLetters);
  EXPECT_TRUE(types.errors().empty());
  types.addTableFormat("letters", [](const TableSource &) { return Table(); });
  EXPECT_EQ(types.errors().back(), "table format letters is registered twice, with two readers");
}
