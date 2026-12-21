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
  TempDir() {
    std::string pattern = testing::TempDir();
    if (!pattern.ends_with('/')) {
      pattern += '/';
    }
    pattern += "nnduck-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back(0);
    if (::mkdtemp(buffer.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    _path = buffer.data();
  }
  ~TempDir() { std::system(("rm -rf '" + _path + "'").c_str()); }
  const std::string &path() const { return _path; }
  void write(const std::string &name, const std::string &text) const { std::ofstream(_path + "/" + name) << text; }

private:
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
  EXPECT_NE(errorOf([&] { engine.query("SELECT [1, 2] AS l"); }).find("column l has a type that a table doesn't have"),
            std::string::npos);
  EXPECT_NE(errorOf([&] { engine.query("SELECT INTERVAL 1 MONTH AS m"); }).find("an interval of months"),
            std::string::npos);
  EXPECT_EQ(errorOf([&] { engine.query("SELECT 1 AS a, 2 AS a"); }), "two columns a in the result: rename one (AS)");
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

#else

TEST(DuckDb, NotBuilt) {
  Engine engine;
  EXPECT_EQ(errorOf([&] { engine.query("SELECT 1"); }),
            "SQL and Parquet need DuckDB: build nodenative with -DNNATIVE_DUCKDB=ON");
  const std::string error =
      errorOf([&] { engine.configure(parseYaml("tables: [{ name: t, sql: SELECT 1 }]", "test.yaml")); });
  EXPECT_NE(error.find("table t: SQL and Parquet need DuckDB"), std::string::npos) << error;
}

#endif
