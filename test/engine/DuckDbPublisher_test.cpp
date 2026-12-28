// DuckDbPublisher: messages into tables of the engine's database of DuckDB, or of a file

#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>

#if NNATIVE_DUCKDB
#include <native/Loop.hpp>
#include <native/engine/DuckDbNodes.hpp>
#include <native/engine/EngineThread.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <regex>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace ducktest {

struct Inner {
  int32_t x;
  int32_t y;
  NN_FIELDS(Inner, x, y)
};

struct TradeMsg {
  NN_MSG("ducktest.Trade", 1)
  uint64_t id;
  int64_t price;
  double qty;
  bool buy;
  char note[15];
  NanoTimestamp time;
  NanoDuration age;
  Inner inner;
  int32_t levels[2];
  NN_FIELDS(TradeMsg, id, price, qty, buy, note, time, age, inner, levels)
};

/// The parameters of a flow: a field of a symbol that a column names by a path
struct FlowSym {
  NN_SYM("ducktest.Flow", 1)
  MainSymbol h;
  int64_t maxQty;
  NN_FIELDS(FlowSym, h, maxQty)
};

struct Leg {
  int64_t qty;
  NN_FIELDS(Leg, qty)
};

struct BasketMsg {
  NN_VMSG("ducktest.Basket", 1, (Leg, legs))
  uint64_t id;
  FlowSym::Id flow;
  NN_FIELDS(BasketMsg, id, flow)
};

} // namespace ducktest

NN_REGISTER_MSG(ducktest::TradeMsg)
NN_REGISTER_MSG(ducktest::BasketMsg)
NN_REGISTER_SYM(ducktest::FlowSym)

namespace {

using ducktest::BasketMsg;
using ducktest::TradeMsg;

/// Publishes Trades and Positions from the test's thread
class DuckTradeSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _trades = registerMsg<TradeMsg, MainSymbol>("Trades");
    _positions = registerMsg<TradeMsg, MainSymbol>("Positions");
    _baskets = registerMsg<BasketMsg, MainSymbol>("Baskets", std::array<uint32_t, 1>{8});
  }
  SymbolId symbol(const char *name) {
    return name == nullptr ? UndefinedSymbol : engine().getSymbolTable<MainSymbol>().getIndex(MainSymbol::of(name));
  }
  void trade(const char *name, const TradeMsg &msg) {
    EXPECT_EQ(_trades.publish(symbol(name), msg), PublishResult::Ok);
  }
  void position(const char *name, const TradeMsg &msg) {
    EXPECT_EQ(_positions.publish(symbol(name), msg), PublishResult::Ok);
  }
  void basket(const char *name, uint64_t id, ducktest::FlowSym::Id flow, const std::vector<int64_t> &qtys) {
    MsgBuffer<BasketMsg> msg(8);
    msg->id = id;
    msg->flow = flow;
    for (const int64_t qty : qtys) {
      msg->legs().push()->qty = qty;
    }
    EXPECT_EQ(_baskets.publish(symbol(name), *msg), PublishResult::Ok);
  }

private:
  Publisher _trades, _positions, _baskets;
};
NN_REGISTER_NODE(DuckTradeSource)

TradeMsg trade(uint64_t id) {
  TradeMsg msg{};
  msg.id = id;
  msg.price = -int64_t(id) * 100;
  msg.qty = 1.5 * double(id);
  msg.buy = id % 2 == 1;
  std::snprintf(msg.note, sizeof(msg.note), "it's #%llu", static_cast<unsigned long long>(id));
  msg.time = NanoTimestamp(NanoDuration(1'766'224'800'123'456'001 + int64_t(id) * 1'000)); // TIMESTAMP_NS keeps ns
  msg.age = NanoDuration(-1'500'000 * int64_t(id));
  msg.inner = {int32_t(id), -int32_t(id)};
  msg.levels[0] = 7;
  msg.levels[1] = int32_t(id);
  return msg;
}

bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout = 10s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

/// The rows of a result, each "a|b|c", null as "null"
std::vector<std::string> rowsOf(const Table &table) {
  std::vector<std::string> rows;
  for (size_t row = 0; row < table.size(); ++row) {
    std::string text;
    for (size_t column = 0; column < table.columns().size(); ++column) {
      text += (column == 0 ? "" : "|") + (table.null(row, column) ? "null" : table.toText(row, column));
    }
    rows.push_back(std::move(text));
  }
  return rows;
}

/// CREATE TABLE with the columns of Trades, some of other types or without some: {"id", "INTEGER"}, {"qty", ""}
std::string tradesTable(const std::string &table, const std::vector<std::pair<std::string, std::string>> &types = {}) {
  std::vector<std::pair<std::string, std::string>> columns = {
      {"symbol", "VARCHAR"}, {"id", "UBIGINT"},     {"price", "BIGINT"},      {"qty", "DOUBLE"},
      {"buy", "BOOLEAN"},    {"note", "VARCHAR"},   {"time", "TIMESTAMP_NS"}, {"age", "INTERVAL"},
      {"inner.x", "BIGINT"}, {"inner.y", "BIGINT"}, {"levels.0", "BIGINT"},   {"levels.1", "BIGINT"}};
  for (const auto &[name, type] : types) {
    for (auto &column : columns) {
      if (column.first == name) {
        column.second = type;
      }
    }
  }
  std::string sql;
  for (const auto &[name, type] : columns) {
    if (!type.empty()) {
      sql += (sql.empty() ? "" : ", ") + ("\"" + name + "\" ") + type;
    }
  }
  return "CREATE TABLE " + table + " (" + sql + ")";
}

/// An engine with the symbols A, B and C, a source on the test's thread and a publisher on the thread db
struct Fixture {
  explicit Fixture(const std::string &params, bool start = true, const std::string &more = "") {
    engine.configure(parseYaml(R"(
tables:
  - { name: symbols, rows: [{ name: A }, { name: B }, { name: C }] }
symbols:
  - { type: main, capacity: 16, table: symbols }
threads:
  - { name: db }
nodes:
  - { name: source, type: DuckTradeSource }
  - { name: toDuck, type: DuckDbPublisher, thread: db, params: { )" +
                                   params +
                                   R"( } }
)" + more,
                               "test.yaml"));
    if (start) {
      this->start();
    }
  }
  void start() {
    engine.start();
    source = &node<DuckTradeSource>("source");
    publisher = &node<DuckDbPublisherNode>("toDuck");
  }
  ~Fixture() { engine.stop(); }
  template <typename T> T &node(const char *name) { return dynamic_cast<T &>(*engine.findNode(name)); }
  std::vector<std::string> rows(const std::string &sql) { return rowsOf(engine.query(sql)); }
  /// Publishes while the thread of the publisher waits: then it takes them all in one batch
  void batch(const std::function<void()> &publish) {
    auto state = std::make_shared<std::atomic<int>>(0); // the thread may read it after the return
    publisher->engineThread()->loop()->post([state] {
      state->store(1);
      while (state->load() != 2) {
        std::this_thread::sleep_for(100us);
      }
    });
    while (state->load() != 1) {
      std::this_thread::sleep_for(100us);
    }
    publish();
    state->store(2);
  }

  Engine engine;
  DuckTradeSource *source = nullptr;
  DuckDbPublisherNode *publisher = nullptr;
};

} // namespace

// Every message of append, the latest of each symbol of latest, in tables of the types of the fields
TEST(DuckDbPublisher, AppendAndLatest) {
  Fixture f("messages: { Trades: {}, Positions: { table: positions, mode: latest } }");
  f.batch([&] { // in one batch: latest writes the last position of A only
    for (uint64_t id = 1; id <= 3; ++id) {
      f.source->trade(id == 3 ? nullptr : "A", trade(id));
    }
    f.source->position("A", trade(1));
    f.source->position("B", trade(2));
    f.source->position("A", trade(3));
  });
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 5; })) << f.publisher->written();
  EXPECT_EQ(f.rows("SELECT column_name, column_type FROM (DESCRIBE trades)"),
            (std::vector<std::string>{"symbol|VARCHAR", "id|UBIGINT", "price|BIGINT", "qty|DOUBLE", "buy|BOOLEAN",
                                      "note|VARCHAR", "time|TIMESTAMP_NS", "age|INTERVAL", "inner.x|BIGINT",
                                      "inner.y|BIGINT", "levels.0|BIGINT", "levels.1|BIGINT"}));
  EXPECT_EQ(f.rows("SELECT * FROM trades ORDER BY id"),
            (std::vector<std::string>{"A|1|-100|1.5|true|it's #1|2025-12-20T10:00:00.123457001Z|-1.5ms|1|-1|7|1",
                                      "A|2|-200|3|false|it's #2|2025-12-20T10:00:00.123458001Z|-3ms|2|-2|7|2",
                                      "null|3|-300|4.5|true|it's #3|2025-12-20T10:00:00.123459001Z|-4.5ms|3|-3|7|3"}));
  EXPECT_EQ(f.rows("SELECT symbol, id FROM positions ORDER BY symbol"), (std::vector<std::string>{"A|3", "B|2"}));
  f.source->position("B", trade(4));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 6; }));
  EXPECT_EQ(f.rows("SELECT symbol, id, price FROM positions ORDER BY symbol"),
            (std::vector<std::string>{"A|3|-300", "B|4|-400"}));
  EXPECT_EQ(f.publisher->failed(), 0u);
  EXPECT_EQ(f.publisher->describe(),
            "duckdb publisher toDuck: Trades -> trades (append), Positions -> positions (latest); thread db");
}

// latest: a message without a symbol has no row, and is counted
TEST(DuckDbPublisher, LatestWithoutSymbol) {
  Fixture f("messages: { Positions: { mode: latest, symbol: sym } }");
  f.source->position(nullptr, trade(1));
  f.source->position("C", trade(2));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 1; }));
  EXPECT_EQ(f.rows("SELECT sym, id FROM positions"), (std::vector<std::string>{"C|2"}));
  EXPECT_EQ(f.publisher->dropped(), 1u);
}

// A table that exists, with its columns in another order, one more, and other types: DuckDB casts the values
TEST(DuckDbPublisher, ColumnsOfOtherTypes) {
  Fixture f("messages: { Trades: { table: md.cast_trades }, Positions: { table: more } }, create: false", false);
  f.engine.query("CREATE SCHEMA md");
  f.engine.query("CREATE TABLE md.cast_trades (extra VARCHAR DEFAULT 'x', \"levels.1\" VARCHAR, \"levels.0\" "
                 "INTEGER, \"inner.y\" SMALLINT, \"inner.x\" HUGEINT, age INTERVAL, time TIMESTAMP, note VARCHAR, buy "
                 "BOOLEAN, qty DECIMAL(10, 2), price DOUBLE, id UINTEGER, symbol VARCHAR)");
  f.engine.query(tradesTable("more", {{"time", "DATE"}, {"note", "ENUM('x', 'it''s #1')"}, {"price", "FLOAT"}}));
  f.start();
  f.source->trade("A", trade(1));
  f.source->position("B", trade(1));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
  EXPECT_EQ(f.rows("SELECT * FROM md.cast_trades"),
            (std::vector<std::string>{"x|1|7|-1|1|-1.5ms|2025-12-20T10:00:00.123457Z|it's #1|true|1.5|-100|1|A"}));
  EXPECT_EQ(f.rows("SELECT symbol, price, note, time FROM more"),
            (std::vector<std::string>{"B|-100|it's #1|2025-12-20T00:00:00Z"}));
  EXPECT_EQ(f.publisher->failed(), 0u);
}

// A batch that DuckDB refuses fails whole, and is counted; the next one is written
TEST(DuckDbPublisher, FailedBatches) {
  Fixture f("messages: { Trades: {} }, create: false", false);
  f.engine.query(tradesTable("trades", {{"id", "UINTEGER UNIQUE"}, {"symbol", "VARCHAR NOT NULL"}}));
  f.start();
  TradeMsg big = trade(5'000'000'000); // more than a UINTEGER
  f.source->trade("A", big);
  ASSERT_TRUE(waitFor([&] { return f.publisher->failed() == 1; }));
  TradeMsg text = trade(2);
  std::memcpy(text.note, "\xff\xfe", 3); // not UTF-8
  f.source->trade("A", text);
  ASSERT_TRUE(waitFor([&] { return f.publisher->failed() == 2; }));
  f.source->trade(nullptr, trade(3)); // NULL into NOT NULL
  ASSERT_TRUE(waitFor([&] { return f.publisher->failed() == 3; }));
  f.source->trade("B", trade(4));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 1; }));
  f.source->trade("C", trade(4)); // a key that is there
  ASSERT_TRUE(waitFor([&] { return f.publisher->failed() == 4; }));
  f.source->trade("C", trade(5));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
  EXPECT_EQ(f.rows("SELECT symbol, id FROM trades ORDER BY id"), (std::vector<std::string>{"B|4", "C|5"}));
  EXPECT_EQ(f.publisher->failed(), 4u);
}

// A table that can't take the messages fails the start, which says why
TEST(DuckDbPublisher, StartErrors) {
  const auto startError = [](const std::string &params, const std::string &sql = "") {
    return errorOf([&] {
      Fixture f(params, false);
      if (!sql.empty()) {
        f.engine.query(sql);
      }
      f.start();
    });
  };
  const auto has = [](const std::string &error, const std::string &part) {
    return error.find(part) != std::string::npos;
  };
  std::string error = startError("messages: { Trades: { table: missing } }, create: false");
  EXPECT_TRUE(has(error, "table missing (create: false): Catalog Error: Table with name missing does not exist"))
      << error;
  error = startError("messages: { Trades: { table: t } }, create: false",
                     tradesTable("t", {{"qty", ""}, {"inner.x", ""}, {"levels.1", ""}}));
  EXPECT_TRUE(has(error, "table t has no column qty, inner.x, levels.1 for message Trades")) << error;
  error = startError("messages: { Trades: { table: t, symbol: s } }", tradesTable("t")); // create: IF NOT EXISTS
  EXPECT_TRUE(has(error, "table t has no column s for message Trades")) << error;
  error = startError("messages: { Trades: { table: t } }", tradesTable("t", {{"id", "INTEGER"}}));
  EXPECT_TRUE(has(error, "test.yaml:")) << error;
  EXPECT_TRUE(has(error, "table t: the column id (INTEGER) can't take the field id (uint64_t) of message Trades"))
      << error;
  error = startError("messages: { Trades: { table: t, columns: { price: p } } }",
                     tradesTable("t", {{"price", ""}}) + "; ALTER TABLE t ADD COLUMN p BLOB");
  EXPECT_TRUE(has(error, "table t: the column p (BLOB) can't take the field price (int64_t) of message Trades"))
      << error;
  error = startError("messages: { Trades: { table: t } }", tradesTable("t", {{"symbol", "BIGINT"}}));
  EXPECT_TRUE(has(error, "table t: the column symbol (BIGINT) is not a VARCHAR, for the names of the symbols"))
      << error;
  error = startError("messages: { Positions: { table: t, mode: latest } }", tradesTable("t"));
  EXPECT_TRUE(has(error, "table t has no primary key, unique constraint or unique index of the column symbol alone, "
                         "which mode latest needs"))
      << error;
  error =
      startError("messages: { Positions: { table: t, mode: latest } }",
                 tradesTable("t") + "; CREATE UNIQUE INDEX t_two ON t (symbol, id); CREATE INDEX t_s ON t (symbol)");
  EXPECT_TRUE(has(error, "which mode latest needs")) << error; // not of the column alone, or not unique
  EXPECT_EQ(startError("messages: { Positions: { table: t, mode: latest } }",
                       tradesTable("t", {{"symbol", "VARCHAR UNIQUE"}})),
            "no error");
  EXPECT_EQ(startError("messages: { Positions: { table: t, mode: latest, symbol: Sym } }",
                       tradesTable("t", {{"symbol", ""}}) + "; ALTER TABLE t ADD COLUMN \"Sym\" VARCHAR; CREATE UNIQUE "
                                                            "INDEX t_s ON t (\"Sym\")"),
            "no error");
  error = startError("messages: { Trades: { table: a.b.c } }");
  EXPECT_TRUE(has(error, "table: a name, or schema.name: a.b.c")) << error;
  error = startError("messages: { Trades: { tables: t } }");
  EXPECT_TRUE(has(error, "messages: Trades: unknown key tables (table, mode, symbol, columns)")) << error;
  error = startError("messages: { Trades: { mode: last } }");
  EXPECT_TRUE(has(error, "mode: append or latest")) << error;
  error = errorOf([] {
    Engine engine;
    engine.configure(
        parseYaml("nodes: [{ name: d, type: DuckDbPublisher, params: { messages: { Trades: {} } } }]", "test.yaml"));
  });
  EXPECT_TRUE(has(error, "writes from a thread of its own")) << error;
}

// A file: its tables are in the engine's database too, under the name of the file; they last
TEST(DuckDbPublisher, File) {
  nntest::TempDir dir("nnduckpub");
  const std::string file = dir.path() + "/trades.duckdb";
  {
    Fixture f("file: '" + file + "', messages: { Trades: {}, Positions: { mode: latest } }");
    f.source->trade("A", trade(1));
    f.source->position("A", trade(1));
    ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
    EXPECT_EQ(f.rows("SELECT symbol, id FROM trades.trades"), (std::vector<std::string>{"A|1"}));
    EXPECT_EQ(f.publisher->describe(), "duckdb publisher toDuck: Trades -> trades (append), Positions -> positions "
                                       "(latest); file " +
                                           file + "; thread db");
  }
  Fixture f("file: '" + file + "', messages: { Trades: {}, Positions: { mode: latest } }");
  f.source->trade("B", trade(2));
  f.source->position("A", trade(2));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
  EXPECT_EQ(f.rows("SELECT symbol, id FROM trades.trades ORDER BY id"), (std::vector<std::string>{"A|1", "B|2"}));
  EXPECT_EQ(f.rows("SELECT symbol, id FROM trades.positions"), (std::vector<std::string>{"A|2"}));
}

// Paths: a field of the symbol that a field names, the elements of an array of the message
TEST(DuckDbPublisher, Paths) {
  Fixture f("messages: { Baskets: { columns: { flow.maxQty: max_qty, 'legs[].qty': qtys, 'legs[1].qty': second } } }",
            false);
  f.engine.addSymbolTable("ducktest.Flow", 8);
  f.start();
  SymbolTable<ducktest::FlowSym> flows = f.engine.getSymbolTable<ducktest::FlowSym>();
  const ducktest::FlowSym::Id f1(flows.getIndex(ducktest::FlowSym{MainSymbol::of("F1"), 500}));
  f.source->basket("A", 1, f1, {10, 20});
  f.source->basket("B", 2, {}, {});
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
  EXPECT_EQ(f.rows("SELECT column_name, column_type FROM (DESCRIBE baskets)"),
            (std::vector<std::string>{"symbol|VARCHAR", "id|UBIGINT", "flow|VARCHAR", "max_qty|BIGINT", "qtys|VARCHAR",
                                      "second|BIGINT"}));
  EXPECT_EQ(f.rows("SELECT * FROM baskets ORDER BY id"),
            (std::vector<std::string>{"A|1|F1|500|[10,20]|20", "B|2|null|null|[]|null"}));
}

// A batch goes in chunks of 2048 rows, and fails whole: from a text that isn't UTF-8 in its second chunk too
TEST(DuckDbPublisher, ChunksOfABatch) {
  Fixture f("messages: { Trades: {} }");
  f.batch([&] {
    for (uint64_t id = 1; id <= 3000; ++id) {
      TradeMsg msg = trade(id);
      if (id == 2500) {
        std::memcpy(msg.note, "\xff", 2);
      }
      f.source->trade("A", msg);
    }
  });
  ASSERT_TRUE(waitFor([&] { return f.publisher->failed() == 3000; })) << f.publisher->failed();
  f.batch([&] {
    for (uint64_t id = 1; id <= 3000; ++id) {
      f.source->trade(id % 2 == 0 ? "A" : "B", trade(id));
    }
  });
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 3000; })) << f.publisher->written();
  EXPECT_EQ(f.publisher->commits(), 1u);
  EXPECT_EQ(f.rows("SELECT count(*), sum(id), count(DISTINCT note), max(symbol) FROM trades"),
            (std::vector<std::string>{"3000|4501500|3000|B"}));
}

// The stop writes what waits in the ring
TEST(DuckDbPublisher, StopWritesWhatWaits) {
  Fixture f("messages: { Trades: {} }");
  for (uint64_t id = 1; id <= 1000; ++id) {
    f.source->trade("A", trade(id));
  }
  f.engine.stop();
  EXPECT_EQ(f.publisher->written(), 1000u);
  EXPECT_EQ(f.rows("SELECT count(*), sum(id) FROM trades"), (std::vector<std::string>{"1000|500500"}));
}

/// The files under a folder, by their paths from it, sorted
std::vector<std::string> filesIn(const std::string &folder) {
  std::vector<std::string> files;
  for (const auto &entry : std::filesystem::recursive_directory_iterator(folder)) {
    if (entry.is_regular_file()) {
      files.push_back(std::filesystem::relative(entry.path(), folder).generic_string());
    }
  }
  std::ranges::sort(files);
  return files;
}

// Files by rows: a batch rolls whole, the table empties into the file, and the stop writes the last one
TEST(DuckDbPublisher, FilesByRows) {
  nntest::TempDir dir("nnduckfiles");
  {
    Fixture f("messages: { Trades: {} }, files: { path: '" + dir.path() +
              "/{table}/{date}-{time}.parquet', rows: 20 }");
    EXPECT_EQ(f.publisher->describe(), "duckdb publisher toDuck: Trades -> trades (append); files parquet " +
                                           dir.path() + "/{table}/{date}-{time}.parquet rows 20; thread db");
    f.batch([&] {
      for (uint64_t id = 1; id <= 25; ++id) { // more than 12: COPY's count of rows is no text
        f.source->trade("A", trade(id));
      }
    });
    ASSERT_TRUE(waitFor([&] { return f.publisher->files() == 1; }));
    EXPECT_EQ(f.rows("SELECT count(*) FROM trades"), (std::vector<std::string>{"0"}));
    for (uint64_t id = 26; id <= 28; ++id) {
      f.source->trade("B", trade(id));
    }
    ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 28; }));
    EXPECT_EQ(f.publisher->files(), 1u) << "3 rows wait for 20";
    EXPECT_EQ(f.rows("SELECT count(*) FROM trades"), (std::vector<std::string>{"3"}));
    f.engine.stop();
    EXPECT_EQ(f.publisher->files(), 2u);
    EXPECT_EQ(f.publisher->fileErrors(), 0u);
    EXPECT_EQ(f.rows("SELECT count(*) FROM trades"), (std::vector<std::string>{"0"}));
  }
  const std::vector<std::string> files = filesIn(dir.path());
  ASSERT_EQ(files.size(), 2u);
  const std::regex name(R"(trades/\d{4}-\d\d-\d\d-\d{6}(-1)?\.parquet)");
  for (const std::string &file : files) {
    EXPECT_TRUE(std::regex_match(file, name)) << file;
  }
  Fixture reader("messages: { Trades: {} }");
  // A duration as its nanoseconds: Parquet's INTERVAL has milliseconds, none below 0
  EXPECT_EQ(
      reader.rows("SELECT count(*), sum(id), min(time), max(note), min(age), typeof(min(age)) FROM read_parquet('" +
                  dir.path() + "/trades/*.parquet')"),
      (std::vector<std::string>{"28|406|2025-12-20T10:00:00.123457001Z|it's #9|-42000000|BIGINT"}));
}

// Files by time: at the end of each period, append empties its table, latest writes all its rows when some changed;
// a name that is taken gets -1, -2...
TEST(DuckDbPublisher, FilesEveryPeriod) {
  nntest::TempDir dir("nnduckfiles");
  Fixture f("messages: { Trades: {}, Positions: { mode: latest } }, files: { path: '" + dir.path() +
            "/{table}.csv', every: 600ms }");
  f.batch([&] { // written together: in the files of one period
    f.source->trade("A", trade(1));
    f.source->position("A", trade(1));
    f.source->position("B", trade(2));
  });
  ASSERT_TRUE(waitFor([&] { return f.publisher->files() == 2; })) << f.publisher->files();
  f.source->position("A", trade(3)); // at the start of the next period: in a file at its end
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(f.publisher->files(), 2u);
  EXPECT_EQ(f.rows("SELECT count(*) FROM trades"), (std::vector<std::string>{"0"}));
  EXPECT_EQ(f.rows("SELECT count(*) FROM positions"), (std::vector<std::string>{"2"}));
  ASSERT_TRUE(waitFor([&] { return f.publisher->files() == 3; })) << f.publisher->files();
  std::this_thread::sleep_for(1300ms); // two periods without a change: no file
  EXPECT_EQ(f.publisher->files(), 3u);
  EXPECT_EQ(filesIn(dir.path()), (std::vector<std::string>{"positions-1.csv", "positions.csv", "trades.csv"}));
  EXPECT_EQ(f.rows("SELECT symbol, id FROM read_csv('" + dir.path() + "/positions-1.csv') ORDER BY symbol"),
            (std::vector<std::string>{"A|3", "B|2"}));
  EXPECT_EQ(f.rows("SELECT symbol, id FROM read_csv('" + dir.path() + "/positions.csv') ORDER BY symbol"),
            (std::vector<std::string>{"A|1", "B|2"}));
  EXPECT_EQ(f.rows("SELECT symbol, id, \"inner.y\" FROM read_csv('" + dir.path() + "/trades.csv')"),
            (std::vector<std::string>{"A|1|-1"}));
}

// A file of a period waits for its end, and is named by its start, in UTC
TEST(DuckDbPublisher, FilesOfAPeriod) {
  nntest::TempDir dir("nnduckfiles");
  Fixture f("messages: { Trades: {}, Positions: { mode: latest } }, files: { path: '" + dir.path() +
            "/{table}-{date}-{time}.parquet', every: 1d }");
  f.source->trade("A", trade(1));
  f.source->position("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
  std::this_thread::sleep_for(1100ms); // its ticks: a second at most
  EXPECT_EQ(f.publisher->files(), 0u);
  f.engine.stop();
  const std::string today = native::util::formatTimestamp(native::util::nanoNow()).substr(0, 10);
  EXPECT_EQ(filesIn(dir.path()), (std::vector<std::string>{"positions-" + today + "-000000.parquet",
                                                           "trades-" + today + "-000000.parquet"}));
}

// JSON, a row per line; a roll that fails is undone: its rows wait for the next one
TEST(DuckDbPublisher, FilesThatFail) {
  nntest::TempDir dir("nnduckfiles");
  std::filesystem::create_directory(dir.path() + "/trades.jsonl.tmp"); // COPY can't write it
  Fixture f("messages: { Trades: {} }, files: { path: '" + dir.path() + "/{table}.jsonl', rows: 2 }");
  f.source->trade("A", trade(1));
  f.source->trade("A", trade(2));
  ASSERT_TRUE(waitFor([&] { return f.publisher->fileErrors() == 1; }));
  EXPECT_EQ(f.publisher->files(), 0u);
  EXPECT_EQ(f.rows("SELECT count(*) FROM trades"), (std::vector<std::string>{"2"})) << "not deleted";
  std::filesystem::remove(dir.path() + "/trades.jsonl.tmp");
  f.source->trade("B", trade(3));
  ASSERT_TRUE(waitFor([&] { return f.publisher->files() == 1; }));
  EXPECT_EQ(f.publisher->fileErrors(), 1u);
  EXPECT_EQ(f.rows("SELECT count(*) FROM trades"), (std::vector<std::string>{"0"}));
  EXPECT_EQ(filesIn(dir.path()), (std::vector<std::string>{"trades.jsonl"}));
  EXPECT_EQ(f.rows("SELECT symbol, id, note FROM read_json('" + dir.path() + "/trades.jsonl') ORDER BY id"),
            (std::vector<std::string>{"A|1|it's #1", "A|2|it's #2", "B|3|it's #3"}));
}

// In a .duckdb file, the rows that an earlier run couldn't roll go into the next file
TEST(DuckDbPublisher, FilesOfAnEarlierRun) {
  nntest::TempDir dir("nnduckfiles");
  const std::string params = "file: '" + dir.path() + "/store.duckdb', messages: { Trades: {} }, files: { path: '" +
                             dir.path() + "/out/{table}.parquet', format: parquet }";
  std::filesystem::create_directories(dir.path() + "/out/trades.parquet.tmp");
  {
    Fixture f(params);
    f.source->trade("A", trade(1));
    f.source->trade("A", trade(2));
    ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
    f.engine.stop();
    EXPECT_EQ(f.publisher->fileErrors(), 1u);
  }
  std::filesystem::remove(dir.path() + "/out/trades.parquet.tmp");
  {
    Fixture f(params); // nothing new
    f.engine.stop();
    EXPECT_EQ(f.publisher->files(), 1u);
    EXPECT_EQ(f.rows("SELECT count(*), sum(id) FROM read_parquet('" + dir.path() + "/out/trades.parquet')"),
              (std::vector<std::string>{"2|3"}));
  }
}

TEST(DuckDbPublisher, FilesErrors) {
  const auto error = [](const std::string &files, const std::string &messages = "Trades: {}") {
    return errorOf([&] { Fixture f("messages: { " + messages + " }, files: " + files, false); });
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
  };
  std::string e = error("{ every: 1h }");
  EXPECT_TRUE(has(e, "files: {format, path, every, rows}")) << e;
  e = error("{ path: a.csv, size: 1 }");
  EXPECT_TRUE(has(e, "files: unknown key size (format, path, every, rows)")) << e;
  e = error("{ path: '{table}-{hour}.csv' }");
  EXPECT_TRUE(has(e, "files: path: unknown {hour}: {table}, {date} or {time}")) << e;
  e = error("{ path: '{table.csv' }");
  EXPECT_TRUE(has(e, "files: path: a { without }")) << e;
  e = error("{ path: 'all-{date}.csv' }", "Trades: {}, Positions: {}");
  EXPECT_TRUE(has(e, "files: path: {table} in it, for the files of each table")) << e;
  EXPECT_EQ(error("{ path: 'all-{date}.csv' }"), "no error") << "one table";
  e = error("{ path: '{table}.txt' }");
  EXPECT_TRUE(has(e, "files: format: parquet, csv or json, or a path that ends with one")) << e;
  e = error("{ path: '{table}.csv', format: xml }");
  EXPECT_TRUE(has(e, "files: format: parquet, csv or json")) << e;
  e = error("{ path: '{table}.csv', every: 0 }");
  EXPECT_TRUE(has(e, "files: every: a duration, e.g. 1h")) << e;
  e = error("{ path: '{table}.csv', rows: 0 }");
  EXPECT_TRUE(has(e, "files: rows: 1 or more")) << e;
  EXPECT_EQ(error("{ path: '{table}/{date}/{time}.out', format: json, every: 1d, rows: 10 }"), "no error");
}

#endif
