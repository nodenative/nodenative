#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>

#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

using namespace native::engine;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

[[maybe_unused]] std::string typesOf(const Table &table) {
  std::string text;
  for (const Table::Column &column : table.columns()) {
    text += (text.empty() ? "" : " ") + column.name + ":" + std::string(columnTypeName(column.type));
  }
  return text;
}

[[maybe_unused]] std::string rowOf(const Table &table, size_t row) {
  std::string text;
  for (size_t column = 0; column < table.columns().size(); ++column) {
    text += (column == 0 ? "" : "|") + (table.null(row, column) ? "null" : table.toText(row, column));
  }
  return text;
}

class TempDir {
public:
  TempDir() : _dir("nnduck"), _path(_dir.path()) {}
  const std::string &path() const { return _path; }
  void write(const std::string &name, const std::string &text) const { std::ofstream(_path + "/" + name) << text; }

private:
  nntest::TempDir _dir;
  std::string _path;
};

} // namespace

#if NNATIVE_DUCKDB

TEST(DuckDb, QueryOverTables) {
  Engine engine;
  engine.addTable(parseCsv("venues", "name,country\nXLON,GB\nXNYS,US\nXPAR,FR\n"));
  engine.configure(
      parseYaml("tables: [{ name: fees, rows: [{ venue: XLON, fee: 1.5 }, { venue: XNYS, fee: 2 }] }]", "test.yaml"));
  const Table joined =
      engine.query("SELECT v.name, v.country, f.fee FROM venues v LEFT JOIN fees f ON f.venue = v.name "
                   "ORDER BY v.name");
  EXPECT_EQ(typesOf(joined), "name:string country:string fee:float");
  ASSERT_EQ(joined.size(), 3u);
  EXPECT_EQ(rowOf(joined, 0), "XLON|GB|1.5");
  EXPECT_EQ(rowOf(joined, 1), "XNYS|US|2");
  EXPECT_EQ(rowOf(joined, 2), "XPAR|FR|null");
  // A table added after the first query is in the database too
  engine.addTable(parseCsv("late", "a\n1\n"));
  EXPECT_EQ(rowOf(engine.query("SELECT count(*) AS n FROM late"), 0), "1");
  EXPECT_NE(errorOf([&] { engine.query("SELECT * FROM none"); }).find("Table with name none does not exist"),
            std::string::npos);
}

// Each type of column goes into DuckDB and back
TEST(DuckDb, Types) {
  Engine engine;
  Table table("all");
  for (const auto &[name, type] : std::vector<std::pair<std::string, ColumnType>>{{"b", ColumnType::Bool},
                                                                                  {"i", ColumnType::Int},
                                                                                  {"u", ColumnType::UInt},
                                                                                  {"f", ColumnType::Float},
                                                                                  {"s", ColumnType::String},
                                                                                  {"t", ColumnType::Timestamp},
                                                                                  {"d", ColumnType::Duration}}) {
    table.addColumn(name, type);
  }
  table.addRow();
  table.setBool(0, 0, true);
  table.setInt(0, 1, -5);
  table.setUInt(0, 2, 18446744073709551615u);
  table.setFloat(0, 3, 0.25);
  table.setText(0, 4, "a \"quoted\" text that is longer than twelve bytes");
  table.setTimestamp(0, 5, native::util::parseTimestamp("2025-12-20T10:00:00.123456789Z"));
  table.setDuration(0, 6, native::util::parseDuration("1.5s"));
  table.addRow(); // nulls
  engine.addTable(std::move(table));
  const Table back = engine.query("SELECT * FROM \"all\"");
  EXPECT_EQ(typesOf(back), "b:bool i:int u:uint f:float s:string t:timestamp d:duration");
  EXPECT_EQ(rowOf(back, 0), "true|-5|18446744073709551615|0.25|a \"quoted\" text that is longer than twelve "
                            "bytes|2025-12-20T10:00:00.123456789Z|1.5s");
  EXPECT_EQ(rowOf(back, 1), "null|null|null|null|null|null|null");

  const Table duck =
      engine.query("SELECT 1::TINYINT AS ti, 70000::UINTEGER AS ui, 12.34::DECIMAL(10, 2) AS dec, "
                   "12345678901234567890.5::DECIMAL(38, 1) AS big, 2::HUGEINT AS huge, "
                   "DATE '2025-12-20' AS day, TIME '10:00:01.5' AS clock, INTERVAL 2 DAY AS days, "
                   "TIMESTAMP '2025-12-20 10:00:00.5' AS us, 'x'::ENUM ('w', 'x') AS e, 1.5::FLOAT AS fl");
  EXPECT_EQ(typesOf(duck), "ti:int ui:int dec:float big:float huge:float day:timestamp clock:duration days:duration "
                           "us:timestamp e:string fl:float");
  EXPECT_EQ(rowOf(duck, 0), "1|70000|12.34|12345678901234569216|2|2025-12-20T00:00:00Z|600.025m|2d|"
                            "2025-12-20T10:00:00.5Z|x|1.5")
      << "a TIME is the duration since midnight; DECIMAL(38) is a double";
  // Negative: HUGEINT (sum() of BIGINT) and DECIMAL of more than 18 digits, kept as a HUGEINT
  const Table negative = engine.query("SELECT -1::HUGEINT AS one, sum(x) AS total, -12.34::DECIMAL(30, 2) AS dec, "
                                      "(-170141183460469231731687303715884105728)::HUGEINT AS least, "
                                      "-18446744073709551616::HUGEINT AS word FROM (VALUES (-3::BIGINT), (2)) v(x)");
  EXPECT_EQ(typesOf(negative), "one:float total:float dec:float least:float word:float");
  EXPECT_EQ(rowOf(negative, 0), "-1|-1|-12.34|-1.7014118346046923e+38|-18446744073709551616");
  EXPECT_NE(errorOf([&] { engine.query("SELECT [1, 2] AS l"); }).find("column l has a type that a table doesn't have"),
            std::string::npos);
  EXPECT_NE(errorOf([&] { engine.query("SELECT INTERVAL 1 MONTH AS m"); }).find("an interval of months"),
            std::string::npos);
  EXPECT_EQ(errorOf([&] { engine.query("SELECT 1 AS a, 2 AS a"); }), "two columns a in the result: rename one (AS)");
}

TEST(DuckDb, Chunks) {
  // More rows than a chunk of DuckDB (2048), nulls in all columns at other rows
  Engine engine;
  Table table("big");
  for (const auto &[name, type] : std::vector<std::pair<std::string, ColumnType>>{{"b", ColumnType::Bool},
                                                                                  {"i", ColumnType::Int},
                                                                                  {"u", ColumnType::UInt},
                                                                                  {"f", ColumnType::Float},
                                                                                  {"s", ColumnType::String},
                                                                                  {"t", ColumnType::Timestamp},
                                                                                  {"d", ColumnType::Duration}}) {
    table.addColumn(name, type);
  }
  const size_t rows = 5000;
  table.addRows(rows);
  for (size_t row = 0; row < rows; ++row) {
    const auto set = [&](size_t column) { return (row + column) % 7 != 0; };
    const auto n = int64_t(row);
    set(0) ? table.setBool(row, 0, row % 2 == 0) : void();
    set(1) ? table.setInt(row, 1, n * 1000 - 7) : void();
    set(2) ? table.setUInt(row, 2, UINT64_MAX - uint64_t(row)) : void();
    set(3) ? table.setFloat(row, 3, double(n) / 4) : void();
    set(4) ? table.setText(row, 4, "text of the row " + std::to_string(row)) : void();
    set(5) ? table.setTimestamp(row, 5, native::util::NanoTimestamp(native::util::NanoDuration(n * 1000000001)))
           : void();
    set(6) ? table.setDuration(row, 6, native::util::NanoDuration(n * 1000)) : void();
  }
  engine.addTable(std::move(table));
  const Table &in = engine.table("big");
  const Table back = engine.query("SELECT * FROM big");
  ASSERT_EQ(back.size(), rows);
  for (size_t row = 0; row < rows; ++row) {
    ASSERT_EQ(rowOf(back, row), rowOf(in, row)) << row;
  }
  for (size_t column = 0; column < 7; ++column) {
    EXPECT_EQ(back.nullCount(column), in.nullCount(column));
  }

  // The types that are converted, with nulls
  const Table types =
      engine.query("SELECT CASE WHEN i % 5 = 0 THEN NULL ELSE i::INTEGER END AS i32, "
                   "CASE WHEN i % 5 = 1 THEN NULL ELSE (i / 2)::FLOAT END AS fl, "
                   "CASE WHEN i % 5 = 2 THEN NULL ELSE (i / 100)::DECIMAL(10, 2) END AS dec, "
                   "CASE WHEN i % 5 = 3 THEN NULL ELSE 'a text of the row ' || i END AS s, "
                   "CASE WHEN i % 5 = 4 THEN NULL ELSE (DATE '2025-01-01' + i::INTEGER) END AS day, "
                   "CASE WHEN i % 5 = 0 THEN NULL ELSE TO_SECONDS(i) END AS secs, "
                   "CASE WHEN i % 5 = 1 THEN NULL ELSE TIMESTAMP '2025-01-01' + TO_SECONDS(i) END AS us, "
                   "CASE WHEN i % 5 = 2 THEN NULL ELSE i::HUGEINT END AS huge "
                   "FROM range(5000) t(i) ORDER BY i");
  ASSERT_EQ(types.size(), 5000u);
  EXPECT_EQ(typesOf(types), "i32:int fl:float dec:float s:string day:timestamp secs:duration us:timestamp huge:float");
  EXPECT_EQ(rowOf(types, 0), "null|0|0|a text of the row 0|2025-01-01T00:00:00Z|null|2025-01-01T00:00:00Z|0");
  EXPECT_EQ(rowOf(types, 4097), "4097|2048.5|null|a text of the row 4097|2036-03-21T00:00:00Z|4097s|"
                                "2025-01-01T01:08:17Z|null");
  EXPECT_EQ(rowOf(types, 4098), "4098|2049|40.98|null|2036-03-22T00:00:00Z|68.3m|2025-01-01T01:08:18Z|4098");
  EXPECT_EQ(rowOf(types, 4999), "4999|2499.5|49.99|a text of the row 4999|null|4999s|2025-01-01T01:23:19Z|4999");
  for (size_t column = 0; column < 8; ++column) {
    EXPECT_EQ(types.nullCount(column), 1000u) << column;
  }
  EXPECT_EQ(errorOf([&] {
              engine.query("SELECT CASE WHEN i = 3000 THEN INTERVAL 1 MONTH ELSE INTERVAL 1 DAY END AS m "
                           "FROM range(5000) t(i) ORDER BY i");
            }),
            "column m, row 3001: an interval of months has no fixed duration");
}

// A CASE without ELSE leaves the memory of its null rows as it was: an interval of months there, where an earlier
// query left one, must not fail the query. Their memory differs from run to run, hence the repeats.
TEST(DuckDb, NullCellsAreNotRead) {
  Engine engine;
  for (int i = 0; i < 8; ++i) {
    const Table many = engine.query("SELECT CASE WHEN i % 2 = 1 THEN INTERVAL (i) DAY END AS m FROM range(5000) t(i)");
    ASSERT_EQ(many.size(), 5000u);
    EXPECT_EQ(many.nullCount(0), 2500u);
    EXPECT_EQ(many.toText(4999, 0), "4999d");
    const Table few = engine.query("SELECT CASE WHEN i >= 2 THEN INTERVAL 1 DAY END AS m FROM range(4) t(i)");
    EXPECT_TRUE(few.null(0, 0) && few.null(1, 0));
    EXPECT_EQ(few.toText(3, 0), "1d");
  }
}

TEST(DuckDb, TextsAreUtf8) {
  Engine engine;
  Table table("bad");
  table.addColumn("s", ColumnType::String);
  table.addRows(2);
  table.setText(0, 0, "fine");
  table.setText(1, 0, "not \xff UTF-8");
  engine.addTable(std::move(table));
  const std::string error = errorOf([&] { engine.query("SELECT * FROM bad"); });
  EXPECT_EQ(error.substr(0, 28), "table bad, row 2, column s: ") << error;
}

TEST(DuckDb, SqlAndParquetTables) {
  TempDir dir;
  dir.write("venues.csv", "name,country,lotSize\nXLON,GB,100\nXNYS,US,1\nXPAR,FR,10\n");
  {
    Engine writer;
    writer.query("COPY (SELECT 'XLON' AS venue, 0.5 AS tick UNION ALL SELECT 'XNYS', 0.01) TO " + std::string("'") +
                 dir.path() + "/ticks.parquet'");
  }
  Engine engine;
  engine.configure(parseYaml(R"(
tables:
  - { name: venues, csv: venues.csv }
  - { name: ticks, parquet: ticks.parquet }
  - name: listed
    sql: >
      SELECT v.name, v.lotSize, t.tick FROM venues v JOIN ticks t ON t.venue = v.name
      WHERE v.country <> 'FR' ORDER BY v.name
  - { name: raw, sql: "SELECT * FROM read_csv('venues.csv') ORDER BY name" }
symbols:
  - { type: main, capacity: 8, table: listed }
)",
                             dir.path() + "/engine.yaml"));
  EXPECT_EQ(typesOf(engine.table("ticks")), "venue:string tick:float");
  EXPECT_EQ(typesOf(engine.table("listed")), "name:string lotSize:int tick:float");
  ASSERT_EQ(engine.table("listed").size(), 2u);
  EXPECT_EQ(rowOf(engine.table("listed"), 1), "XNYS|1|0.01");
  EXPECT_EQ(engine.table("raw").size(), 3u) << "read_csv() in the folder of the config";
  EXPECT_EQ(engine.getSymbolTable<MainSymbol>().size(), 2u);

  const std::string error = errorOf([&] {
    Engine other;
    other.configure(parseYaml("tables: [{ name: t, sql: SELEC 1 }]", dir.path() + "/engine.yaml"));
  });
  EXPECT_NE(error.find("table t: Parser Error"), std::string::npos) << error;
}

// duckdb: setup runs its statements in order, before the tables: a sql table reads what they made, the readers of
// files take paths relative to the config file (ATTACH doesn't), and their results are dropped, of any type
TEST(DuckDb, Setup) {
  TempDir dir;
  dir.write("fees.csv", "venue,fee\nXLON,0.75\nXNYS,0.25\n");
  Engine().execute("ATTACH '" + dir.path() + "/static.duckdb' AS s; CREATE TABLE s.venues AS SELECT 'XLON' AS venue");
  Engine engine;
  engine.configure(parseYaml(R"(
duckdb:
  setup:
    - SET threads = 2
    - ATTACH ')" + dir.path() + R"(/static.duckdb' AS static (READ_ONLY)
    - CREATE TABLE fees AS SELECT * FROM read_csv('fees.csv')
    - "SELECT [1, 2] AS list, {'a': 1} AS struct"
    - CREATE MACRO doubled(x) AS x * 2; CREATE VIEW low_fees AS SELECT venue FROM fees WHERE fee < 0.5
tables:
  - { name: priced, sql: "SELECT venue, doubled(fee) AS fee FROM fees ORDER BY venue" }
  - { name: cheap, sql: "SELECT * FROM low_fees" }
  - { name: venues, sql: "SELECT * FROM static.venues" }
)",
                             dir.path() + "/engine.yaml"));
  ASSERT_EQ(engine.table("priced").size(), 2u);
  EXPECT_EQ(rowOf(engine.table("priced"), 0), "XLON|1.5");
  ASSERT_EQ(engine.table("cheap").size(), 1u);
  EXPECT_EQ(rowOf(engine.table("cheap"), 0), "XNYS");
  EXPECT_EQ(engine.table("venues").size(), 1u);
  EXPECT_EQ(rowOf(engine.query("SELECT current_setting('threads')"), 0), "2");
  engine.execute("INSERT INTO fees VALUES ('XPAR', 0.125)");
  EXPECT_EQ(rowOf(engine.query("SELECT count(*) FROM low_fees"), 0), "2");
  EXPECT_NE(errorOf([&] { engine.execute("SELEC 1"); }).find("Parser Error"), std::string::npos);

  const auto error = [](const std::string &yaml) {
    return errorOf([&] {
      Engine other;
      other.configure(parseYaml(yaml, "test.yaml"));
    });
  };
  const std::string parser = error("duckdb: { setup: [SELECT 1, SELEC 2] }");
  EXPECT_TRUE(parser.starts_with("test.yaml:1:29: duckdb: setup: Parser Error")) << parser;
  EXPECT_EQ(error("duckdb: { set: [] }"), "test.yaml:1:16: unknown key set in duckdb: setup");
  EXPECT_EQ(error("duckdb: { setup: SELECT 1 }"), "test.yaml:1:18: setup is a list, found a text");
  EXPECT_EQ(error("duckdb: [SELECT 1]"), "test.yaml:1:9: expected duckdb (a map), found a list");
}

#else

TEST(DuckDb, NotBuilt) {
  Engine engine;
  EXPECT_EQ(errorOf([&] { engine.query("SELECT 1"); }),
            "SQL and Parquet need DuckDB: build nodenative with -DNNATIVE_DUCKDB=ON");
  const std::string error =
      errorOf([&] { engine.configure(parseYaml("tables: [{ name: t, sql: SELECT 1 }]", "test.yaml")); });
  EXPECT_NE(error.find("table t: SQL and Parquet need DuckDB"), std::string::npos) << error;
  EXPECT_EQ(errorOf([&] { Engine().configure(parseYaml("duckdb: { setup: [SELECT 1] }", "test.yaml")); }),
            "test.yaml:1:19: duckdb: setup: SQL and Parquet need DuckDB: build nodenative with -DNNATIVE_DUCKDB=ON");
}

#endif
