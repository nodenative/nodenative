// PgPublisher and PgSubscriber with a server of their own: initdb and pg_ctl make it in a temporary
// folder, on a free port of 127.0.0.1, with wal_level=logical. Skipped when the build found no initdb.

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/PgNodes.hpp>
#include <native/engine/RecordText.hpp>
#include <native/engine/SymbolNodes.hpp>

#include <libpq-fe.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace pgtest {

struct Inner {
  int32_t x;
  int32_t y;
  NN_FIELDS(Inner, x, y)
};

/// Every type of field: written by the publisher, read back by the subscriber
struct TradeMsg {
  NN_MSG("pgtest.Trade", 1)
  uint64_t id;
  int64_t price;
  double qty;
  float ratio;
  int16_t small;
  bool buy;
  uint8_t _pad0;
  uint64_t big;
  char note[24];
  NanoTimestamp time;
  NanoDuration age;
  Inner inner;
  int32_t levels[2];
  NN_FIELDS(TradeMsg, id, price, qty, ratio, small, buy, big, note, time, age, inner, levels)
};

/// The parameters of orders: a name first, its limits later
struct FlowSym {
  NN_SYM("pgtest.Flow", 1)
  native::engine::MainSymbol h;
  int64_t maxQty;
  char book[16];
  NN_FIELDS(FlowSym, h, maxQty, book)
};

/// An order that names its parameters
struct RequestMsg {
  NN_MSG("pgtest.Request", 1)
  uint64_t id;
  FlowSym::Id flow;
  NN_FIELDS(RequestMsg, id, flow)
};

struct Leg {
  FlowSym::Id flow;
  int64_t qty;
  char tag[8];
  NN_FIELDS(Leg, flow, qty, tag)
};

/// Orders with arrays of variable size
struct BasketMsg {
  NN_VMSG("pgtest.Basket", 1, (Leg, legs))
  uint64_t id;
  FlowSym::Id flow;
  int32_t levels[2];
  NN_FIELDS(BasketMsg, id, flow, levels)
};

/// Fields with defaults: a NULL, or a field without its column, leaves them
struct LotMsg {
  NN_MSG("pgtest.Lot", 1)
  uint64_t id;
  int64_t size = 100; // a column, NULL in some rows
  uint32_t flags = 7; // not a column of the table
  uint32_t _pad0 = 0;
  NN_FIELDS(LotMsg, id, size, flags)
};

} // namespace pgtest

NN_REGISTER_MSG(pgtest::LotMsg)
NN_REGISTER_MSG(pgtest::TradeMsg)
NN_REGISTER_MSG(pgtest::RequestMsg)
NN_REGISTER_MSG(pgtest::BasketMsg)
NN_REGISTER_SYM(pgtest::FlowSym)

namespace {

using pgtest::TradeMsg;

bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout = 10s) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(2ms);
  }
  return true;
}

std::string errorOf(auto &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

uint16_t freePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
  socklen_t size = sizeof(address);
  ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &size);
  ::close(fd);
  return ntohs(address.sin_port);
}

/// A server for the tests of this process, stopped at its end
class Server {
public:
  Server() {
    const std::string bin = NNATIVE_PG_BIN;
    std::string pattern = testing::TempDir();
    if (!pattern.ends_with('/')) {
      pattern += '/';
    }
    pattern += "nnpg-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back(0);
    if (::mkdtemp(buffer.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    _dir = buffer.data();
    // initdb refuses root: in a container the server runs as postgres, the user of Debian's package
    if (::geteuid() == 0) {
      _as = "runuser -u postgres -- ";
      run("chown postgres '" + _dir + "'", false);
    }
    _port = freePort();
    run(_as + "'" + bin + "/initdb' -D '" + _dir + "/data' -U nn -A trust -E UTF8 --no-sync > '" + _dir +
        "/initdb.log' 2>&1");
    run(_as + "'" + bin + "/pg_ctl' -D '" + _dir + "/data' -l '" + _dir + "/server.log' -w -o \"-p " +
        std::to_string(_port) +
        " -k '' -c listen_addresses=127.0.0.1 -c wal_level=logical -c fsync=off -c max_wal_senders=20 "
        "-c max_replication_slots=20\" start > /dev/null");
    _conninfo = "host=127.0.0.1 port=" + std::to_string(_port) + " user=nn dbname=postgres";
    _conn = PQconnectdb(_conninfo.c_str());
    if (PQstatus(_conn) != CONNECTION_OK) {
      throw std::runtime_error(std::string("the test server: ") + PQerrorMessage(_conn));
    }
  }
  ~Server() {
    PQfinish(_conn);
    run(_as + "'" + std::string(NNATIVE_PG_BIN) + "/pg_ctl' -D '" + _dir + "/data' -m immediate -w stop > /dev/null",
        false);
    run("rm -rf '" + _dir + "'", false);
  }

  const std::string &conninfo() const { return _conninfo; }
  uint16_t port() const { return _port; }

  /// Runs SQL: the rows of its last result, each value as text ("" for null)
  std::vector<std::vector<std::string>> sql(const std::string &text) {
    PGresult *result = PQexec(_conn, text.c_str());
    const ExecStatusType status = PQresultStatus(result);
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
      const std::string message = PQresultErrorMessage(result);
      PQclear(result);
      throw std::runtime_error(text + ": " + message);
    }
    std::vector<std::vector<std::string>> rows;
    for (int i = 0; i < PQntuples(result); ++i) {
      rows.emplace_back();
      for (int j = 0; j < PQnfields(result); ++j) {
        rows.back().emplace_back(PQgetvalue(result, i, j));
      }
    }
    PQclear(result);
    return rows;
  }
  std::string value(const std::string &text) {
    const auto rows = sql(text);
    return rows.empty() || rows[0].empty() ? "" : rows[0][0];
  }
  /// Ends the connections of an application (a node: "nodenative toDb")
  void terminate(const std::string &application) {
    sql("SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE application_name = '" + application + "'");
  }

private:
  void run(const std::string &command, bool check = true) {
    if (std::system(command.c_str()) != 0 && check) {
      throw std::runtime_error("failed: " + command);
    }
  }

  std::string _dir, _as, _conninfo;
  uint16_t _port = 0;
  PGconn *_conn = nullptr;
};

/// The server, started by the first test that needs it; nullptr without initdb
Server *server() {
  if (std::string_view(NNATIVE_PG_BIN).empty()) {
    return nullptr;
  }
  static Server instance;
  return &instance;
}

#define NEEDS_SERVER()                                                                                                 \
  Server *db = server();                                                                                               \
  if (db == nullptr) {                                                                                                 \
    GTEST_SKIP() << "no initdb: build found no PostgreSQL server";                                                     \
  }

/// Publishes Trades and Positions (both TradeMsg) on the symbols of the table main
class TradeSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _trades = registerMsg<TradeMsg, MainSymbol>("Trades");
    _positions = registerMsg<TradeMsg, MainSymbol>("Positions");
  }
  SymbolId symbol(const char *name) { return engine().getSymbolTable<MainSymbol>().getIndex(MainSymbol::of(name)); }
  void trade(const char *name, const TradeMsg &msg) {
    EXPECT_EQ(_trades.publish(symbol(name), msg), PublishResult::Ok);
  }
  void position(const char *name, const TradeMsg &msg) {
    EXPECT_EQ(_positions.publish(symbol(name), msg), PublishResult::Ok);
  }

private:
  Publisher _trades, _positions;
};
NN_REGISTER_NODE(TradeSource)

/// Keeps the messages of Copies as "symbol json", on the thread of the subscriber
class TradeCollector : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<TradeMsg, MainSymbol, &TradeCollector::onTrade>(*this, "Copies"); }
  void onTrade(SymbolId symbol, const TradeMsg &msg) {
    const MainSymbol *found = engine().getSymbolTable<MainSymbol>().get(symbol);
    std::lock_guard lock(_mutex);
    _received.push_back((found == nullptr ? std::string("-") : std::string(found->nameView())) + " " +
                        TradeMsg::ToJson(msg));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(_mutex);
    return _received;
  }
  size_t count() {
    std::lock_guard lock(_mutex);
    return _received.size();
  }

private:
  std::mutex _mutex;
  std::vector<std::string> _received;
};
NN_REGISTER_NODE(TradeCollector)

/// Publishes Requests on the symbols of the table main
class RequestSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _requests = registerMsg<pgtest::RequestMsg, MainSymbol>("Requests"); }
  void request(uint64_t id, pgtest::FlowSym::Id flow) {
    const pgtest::RequestMsg msg{id, flow};
    EXPECT_EQ(_requests.publish(engine().getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("A")), msg),
              PublishResult::Ok);
  }

private:
  Publisher _requests;
};
NN_REGISTER_NODE(RequestSource)

/// Publishes Baskets and LatestBaskets on the symbol A of the table main
class BasketSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _baskets = registerMsg<pgtest::BasketMsg, MainSymbol>("Baskets", std::array<uint32_t, 1>{4});
    _latest = registerMsg<pgtest::BasketMsg, MainSymbol>("LatestBaskets", std::array<uint32_t, 1>{4});
  }
  void basket(bool latest, uint64_t id, pgtest::FlowSym::Id flow, const std::vector<pgtest::Leg> &legs) {
    MsgBuffer<pgtest::BasketMsg> msg(4);
    msg->id = id;
    msg->flow = flow;
    msg->levels[0] = int32_t(id);
    msg->levels[1] = int32_t(id) * 10;
    for (const pgtest::Leg &leg : legs) {
      *msg->legs().push() = leg;
    }
    const SymbolId a = engine().getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("A"));
    EXPECT_EQ((latest ? _latest : _baskets).publish(a, *msg), PublishResult::Ok);
  }

private:
  Publisher _baskets, _latest;
};
NN_REGISTER_NODE(BasketSource)

/// Keeps the lots of Lots as "id size flags", on the thread of the subscriber
class LotCollector : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<pgtest::LotMsg, MainSymbol, &LotCollector::onLot>(*this, "Lots"); }
  void onLot(SymbolId, const pgtest::LotMsg &msg) {
    std::lock_guard lock(_mutex);
    _received.push_back(std::to_string(msg.id) + " " + std::to_string(msg.size) + " " + std::to_string(msg.flags));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(_mutex);
    std::vector<std::string> sorted = _received;
    std::ranges::sort(sorted);
    return sorted;
  }

private:
  std::mutex _mutex;
  std::vector<std::string> _received;
};
NN_REGISTER_NODE(LotCollector)

/// Keeps the requests of Requests as "id flow", on the thread of the subscriber
class RequestCollector : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<pgtest::RequestMsg, MainSymbol, &RequestCollector::onRequest>(*this, "Requests");
  }
  void onRequest(SymbolId, const pgtest::RequestMsg &msg) {
    std::lock_guard lock(_mutex);
    _received.push_back(std::to_string(msg.id) + " " +
                        (msg.flow.id != UndefinedSymbol ? std::to_string(msg.flow.id) : "-"));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(_mutex);
    std::vector<std::string> sorted = _received;
    std::ranges::sort(sorted);
    return sorted;
  }

private:
  std::mutex _mutex;
  std::vector<std::string> _received;
};
NN_REGISTER_NODE(RequestCollector)

TradeMsg trade(uint64_t id) {
  TradeMsg msg{};
  msg.id = id;
  msg.price = -int64_t(id) * 100;
  msg.qty = 1.5 * double(id);
  msg.ratio = 0.1f;
  msg.small = -12;
  msg.buy = id % 2 == 1;
  msg.big = UINT64_MAX - id;
  std::snprintf(msg.note, sizeof(msg.note), "it's\t#%llu\\", static_cast<unsigned long long>(id));
  msg.time = NanoTimestamp(NanoDuration(1'766'224'800'123'456'000 + int64_t(id) * 1'000)); // PostgreSQL keeps µs
  msg.age = NanoDuration(-1'500'000 * int64_t(id));
  msg.inner = {int32_t(id), -int32_t(id)};
  msg.levels[0] = 7;
  msg.levels[1] = int32_t(id);
  return msg;
}

/// An engine with the symbols A, B and C, a TradeSource and the nodes of the test
struct Fixture {
  /// symbols: more tables than main, entries of the section symbols
  explicit Fixture(const std::string &nodes, bool start = true, const std::string &symbols = "") {
    std::string threads; // those the nodes name: the engine refuses one without a node
    for (const char *thread : {"db", "in"}) {
      if (nodes.find(std::string("thread: ") + thread) != std::string::npos) {
        threads += std::string("  - { name: ") + thread + " }\n";
      }
    }
    engine.configure(parseYaml(R"(
tables:
  - { name: symbols, rows: [{ name: A }, { name: B }, { name: C }] }
symbols:
  - { type: main, capacity: 16, table: symbols }
)" + symbols + (threads.empty() ? "" : "threads:\n" + threads) +
                                   R"(nodes:
  - { name: source, type: TradeSource }
)" + nodes,
                               "test.yaml"));
    if (start) {
      engine.start();
      source = &dynamic_cast<TradeSource &>(*engine.findNode("source"));
    }
  }
  ~Fixture() { engine.stop(); }
  template <typename T> T &node(const char *name) { return dynamic_cast<T &>(*engine.findNode(name)); }

  Engine engine;
  TradeSource *source = nullptr;
};

std::string publisherNode(const Server &db, const std::string &params) {
  return "  - { name: toDb, type: PgPublisher, thread: db, params: { connection: \"" + db.conninfo() + "\", " + params +
         " } }\n";
}
std::string subscriberNode(const Server &db, const std::string &params) {
  return "  - { name: fromDb, type: PgSubscriber, thread: in, params: { connection: \"" + db.conninfo() + "\", " +
         params + " } }\n  - { name: collector, type: TradeCollector, thread: in }\n";
}

} // namespace

TEST(PgPublisher, AppendAndLatest) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS trades, positions");
  Fixture f(
      publisherNode(*db, "messages: { Trades: { mode: append }, Positions: { table: positions, mode: latest } }"));
  auto &publisher = f.node<PgPublisherNode>("toDb");
  for (uint64_t id = 1; id <= 100; ++id) {
    f.source->trade(id % 2 == 0 ? "A" : "B", trade(id));
    f.source->position(id % 3 == 0 ? "A" : "C", trade(id));
  }
  // How many rows of latest depends on the batches: at least one per symbol
  ASSERT_TRUE(waitFor([&] {
    return db->value("SELECT count(*) FROM trades") == "100" && db->value("SELECT id FROM positions WHERE symbol = "
                                                                          "'C'") == "100";
  })) << publisher.written();
  EXPECT_GE(publisher.written(), 102u);
  // Every trade, and the latest position of A and of C
  EXPECT_EQ(db->value("SELECT count(*) FROM trades"), "100");
  EXPECT_EQ(db->value("SELECT count(DISTINCT id) FROM trades"), "100");
  EXPECT_EQ(db->sql("SELECT symbol, id FROM positions ORDER BY symbol"),
            (std::vector<std::vector<std::string>>{{"A", "99"}, {"C", "100"}}));
  EXPECT_EQ(publisher.dropped(), 0u);
  EXPECT_EQ(publisher.failed(), 0u);
  EXPECT_GE(publisher.transactions(), 1u);

  // The types of the columns and the values of each field
  EXPECT_EQ(db->sql("SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 'trades' "
                    "ORDER BY ordinal_position"),
            (std::vector<std::vector<std::string>>{{"symbol", "text"},
                                                   {"id", "numeric"},
                                                   {"price", "bigint"},
                                                   {"qty", "double precision"},
                                                   {"ratio", "real"},
                                                   {"small", "smallint"},
                                                   {"buy", "boolean"},
                                                   {"big", "numeric"},
                                                   {"note", "text"},
                                                   {"time", "timestamp with time zone"},
                                                   {"age", "interval"},
                                                   {"inner.x", "integer"},
                                                   {"inner.y", "integer"},
                                                   {"levels.0", "integer"},
                                                   {"levels.1", "integer"}}));
  db->sql("SET TimeZone = 'UTC'");
  EXPECT_EQ(db->sql("SELECT symbol, id, price, qty, ratio, small, buy, big, note, time, age, \"inner.x\", \"inner.y\", "
                    "\"levels.0\", \"levels.1\" FROM trades WHERE id = 7"),
            (std::vector<std::vector<std::string>>{{"B", "7", "-700", "10.5", "0.1", "-12", "t", "18446744073709551608",
                                                    "it's\t#7\\", "2025-12-20 10:00:00.123463+00", "-00:00:00.0105",
                                                    "7", "-7", "7", "7"}}));
}

// Tables named by someone else: the column of the symbol's name and of some fields named in the config
TEST(PgPublisher, ColumnsOfTheConfig) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS fills, books");
  Fixture f(publisherNode(*db,
                          "messages: { Trades: { table: fills, symbol: ticker, columns: { price: px, inner.x: ix } "
                          "}, Positions: { table: books, mode: latest, symbol: ticker, columns: { qty: quantity } "
                          "} }"));
  auto &publisher = f.node<PgPublisherNode>("toDb");
  for (uint64_t id = 1; id <= 10; ++id) {
    f.source->trade(id % 2 == 0 ? "A" : "B", trade(id));
    f.source->position(id % 2 == 0 ? "A" : "C", trade(id));
  }
  ASSERT_TRUE(waitFor([&] {
    return db->value("SELECT count(*) FROM fills") == "10" &&
           db->value("SELECT id FROM books WHERE ticker = 'A'") == "10" &&
           db->value("SELECT id FROM books WHERE ticker = 'C'") == "9";
  })) << publisher.written();
  EXPECT_EQ(db->sql("SELECT column_name FROM information_schema.columns WHERE table_name = 'fills' ORDER BY "
                    "ordinal_position"),
            (std::vector<std::vector<std::string>>{{"ticker"},
                                                   {"id"},
                                                   {"px"},
                                                   {"qty"},
                                                   {"ratio"},
                                                   {"small"},
                                                   {"buy"},
                                                   {"big"},
                                                   {"note"},
                                                   {"time"},
                                                   {"age"},
                                                   {"ix"},
                                                   {"inner.y"},
                                                   {"levels.0"},
                                                   {"levels.1"}}));
  EXPECT_EQ(db->sql("SELECT ticker, px, ix FROM fills WHERE id = 7"),
            (std::vector<std::vector<std::string>>{{"B", "-700", "7"}}));
  // latest: the upsert by the column of the symbol's name, which the node made the primary key
  EXPECT_EQ(db->sql("SELECT ticker, id, quantity FROM books ORDER BY ticker"),
            (std::vector<std::vector<std::string>>{{"A", "10", "15"}, {"C", "9", "13.5"}}));
  EXPECT_EQ(publisher.failed(), 0u);
}

// A SymbolIdOf: the name of its symbol, and the fields of it that the config names, read when the row is written:
// NULL while their level isn't filled
TEST(PgPublisher, SymbolIdColumns) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS requests");
  const std::string nodes =
      publisherNode(*db, "messages: { Requests: { columns: { flow.maxQty: max_qty, flow.book: book, flow.name: "
                         "flow_name } } }") +
      "  - { name: requests, type: RequestSource }\n";
  Fixture f(nodes, false);
  f.engine.addSymbolTable("pgtest.Flow", 8);
  f.engine.start();
  auto &publisher = f.node<PgPublisherNode>("toDb");
  auto &source = f.node<RequestSource>("requests");
  SymbolTable<pgtest::FlowSym> flows = f.engine.getSymbolTable<pgtest::FlowSym>();
  const SymbolId flow = SymbolTable<MainSymbol>(flows.store()).getIndex(MainSymbol::of("F1")); // its name only
  source.request(1, pgtest::FlowSym::Id(flow));
  source.request(2, pgtest::FlowSym::Id());
  ASSERT_TRUE(waitFor([&] { return db->value("SELECT count(*) FROM requests") == "2"; })) << publisher.written();
  pgtest::FlowSym limits{};
  limits.h = MainSymbol::of("F1");
  limits.maxQty = 500;
  std::memcpy(limits.book, "EQ1", 3);
  EXPECT_EQ(flows.getIndex(limits), flow) << "fills its limits";
  source.request(3, pgtest::FlowSym::Id(flow));
  ASSERT_TRUE(waitFor([&] { return db->value("SELECT count(*) FROM requests") == "3"; })) << publisher.written();

  EXPECT_EQ(db->sql("SELECT column_name, data_type FROM information_schema.columns WHERE table_name = 'requests' "
                    "ORDER BY ordinal_position"),
            (std::vector<std::vector<std::string>>{{"symbol", "text"},
                                                   {"id", "numeric"},
                                                   {"flow", "text"},
                                                   {"max_qty", "bigint"},
                                                   {"book", "text"},
                                                   {"flow_name", "text"}}));
  EXPECT_EQ(db->sql("SELECT id, coalesce(flow, '-'), coalesce(max_qty::text, '-'), coalesce(book, '-'), "
                    "coalesce(flow_name, '-') FROM requests ORDER BY id"),
            (std::vector<std::vector<std::string>>{
                {"1", "F1", "-", "-", "F1"}, {"2", "-", "-", "-", "-"}, {"3", "F1", "500", "EQ1", "F1"}}));
  EXPECT_EQ(publisher.failed(), 0u);
}

// Paths: fields of the symbols that symbol ID fields name, through the elements of the arrays of a vector message,
// and all the elements in an array of PostgreSQL, a column of its own type; in append and latest mode
TEST(PgPublisher, PathColumns) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS baskets, latest_baskets");
  const std::string nodes =
      publisherNode(*db, "messages: { Baskets: { columns: { flow.maxQty: max_qty, 'levels[]': levels, 'legs[].qty': "
                         "qtys, 'legs[].flow': flows, 'legs[].tag': tags, 'legs[1].flow.book': book1, 'legs[5].qty': "
                         "qty5 } }, LatestBaskets: { table: latest_baskets, mode: latest, columns: { 'legs[].qty': "
                         "qtys, 'legs[].flow.maxQty': max_qtys } } }") +
      "  - { name: baskets, type: BasketSource }\n";
  Fixture f(nodes, false);
  f.engine.addSymbolTable("pgtest.Flow", 8);
  f.engine.start();
  auto &publisher = f.node<PgPublisherNode>("toDb");
  auto &source = f.node<BasketSource>("baskets");
  SymbolTable<pgtest::FlowSym> flows = f.engine.getSymbolTable<pgtest::FlowSym>();
  pgtest::FlowSym limits{};
  limits.h = MainSymbol::of("F1");
  limits.maxQty = 500;
  std::memcpy(limits.book, "EQ\"1", 4);
  const pgtest::FlowSym::Id f1(flows.getIndex(limits));
  const pgtest::FlowSym::Id f2(SymbolTable<MainSymbol>(flows.store()).getIndex(MainSymbol::of("F2"))); // a name
  source.basket(false, 1, f1, {{f1, 10, "a b"}, {f2, 20, "c\\d"}, {{}, 30, "e"}});
  source.basket(false, 2, f2, {{{}, 40, "f"}, {f1, 50, ""}});
  source.basket(false, 3, {}, {});
  source.basket(true, 4, f1, {{f1, 60, "g"}});
  source.basket(true, 5, f1, {{f2, 70, "h"}, {f1, 80, "i"}});
  ASSERT_TRUE(waitFor([&] {
    return db->value("SELECT count(*) FROM baskets") == "3" && db->value("SELECT max(id) FROM latest_baskets") == "5";
  })) << publisher.written();

  EXPECT_EQ(db->sql("SELECT column_name, udt_name FROM information_schema.columns WHERE table_name = 'baskets' "
                    "ORDER BY ordinal_position"),
            (std::vector<std::vector<std::string>>{{"symbol", "text"},
                                                   {"id", "numeric"},
                                                   {"flow", "text"},
                                                   {"levels.0", "int4"},
                                                   {"levels.1", "int4"},
                                                   {"max_qty", "int8"},
                                                   {"levels", "_int4"},
                                                   {"qtys", "_int8"},
                                                   {"flows", "_text"},
                                                   {"tags", "_text"},
                                                   {"book1", "text"},
                                                   {"qty5", "int8"}}));
  EXPECT_EQ(db->sql("SELECT id, coalesce(flow, '-'), coalesce(max_qty::text, '-'), levels::text, "
                    "coalesce(qtys::text, '-'), coalesce(flows::text, '-'), coalesce(tags::text, '-'), "
                    "coalesce(book1, '-'), coalesce(qty5::text, '-') FROM baskets ORDER BY id"),
            (std::vector<std::vector<std::string>>{
                {"1", "F1", "500", "{1,10}", "{10,20,30}", "{F1,F2,NULL}", R"({"a b","c\\d",e})", "-", "-"},
                {"2", "F2", "-", "{2,20}", "{40,50}", "{NULL,F1}", R"({f,""})", R"(EQ"1)", "-"},
                {"3", "-", "-", "{3,30}", "{}", "{}", "{}", "-", "-"}}));
  EXPECT_EQ(db->sql("SELECT symbol, id, qtys::text, max_qtys::text FROM latest_baskets"),
            (std::vector<std::vector<std::string>>{{"A", "5", "{70,80}", "{NULL,500}"}}));
  EXPECT_EQ(db->value("SELECT tags[2] FROM baskets WHERE id = 1"), R"(c\d)");
  EXPECT_EQ(publisher.failed(), 0u);
}

// Columns of other types than those of the fields: the publisher writes the form each takes, the subscriber reads it
// back, and the records are those sent. A time and a duration in nanoseconds keep them all.
TEST(PgPublisher, ColumnsOfOtherTypes) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS cast_trades; DROP DOMAIN IF EXISTS nanos");
  db->sql("CREATE DOMAIN nanos AS bigint CHECK (VALUE > 0)"); // read as its type
  db->sql("CREATE TABLE cast_trades (symbol text, id bigint, price numeric, qty text, ratio double precision, small "
          "integer, buy smallint, big numeric, note varchar(24), time nanos, age numeric, \"inner.x\" jsonb, "
          "\"inner.y\" bigint, \"levels.0\" integer, \"levels.1\" text, other text)");
  Fixture f(publisherNode(*db, "messages: { Trades: { table: cast_trades } }") +
            subscriberNode(*db, "tables: { cast_trades: { message: Copies, type: pgtest.Trade } }"));
  auto &publisher = f.node<PgPublisherNode>("toDb");
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<TradeCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming(); }));
  std::vector<std::string> sent;
  for (uint64_t id = 1; id <= 4; ++id) {
    TradeMsg msg = trade(id);
    msg.time += NanoDuration(1); // nanoseconds: more than a timestamptz keeps
    f.source->trade("A", msg);
    sent.push_back("A " + TradeMsg::ToJson(msg));
  }
  // Where the rows stopped, if they did: written by the publisher, in the table, read by the subscriber
  ASSERT_TRUE(waitFor([&] { return collector.count() == 4; }))
      << "collected " << collector.count() << "; publisher: " << publisher.written() << " written in "
      << publisher.transactions() << " transactions, " << publisher.failed() << " failed, " << publisher.dropped()
      << " dropped, " << publisher.disconnections()
      << " disconnections; table: " << db->value("SELECT count(*) FROM cast_trades")
      << " rows; subscriber: " << subscriber.received() << " received, " << subscriber.dropped() << " dropped, "
      << subscriber.disconnections() << " disconnections";
  EXPECT_EQ(collector.received(), sent);
  EXPECT_EQ(db->sql("SELECT buy, time, age, \"inner.x\"::text, \"levels.1\", qty FROM cast_trades WHERE id = 1"),
            (std::vector<std::vector<std::string>>{{"1", "1766224800123457001", "-1500000", "1", "1", "1.5"}}));
  EXPECT_EQ(publisher.failed(), 0u);
  EXPECT_EQ(subscriber.dropped(), 0u);
}

// The casts of paths: IDs, JSON arrays, the text of an array
TEST(PgPublisher, PathsIntoOtherTypes) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS cast_baskets");
  db->sql("CREATE TABLE cast_baskets (symbol text, id bigint, flow bigint, \"levels.0\" integer, \"levels.1\" "
          "integer, qtys jsonb, flows bigint[], names jsonb, lv text, max_qty jsonb)");
  Fixture f(publisherNode(*db, "messages: { Baskets: { table: cast_baskets, columns: { 'legs[].qty': qtys, "
                               "'legs[].flow': flows, 'legs[].flow.name': names, 'levels[]': lv, flow.maxQty: max_qty "
                               "} } }, create: false") +
                "  - { name: baskets, type: BasketSource }\n",
            false);
  f.engine.addSymbolTable("pgtest.Flow", 8);
  f.engine.start();
  auto &publisher = f.node<PgPublisherNode>("toDb");
  auto &source = f.node<BasketSource>("baskets");
  SymbolTable<pgtest::FlowSym> flows = f.engine.getSymbolTable<pgtest::FlowSym>();
  pgtest::FlowSym limits{};
  limits.h = MainSymbol::of("F1");
  limits.maxQty = 500;
  const pgtest::FlowSym::Id f1(flows.getIndex(limits));
  const pgtest::FlowSym::Id f2(SymbolTable<MainSymbol>(flows.store()).getIndex(MainSymbol::of("F2")));
  source.basket(false, 1, f1, {{f1, 10, "a"}, {f2, 20, "b"}, {{}, 30, "c"}});
  source.basket(false, 2, f2, {{{}, 40, "d"}, {f1, 50, "e"}});
  source.basket(false, 3, {}, {});
  ASSERT_TRUE(waitFor([&] { return db->value("SELECT count(*) FROM cast_baskets") == "3"; })) << publisher.written();
  EXPECT_EQ(db->sql("SELECT id, coalesce(flow::text, '-'), qtys::text, flows::text, names::text, lv, "
                    "coalesce(max_qty::text, '-') FROM cast_baskets ORDER BY id"),
            (std::vector<std::vector<std::string>>{
                {"1", "0", "[10, 20, 30]", "{0,1,NULL}", R"(["F1", "F2", null])", "{1,10}", "500"},
                {"2", "1", "[40, 50]", "{NULL,0}", R"([null, "F1"])", "{2,20}", "-"},
                {"3", "-", "[]", "{}", "[]", "{3,30}", "-"}}));
  EXPECT_EQ(publisher.failed(), 0u);
}

// A column that can't take its value fails the start: its name, its type, and the value's
TEST(PgPublisher, ColumnTypeErrors) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS bad_trades, bad_baskets");
  db->sql("CREATE TABLE bad_trades (symbol text, id bigint, price boolean, qty double precision, ratio real, small "
          "smallint, buy boolean, big numeric, note text, time timestamptz, age interval, \"inner.x\" integer, "
          "\"inner.y\" integer, \"levels.0\" integer, \"levels.1\" integer)");
  db->sql("CREATE TABLE bad_baskets (symbol text, id bigint, flow text, \"levels.0\" integer, \"levels.1\" integer, "
          "q bigint, m timestamptz, t text[], j jsonb[])");
  const auto startError = [&](const std::string &messages) {
    return errorOf([&] {
      Fixture f(publisherNode(*db, "messages: " + messages + ", create: false") +
                    "  - { name: baskets, type: BasketSource }\n",
                false);
      f.engine.addSymbolTable("pgtest.Flow", 8);
      f.engine.start();
    });
  };
  std::string error = startError("{ Trades: { table: bad_trades } }");
  EXPECT_NE(error.find("table bad_trades: the column price (boolean) can't take the field price (int64_t) of message "
                       "Trades"),
            std::string::npos)
      << error;
  error = startError("{ Baskets: { table: bad_baskets, columns: { 'legs[].qty': q } } }");
  EXPECT_NE(error.find("table bad_baskets: the column q (bigint) can't take legs[].qty (int64_t[]) of message Baskets"),
            std::string::npos)
      << error;
  error = startError("{ Baskets: { table: bad_baskets, columns: { flow.maxQty: m } } }");
  EXPECT_NE(error.find("the column m (timestamp with time zone) can't take flow.maxQty (int64_t)"), std::string::npos)
      << error;
  error = startError("{ Baskets: { table: bad_baskets, columns: { 'legs[].qty': j } } }");
  EXPECT_NE(error.find("the column j (jsonb[]) can't take legs[].qty (int64_t[])"), std::string::npos) << error;
  EXPECT_EQ(startError("{ Baskets: { table: bad_baskets, columns: { 'legs[].qty': t, levels.1: q } } }"), "no error")
      << "an array's text, an int32_t into a bigint";
}

// A SymbolPublisher and latest: a table of the database with a row for each symbol, updated when a level is filled
TEST(PgPublisher, TableOfSymbols) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS flows");
  Fixture f(publisherNode(*db, "symbols: pgtest.Flow, messages: { Flows: { mode: latest, columns: { maxQty: max_qty } "
                               "} }") +
                "  - { name: flowChanges, type: SymbolPublisher, thread: symbols, params: { symbols: pgtest.Flow, "
                "message: Flows } }\n",
            false, "  - { type: pgtest.Flow, capacity: 8 }\n");
  SymbolTable<pgtest::FlowSym> flows = f.engine.getSymbolTable<pgtest::FlowSym>();
  pgtest::FlowSym limits{};
  limits.h = MainSymbol::of("F1");
  limits.maxQty = 500;
  std::memcpy(limits.book, "EQ1", 3);
  flows.getIndex(limits); // there at the start
  f.engine.start();
  auto &publisher = f.node<PgPublisherNode>("toDb");
  SymbolTable<MainSymbol>(flows.store()).getIndex(MainSymbol::of("F2")); // its name only
  const auto rows = [&] { return db->sql("SELECT symbol, max_qty, book FROM flows ORDER BY symbol"); };
  ASSERT_TRUE(waitFor([&] { return db->value("SELECT count(*) FROM flows") == "2"; })) << publisher.written();
  EXPECT_EQ(rows(), (std::vector<std::vector<std::string>>{{"F1", "500", "EQ1"}, {"F2", "0", ""}}));
  limits.h = MainSymbol::of("F2");
  limits.maxQty = 300;
  flows.getIndex(limits);
  ASSERT_TRUE(waitFor([&] { return db->value("SELECT max_qty FROM flows WHERE symbol = 'F2'") == "300"; }))
      << publisher.written();
  EXPECT_EQ(rows(), (std::vector<std::vector<std::string>>{{"F1", "500", "EQ1"}, {"F2", "300", "EQ1"}}));
  EXPECT_EQ(publisher.failed(), 0u);
}

TEST(PgPublisher, SymbolIdErrors) {
  NEEDS_SERVER();
  const auto startError = [&](const std::string &columns, bool flows) {
    return errorOf([&] {
      Fixture f(publisherNode(*db, "messages: { Requests: { columns: " + columns + " } }") +
                    "  - { name: requests, type: RequestSource }\n",
                false);
      if (flows) {
        f.engine.addSymbolTable("pgtest.Flow", 8);
      }
      f.engine.start();
    });
  };
  std::string error = startError("{ flow.nope: x }", true);
  EXPECT_NE(error.find("columns: message Requests: flow has no field nope"), std::string::npos) << error;
  error = startError("{ flow.maxQty: \"\" }", true);
  EXPECT_NE(error.find("columns: flow.maxQty: an empty column"), std::string::npos) << error;
  error = startError("{ id.maxQty: x }", true);
  EXPECT_NE(error.find("columns: message Requests: id is a value: it has no field maxQty"), std::string::npos) << error;
  error = startError("{}", false);
  EXPECT_NE(error.find("message Requests: the column flow names symbols of pgtest.Flow, which have no table here"),
            std::string::npos)
      << error;
  error = startError("{ flow.maxQty: q }", false);
  EXPECT_NE(error.find("columns: message Requests: flow names symbols of pgtest.Flow, which have no table here"),
            std::string::npos)
      << error;
  error = startError("{ 'id[]': x }", true);
  EXPECT_NE(error.find("columns: message Requests: id is not an array"), std::string::npos) << error;
}

TEST(PgPublisher, FailedTransactionThenGoesOn) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS trades");
  Fixture f(publisherNode(*db, "messages: { Trades: {} }"));
  auto &publisher = f.node<PgPublisherNode>("toDb");
  db->sql("ALTER TABLE trades ADD CHECK (small > 0)");
  f.source->trade("A", trade(1)); // small is -12
  ASSERT_TRUE(waitFor([&] { return publisher.failed() == 1; })) << publisher.failed();
  TradeMsg good = trade(2);
  good.small = 5;
  f.source->trade("A", good);
  ASSERT_TRUE(waitFor([&] { return publisher.written() == 1; })) << publisher.written();
  EXPECT_EQ(db->value("SELECT id FROM trades"), "2");
  EXPECT_EQ(publisher.disconnections(), 0u);
}

TEST(PgPublisher, Reconnects) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS trades");
  Fixture f(publisherNode(*db, "messages: { Trades: {} }, reconnect: 50ms"));
  auto &publisher = f.node<PgPublisherNode>("toDb");
  f.source->trade("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return publisher.written() == 1; }));
  db->terminate("nodenative toDb");
  for (uint64_t id = 2; id <= 50; ++id) {
    f.source->trade("A", trade(id));
  }
  ASSERT_TRUE(waitFor([&] { return db->value("SELECT count(DISTINCT id) FROM trades") == "50"; }))
      << db->value("SELECT count(*) FROM trades");
  EXPECT_GE(publisher.disconnections(), 1u);
  EXPECT_EQ(publisher.dropped(), 0u);
}

// The first host refuses: libpq closes its socket and connects to the next one with another, often of the same number
TEST(PgPublisher, ReconnectsToTheNextHost) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS trades");
  const std::string connection = "host=127.0.0.1,127.0.0.1 port=" + std::to_string(freePort()) + "," +
                                 std::to_string(db->port()) + " user=nn dbname=postgres";
  Fixture f("  - { name: toDb, type: PgPublisher, thread: db, params: { connection: \"" + connection +
            "\", messages: { Trades: {} }, reconnect: 50ms } }\n");
  auto &publisher = f.node<PgPublisherNode>("toDb");
  for (uint64_t round = 1; round <= 5; ++round) {
    f.source->trade("A", trade(round));
    ASSERT_TRUE(waitFor([&] { return publisher.written() == round; })) << round;
    db->terminate("nodenative toDb");
  }
  EXPECT_GE(publisher.disconnections(), 1u);
}

TEST(PgPublisher, DropsBeyondMaxPending) {
  NEEDS_SERVER();
  db->sql("DROP TABLE IF EXISTS trades");
  Fixture f(publisherNode(*db, "messages: { Trades: {} }, maxPending: 10, reconnect: 1h"));
  auto &publisher = f.node<PgPublisherNode>("toDb");
  db->terminate("nodenative toDb"); // gone for an hour: the rows wait, up to 10
  ASSERT_TRUE(waitFor([&] {
    f.source->trade("A", trade(1));
    return publisher.disconnections() == 1;
  }));
  for (uint64_t id = 0; id < 30; ++id) {
    f.source->trade("A", trade(id));
  }
  ASSERT_TRUE(waitFor([&] { return publisher.dropped() >= 20; })) << publisher.dropped();
}

TEST(PgPublisher, Errors) {
  NEEDS_SERVER();
  const auto startError = [&](const std::string &nodes) { return errorOf([&] { Fixture f(nodes); }); };
  db->sql("DROP TABLE IF EXISTS trades, positions");
  EXPECT_NE(
      startError(publisherNode(*db, "messages: { Trades: {} }, create: false")).find("table trades doesn't exist"),
      std::string::npos);
  db->sql("CREATE TABLE trades (symbol text, id numeric)");
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: {} }, create: false"))
                .find("table trades has no column price, qty, ratio, small, buy, big, note, time, age, inner.x, "
                      "inner.y, levels.0, levels.1 for message Trades"),
            std::string::npos);
  db->sql("DROP TABLE trades");
  {
    Fixture created(publisherNode(*db, "messages: { Trades: {} }"));
  }
  // The columns of the config must be the table's
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: { columns: { price: px } } }, create: false"))
                .find("table trades has no column px for message Trades"),
            std::string::npos);
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: { symbol: ticker } }, create: false"))
                .find("table trades has no column ticker for message Trades"),
            std::string::npos);
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: { columns: { prize: px } } }"))
                .find("columns: message Trades: no field prize"),
            std::string::npos);
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: { columns: { price: symbol } } }"))
                .find("message Trades: the column symbol is the symbol's name"),
            std::string::npos);
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: { symbol: price } }"))
                .find("message Trades: the column price is the symbol's name"),
            std::string::npos);
  db->sql("CREATE TABLE positions (LIKE trades)"); // no primary key
  EXPECT_NE(startError(publisherNode(*db, "messages: { Trades: { table: positions, mode: latest } }"))
                .find("table positions has no unique index of the column symbol alone"),
            std::string::npos);
  const std::string unreachable = "  - { name: toDb, type: PgPublisher, thread: db, params: { connection: "
                                  "\"host=127.0.0.1 port=" +
                                  std::to_string(freePort()) +
                                  " user=nn connect_timeout=2\", messages: { Trades: {} } } }\n";
  EXPECT_NE(startError(unreachable).find("postgresql: "), std::string::npos) << startError(unreachable);

  const auto configError = [&](const std::string &nodes) { return errorOf([&] { Fixture f(nodes, false); }); };
  EXPECT_NE(configError("  - { name: toDb, type: PgPublisher, params: { connection: x, messages: { Trades: {} "
                        "} } }\n")
                .find("give the node a thread"),
            std::string::npos);
  EXPECT_NE(configError(publisherNode(*db, "messages: { Trades: { mode: some } }")).find("mode: append or latest"),
            std::string::npos);
  EXPECT_NE(configError(publisherNode(*db, "messages: { Trades: { tabel: x } }")).find("unknown key tabel"),
            std::string::npos);
  EXPECT_NE(configError(publisherNode(*db, "messages: [Trades]")).find("messages: a map of message names"),
            std::string::npos);
  EXPECT_NE(configError(publisherNode(*db, "messages: { Trades: {} }, symbols: nope")).find("unknown symbol type nope"),
            std::string::npos);
}

TEST(PgSubscriber, SnapshotThenChanges) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS quotes");
  db->sql("CREATE TABLE quotes (name text PRIMARY KEY, id bigint, price bigint, extra text)");
  db->sql("INSERT INTO quotes VALUES ('A', 1, 10, 'x'), ('B', 2, 20, 'y')");
  Fixture f(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, symbol: name } }"));
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<TradeCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming(); }));
  EXPECT_EQ(subscriber.snapshots(), 1u);
  ASSERT_TRUE(waitFor([&] { return collector.count() == 2; }));

  db->sql("INSERT INTO quotes VALUES ('D', 3, 30, 'z')"); // a new symbol: added to the table main
  db->sql("UPDATE quotes SET price = 11 WHERE name = 'A'");
  db->sql("DELETE FROM quotes WHERE name = 'B'");
  db->sql("BEGIN; UPDATE quotes SET price = 12 WHERE name = 'A'; UPDATE quotes SET price = 31 WHERE name = 'D'; "
          "COMMIT");
  ASSERT_TRUE(waitFor([&] { return collector.count() == 6; })) << collector.count();
  ASSERT_TRUE(waitFor([&] { return subscriber.deleted() == 1; }));
  std::vector<std::string> prices;
  for (const std::string &received : collector.received()) {
    const size_t at = received.find("\"price\":");
    prices.push_back(received.substr(0, 1) + received.substr(at + 8, received.find(',', at) - at - 8));
  }
  EXPECT_EQ(prices, (std::vector<std::string>{"A10", "B20", "D30", "A11", "A12", "D31"}));
  EXPECT_EQ(subscriber.received(), 6u);
  EXPECT_EQ(subscriber.dropped(), 0u);
  EXPECT_EQ(db->value("SELECT count(*) FROM pg_publication_tables WHERE pubname = 'nn_fromdb'"), "1");
}

TEST(PgSubscriber, RoundTripOfEveryType) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS trades");
  Fixture f(publisherNode(*db, "messages: { Trades: {} }") +
            subscriberNode(*db, "tables: { trades: { message: Copies, type: pgtest.Trade } }"));
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<TradeCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming(); }));
  std::vector<std::string> sent;
  for (uint64_t id = 1; id <= 20; ++id) {
    const TradeMsg msg = trade(id);
    f.source->trade(id % 2 == 0 ? "A" : "B", msg);
    sent.push_back(std::string(id % 2 == 0 ? "A" : "B") + " " + TradeMsg::ToJson(msg));
  }
  ASSERT_TRUE(waitFor([&] { return collector.count() == 20; })) << collector.count();
  EXPECT_EQ(collector.received(), sent);

  // A row whose note doesn't fit in 24 bytes: dropped, the next one published
  db->sql("INSERT INTO trades (symbol, id, note) VALUES ('C', 99, repeat('x', 30)), ('C', 100, 'fits')");
  ASSERT_TRUE(waitFor([&] { return collector.count() == 21; }));
  EXPECT_EQ(subscriber.dropped(), 1u);
  EXPECT_NE(collector.received().back().find("\"id\":100"), std::string::npos);
}

TEST(PgSubscriber, ReadsTheSnapshotAgainAfterALoss) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS quotes");
  db->sql("CREATE TABLE quotes (symbol text PRIMARY KEY, id bigint)");
  db->sql("INSERT INTO quotes VALUES ('A', 1), ('B', 2)");
  Fixture f(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade } }, reconnect: 50ms"));
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<TradeCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming() && collector.count() == 2; }));
  db->terminate("nodenative fromDb");
  db->sql("UPDATE quotes SET id = 3 WHERE symbol = 'A'"); // while it is gone: in the next snapshot
  ASSERT_TRUE(waitFor([&] { return subscriber.snapshots() == 2 && subscriber.streaming(); })) << subscriber.snapshots();
  ASSERT_TRUE(waitFor([&] { return collector.count() == 4; })) << collector.count();
  db->sql("INSERT INTO quotes VALUES ('C', 4)");
  ASSERT_TRUE(waitFor([&] { return collector.count() == 5; })) << collector.count();
  // The second snapshot, in the order of the table's rows (the update moved A after B), then the change
  std::vector<std::string> received = collector.received();
  std::vector<std::string> second{received[2].substr(0, 9), received[3].substr(0, 9)};
  std::ranges::sort(second);
  EXPECT_EQ(second, (std::vector<std::string>{"A {\"id\":3", "B {\"id\":2"}));
  EXPECT_EQ(received[4].substr(0, 9), "C {\"id\":4");
  EXPECT_GE(subscriber.disconnections(), 1u);
}

// A table named by someone else: the column px is the field price, and the table's own column price is not read
TEST(PgSubscriber, ColumnsOfTheConfig) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS quotes");
  db->sql("CREATE TABLE quotes (ticker text PRIMARY KEY, id bigint, px bigint, price bigint, ix integer)");
  db->sql("INSERT INTO quotes VALUES ('A', 1, 10, 99, 5), ('B', 2, 20, 99, 6)");
  Fixture f(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, symbol: ticker, columns: { "
                                "price: px, inner.x: ix } } }"));
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<TradeCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming() && collector.count() == 2; }));
  db->sql("UPDATE quotes SET px = 11, ix = 7 WHERE ticker = 'A'");
  ASSERT_TRUE(waitFor([&] { return collector.count() == 3; })) << collector.count();
  std::vector<std::string> values;
  for (const std::string &received : collector.received()) {
    const size_t price = received.find("\"price\":");
    const size_t x = received.find("\"x\":");
    values.push_back(received.substr(0, 1) + " " + received.substr(price + 8, received.find(',', price) - price - 8) +
                     " " + received.substr(x + 4, received.find(',', x) - x - 4));
  }
  EXPECT_EQ(values, (std::vector<std::string>{"A 10 5", "B 20 6", "A 11 7"}));
  EXPECT_EQ(subscriber.dropped(), 0u);
}

// A text column of a SymbolIdOf: the symbol of that text in its table; a row of an unknown one is dropped
TEST(PgSubscriber, SymbolIds) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS requests");
  db->sql("CREATE TABLE requests (symbol text PRIMARY KEY, id bigint, flow text)");
  db->sql("INSERT INTO requests VALUES ('A', 1, 'F2'), ('B', 2, NULL), ('C', 3, 'F9')");
  Fixture f("  - { name: fromDb, type: PgSubscriber, thread: in, params: { connection: \"" + db->conninfo() +
                "\", tables: { requests: { message: Requests, type: pgtest.Request } } } }\n"
                "  - { name: collector, type: RequestCollector, thread: in }\n",
            false);
  f.engine.addSymbolTable("pgtest.Flow", 8);
  SymbolTable<MainSymbol> names(f.engine.getSymbolTable<pgtest::FlowSym>().store());
  names.getIndex(MainSymbol::of("F1"));
  const SymbolId f2 = names.getIndex(MainSymbol::of("F2"));
  f.engine.start();
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<RequestCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return collector.received().size() == 2 && subscriber.dropped() == 1; }))
      << subscriber.dropped();
  EXPECT_EQ(collector.received(), (std::vector<std::string>{"1 " + std::to_string(f2), "2 -"}));
}

// unknownSymbols: add (the default) adds the symbol of a row that the table doesn't have; ignore drops the row, and
// fail fails the engine at the first
TEST(PgSubscriber, UnknownSymbols) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS quotes");
  db->sql("CREATE TABLE quotes (name text PRIMARY KEY, id bigint, price bigint)");
  db->sql("INSERT INTO quotes VALUES ('A', 1, 10), ('X', 2, 20)");
  for (const char *mode : {"add", "ignore", "fail"}) {
    SCOPED_TRACE(mode);
    const bool add = mode == std::string_view("add");
    Fixture f(subscriberNode(*db, std::string("unknownSymbols: ") + mode +
                                      ", tables: { quotes: { message: Copies, type: pgtest.Trade, symbol: name } }"),
              false);
    std::atomic<int> failures{0};
    f.engine.onFail([&] { failures.fetch_add(1); });
    f.engine.start();
    auto &subscriber = f.node<PgSubscriberNode>("fromDb");
    auto &collector = f.node<TradeCollector>("collector");
    ASSERT_TRUE(waitFor([&] { return subscriber.streaming() && collector.count() + subscriber.unknownSymbols() == 2; }))
        << collector.count() << " " << subscriber.unknownSymbols();
    db->sql("INSERT INTO quotes VALUES ('Y', 3, 30), ('B', 4, 40)");
    ASSERT_TRUE(waitFor([&] { return collector.count() + subscriber.unknownSymbols() == 4; }))
        << collector.count() << " " << subscriber.unknownSymbols();
    db->sql("DELETE FROM quotes WHERE name IN ('Y', 'B')");
    std::vector<std::string> symbols;
    for (const std::string &received : collector.received()) {
      symbols.push_back(received.substr(0, received.find(' ')));
    }
    SymbolTable<MainSymbol> main = f.engine.getSymbolTable<MainSymbol>();
    if (add) {
      EXPECT_EQ(symbols, (std::vector<std::string>{"A", "X", "Y", "B"}));
      EXPECT_NE(main.find(MainSymbol::of("X")), UndefinedSymbol);
    } else {
      EXPECT_EQ(symbols, (std::vector<std::string>{"A", "B"}));
      EXPECT_EQ(main.find(MainSymbol::of("X")), UndefinedSymbol);
      EXPECT_EQ(main.size(), 3u) << "A, B and C of the config";
    }
    EXPECT_EQ(subscriber.unknownSymbols(), add ? 0u : 2u);
    EXPECT_EQ(subscriber.dropped(), 0u) << "counted apart";
    if (mode == std::string_view("fail")) {
      EXPECT_EQ(failures.load(), 1) << "once";
      EXPECT_EQ(f.engine.failure(),
                "node fromDb: a row of quotes names the symbol main X, which our table doesn't have (unknownSymbols: "
                "fail)");
    } else {
      EXPECT_EQ(failures.load(), 0);
      EXPECT_EQ(f.engine.failure(), "");
    }
  }
  const auto configError = [&](const std::string &nodes) { return errorOf([&] { Fixture f(nodes, false); }); };
  EXPECT_NE(configError(subscriberNode(*db, "unknownSymbols: maybe, tables: { quotes: { message: Copies, type: "
                                            "pgtest.Trade, symbol: name } }"))
                .find("unknownSymbols: add (the default), ignore or fail"),
            std::string::npos);
}

// A symbol read from a binary value that isn't a text, an integer here: the failure names its text, not its bytes
TEST(PgSubscriber, UnknownSymbolFromBinary) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS quotes");
  db->sql("CREATE TABLE quotes (code integer PRIMARY KEY, id bigint, price bigint)");
  db->sql("INSERT INTO quotes VALUES (7, 1, 10)");
  Fixture f(subscriberNode(*db,
                           "unknownSymbols: fail, tables: { quotes: { message: Copies, type: pgtest.Trade, symbol: "
                           "code } }"),
            false);
  f.engine.start();
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  ASSERT_TRUE(waitFor([&] { return subscriber.unknownSymbols() == 1; }));
  EXPECT_TRUE(subscriber.binarySnapshot());
  EXPECT_EQ(
      f.engine.failure(),
      "node fromDb: a row of quotes names the symbol main 7, which our table doesn't have (unknownSymbols: fail)");
}

// unknownSymbols, at the text of a symbol ID field, which is never added: with add, its row is dropped; with ignore
// counted apart; with fail, it fails the engine
TEST(PgSubscriber, UnknownSymbolOfAField) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS requests");
  db->sql("CREATE TABLE requests (symbol text PRIMARY KEY, id bigint, flow text)");
  db->sql("INSERT INTO requests VALUES ('A', 1, 'F1'), ('B', 2, 'F9')");
  for (const char *mode : {"add", "ignore", "fail"}) {
    SCOPED_TRACE(mode);
    const bool add = mode == std::string_view("add");
    Fixture f("  - { name: fromDb, type: PgSubscriber, thread: in, params: { connection: \"" + db->conninfo() +
                  "\", unknownSymbols: " + mode +
                  ", tables: { requests: { message: Requests, type: pgtest.Request } } } }\n"
                  "  - { name: collector, type: RequestCollector, thread: in }\n",
              false);
    f.engine.addSymbolTable("pgtest.Flow", 8);
    const SymbolId f1 =
        SymbolTable<MainSymbol>(f.engine.getSymbolTable<pgtest::FlowSym>().store()).getIndex(MainSymbol::of("F1"));
    f.engine.start();
    auto &subscriber = f.node<PgSubscriberNode>("fromDb");
    auto &collector = f.node<RequestCollector>("collector");
    const bool fail = mode == std::string_view("fail");
    ASSERT_TRUE(waitFor([&] {
      return collector.received().size() + subscriber.dropped() + subscriber.unknownSymbols() == 2 &&
             (!fail || !f.engine.failure().empty()); // counted, then failed
    })) << subscriber.dropped();
    EXPECT_EQ(collector.received(), (std::vector<std::string>{"1 " + std::to_string(f1)}));
    EXPECT_EQ(subscriber.dropped(), add ? 1u : 0u);
    EXPECT_EQ(subscriber.unknownSymbols(), add ? 0u : 1u);
    EXPECT_EQ(f.engine.failure(), fail ? "node fromDb: a row of requests names the symbol pgtest.Flow F9, which our "
                                         "table doesn't have (unknownSymbols: fail)"
                                       : "");
  }
}

// A NULL, or a field without its column, leaves the default of the field: in the snapshot and in the changes
TEST(PgSubscriber, Defaults) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS lots");
  db->sql("CREATE TABLE lots (symbol text PRIMARY KEY, id bigint, size bigint)");
  db->sql("INSERT INTO lots VALUES ('A', 1, 5), ('B', 2, NULL)");
  Fixture f("  - { name: fromDb, type: PgSubscriber, thread: in, params: { connection: \"" + db->conninfo() +
            "\", tables: { lots: { message: Lots, type: pgtest.Lot } } } }\n"
            "  - { name: collector, type: LotCollector, thread: in }\n");
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<LotCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming() && collector.received().size() == 2; }));
  db->sql("INSERT INTO lots VALUES ('C', 3, NULL)");
  ASSERT_TRUE(waitFor([&] { return collector.received().size() == 3; })) << collector.received().size();
  EXPECT_EQ(collector.received(), (std::vector<std::string>{"1 5 7", "2 100 7", "3 100 7"}));
  EXPECT_EQ(subscriber.dropped(), 0u);
}

// The rows of a table of symbols, into a symbol table by a SymbolSubscriber: each symbol filled once, a level of NULLs
// later
TEST(PgSubscriber, RowsOfSymbols) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS flows");
  db->sql("CREATE TABLE flows (name text PRIMARY KEY, max_qty bigint, book text)");
  db->sql("INSERT INTO flows VALUES ('F1', 500, 'EQ1'), ('F2', NULL, NULL)");
  Fixture f("  - { name: fromDb, type: PgSubscriber, thread: in, params: { connection: \"" + db->conninfo() +
                "\", tables: { flows: { message: Flows, type: pgtest.Flow, columns: { maxQty: max_qty } } } } }\n"
                "  - { name: flows, type: SymbolSubscriber, params: { symbols: pgtest.Flow, message: Flows } }\n",
            true, "  - { type: pgtest.Flow, capacity: 8 }\n");
  auto &subscriber = f.node<SymbolSubscriberNode>("flows");
  SymbolTable<pgtest::FlowSym> flows = f.engine.getSymbolTable<pgtest::FlowSym>();
  const auto flow = [&](const char *name) {
    const SymbolId id = flows.find(pgtest::FlowSym{.h = MainSymbol::of(name)});
    return id == UndefinedSymbol ? std::string("-")
                                 : std::to_string(flows.at(id).maxQty) + " " + flows.at(id).book + " " +
                                       std::to_string(flows.store().filled(id));
  };
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 2; })) << subscriber.received();
  EXPECT_EQ(flow("F1"), "500 EQ1 " + std::to_string(sizeof(pgtest::FlowSym)));
  EXPECT_EQ(flow("F2"), "0  " + std::to_string(sizeof(MainSymbol))) << "NULLs: its name only";

  db->sql("UPDATE flows SET max_qty = 300, book = 'EQ2' WHERE name = 'F2'");
  db->sql("UPDATE flows SET max_qty = 600 WHERE name = 'F1'");
  db->sql("INSERT INTO flows VALUES ('F3', 100, 'EQ3')");
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 5; })) << subscriber.received();
  EXPECT_EQ(flow("F2"), "300 EQ2 " + std::to_string(sizeof(pgtest::FlowSym))) << "filled";
  EXPECT_EQ(flow("F1"), "500 EQ1 " + std::to_string(sizeof(pgtest::FlowSym))) << "filled once";
  EXPECT_EQ(flow("F3"), "100 EQ3 " + std::to_string(sizeof(pgtest::FlowSym)));
  EXPECT_EQ(subscriber.dropped(), 1u);
}

// Columns of other types: a boolean into an integer, a date into a time, a numeric into a double
TEST(PgSubscriber, ColumnsOfOtherTypes) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS typed_quotes");
  db->sql("CREATE TABLE typed_quotes (symbol text PRIMARY KEY, id bigint, small boolean, time date, qty numeric, age "
          "numeric, note uuid)");
  db->sql("INSERT INTO typed_quotes VALUES ('A', 1, true, '2025-12-20', 2.5, -7, NULL), ('B', 2, false, NULL, NULL, "
          "1.5, NULL)");
  Fixture f(subscriberNode(*db, "tables: { typed_quotes: { message: Copies, type: pgtest.Trade } }"));
  auto &subscriber = f.node<PgSubscriberNode>("fromDb");
  auto &collector = f.node<TradeCollector>("collector");
  ASSERT_TRUE(waitFor([&] { return subscriber.streaming() && collector.count() == 1 && subscriber.dropped() == 1; }))
      << collector.count() << " " << subscriber.dropped();
  const std::string a = collector.received().at(0);
  EXPECT_NE(a.find("\"small\":1,"), std::string::npos) << a;
  EXPECT_NE(a.find("\"time\":\"2025-12-20T00:00:00Z\""), std::string::npos) << a;
  EXPECT_NE(a.find("\"qty\":2.5,"), std::string::npos) << a;
  EXPECT_NE(a.find("\"age\":\"-7ns\""), std::string::npos) << a;
  db->sql("INSERT INTO typed_quotes VALUES ('C', 3, NULL, NULL, NULL, NULL, '0b4f86a2-4c6e-4b2a-9d0a-2f6c5a8e9b11')");
  ASSERT_TRUE(waitFor([&] { return subscriber.dropped() == 2; })) << "a uuid longer than the note";
}

// The values in binary give what their text gives, the snapshot's and the changes': each type that has a reader, into
// each field it can take, and its errors (a row dropped). A column without a reader: the table and the changes as text
TEST(PgSubscriber, BinaryAsText) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS typed_a, typed_b, typed_c, typed_d, typed_e; "
          "DROP TYPE IF EXISTS mood; DROP DOMAIN IF EXISTS posint; DROP TYPE IF EXISTS nosend CASCADE");
  db->sql("CREATE TYPE mood AS ENUM ('ok', 'sad'); CREATE DOMAIN posint AS integer CHECK (VALUE > 0)");
  // A type without a binary form, as some of extensions: text's input and output, no send function
  db->sql("CREATE TYPE nosend; CREATE FUNCTION nosend_in(cstring) RETURNS nosend AS 'textin' LANGUAGE internal "
          "IMMUTABLE STRICT; CREATE FUNCTION nosend_out(nosend) RETURNS cstring AS 'textout' LANGUAGE internal "
          "IMMUTABLE STRICT; CREATE TYPE nosend (INPUT = nosend_in, OUTPUT = nosend_out, LIKE = text)");
  struct Case {
    std::string table, create, rows, changes;
    size_t snapshot, changed;
    bool binary; // the changes in binary
  };
  const std::vector<Case> cases{
      {"typed_a",
       "(symbol text PRIMARY KEY, id bigint, price bigint, qty double precision, ratio real, small smallint, buy "
       "boolean, big numeric(20,0), note varchar(24), time timestamptz, age interval, \"inner.x\" integer, "
       "\"levels.0\" integer, \"levels.1\" bigint)",
       "('A', 1, -9223372036854775808, '-0', 1.1, -32768, true, 18446744073709551615, 'it''s', "
       "'1970-01-01 00:00:00.000001+00', 'P1DT2H3M4.5S', -2147483648, 0, 2147483647), "
       "('B', 2, 9223372036854775807, 'NaN', 'Infinity', 32767, false, 0, NULL, '2262-04-11 23:47:16.854775+00', "
       "'PT-1.5S', NULL, NULL, -1), "
       "('C', 3, 0, 1e308, 3.4028235e38, 0, NULL, 1, '', '1677-09-21 00:12:43.145225+00', "
       "'P-106751DT-23H-47M-16.854775S', 1, 2, 3), "
       "('D', 4, 1, 0.1, 0.1, 1, true, 2, 'x', '1600-01-01 00:00:00+00', 'PT0S', 1, 1, 1), " // time out of range
       "('E', 5, 1, 0.1, 0.1, 1, true, 2, 'x', 'infinity', 'PT0S', 1, 1, 1), "
       "('F', 6, 1, 0.1, 0.1, 1, true, 18446744073709551616, 'x', NULL, NULL, 1, 1, 1), " // beyond 64 bits
       "('G', 7, 1, 0.1, 0.1, 1, true, 2, 'x', NULL, NULL, 1, 1, 2147483648)",            // beyond 32 bits
       "('K1', 100, 5, 1e-308, 1e-45, 1, true, 12345678901234567890, 'y', '2025-12-20 10:00:00.123457+00', 'P2W', 7, "
       "8, 9), ('K2', 101, 5, 1, 1, 1, true, 1, 'y', NULL, 'P1M', 1, 1, 1), " // months
       "('K3', 102, 5, '-Infinity', '-Infinity', 1, false, 1, 'y', '2000-01-01 00:00:00+00', 'P-1D', 1, 1, 1)",
       7, 3, true},
      {"typed_b",
       "(symbol varchar(8) PRIMARY KEY, id integer, price numeric, qty numeric(10,4), ratio double precision, small "
       "boolean, buy integer, big bigint, note mood, time date, age bigint, \"inner.x\" smallint, \"inner.y\" numeric, "
       "\"levels.0\" posint, \"levels.1\" jsonb)",
       "('A', 1, -12, 2.5, 0.1, true, 1, 9223372036854775807, 'ok', '2025-12-20', -5, -7, 1000, 3, '7'), "
       "('B', 2, 0, -999999.9999, 1e300, false, 0, 1, 'sad', '1970-01-01', 9223372036854775807, 0, 0, 1, '-8'), "
       "('C', 3, 7, 'NaN', -0.0, NULL, NULL, 5, NULL, '1677-09-22', NULL, NULL, 1e-0, NULL, NULL), "
       "('H', 8, 1, 1, 1, true, 1, -1, 'ok', NULL, NULL, NULL, NULL, NULL, NULL), "        // not unsigned"
       "('D', 4, 1.5, 1, 1, true, 2, 1, 'ok', NULL, NULL, NULL, NULL, NULL, NULL), "       // 2 is not a bool
       "('E', 5, 1, 1, 1, true, 1, 1, 'ok', '1677-01-01', NULL, NULL, NULL, NULL, NULL), " // before 1677-09-21
       "('F', 6, 1, 1, 1, true, 1, 1, 'ok', NULL, NULL, NULL, 1.5, NULL, NULL), "
       "('G', 7, 1, 1, 1, true, 1, 1, 'ok', NULL, NULL, NULL, NULL, NULL, '\"x\"')",
       "('K1', 100, 123456789012345678, 12.5, 2.5, false, 1, 3, 'sad', '2262-04-11', 1, 1, 1, 1, '1'), "
       "('K2', 101, -9223372036854775809, 1, 1, true, 1, 1, 'ok', NULL, NULL, NULL, NULL, NULL, NULL)",
       8, 2, true},
      {"typed_d", // the symbol of a number, a real into a double, a text with blanks
       "(symbol bigint PRIMARY KEY, id bigint, qty real, ratio real, note char(6), time timestamp, price numeric)",
       "(1, 1, 1.1, 0.1, 'ab', '2025-12-20 10:00:00.5', 12), (2, 2, 3.4028235e38, '-0', 'abcdef', "
       "'1999-12-31 23:59:59.999999', -3), (3, 3, 1e-45, 'NaN', NULL, NULL, 9223372036854775808)",
       "(4, 100, 16777217, 16777216, 'x', '2000-01-01', 0)", 3, 1, true},
      {"typed_e", "(symbol text PRIMARY KEY, id bigint, extra nosend)", // a column without a field: as text too
       "('A', 1, 'x'), ('B', 2, NULL)", "('K1', 100, 'y')", 2, 1, false},
      {"typed_c", "(symbol text PRIMARY KEY, id bigint, note uuid, time timestamp, qty real)",
       "('A', 1, NULL, '2025-12-20 10:00:00.5', 3), ('B', 2, '0b4f86a2-4c6e-4b2a-9d0a-2f6c5a8e9b11', NULL, NULL), "
       "('C', 3, NULL, NULL, 1.1)",
       "('K1', 100, NULL, '1999-12-31 23:59:59.999999', -4)", 3, 1, false},
  };
  for (const Case &c : cases) {
    SCOPED_TRACE(c.table);
    db->sql("CREATE TABLE " + c.table + " " + c.create + "; INSERT INTO " + c.table + " VALUES " + c.rows);
    const auto run = [&](bool binary, bool &binaryValues) {
      db->sql("DROP PUBLICATION IF EXISTS nn_fromdb");
      Fixture f(subscriberNode(*db, "tables: { " + c.table + ": { message: Copies, type: pgtest.Trade } }, binary: " +
                                        (binary ? "true" : "false")));
      auto &subscriber = f.node<PgSubscriberNode>("fromDb");
      auto &collector = f.node<TradeCollector>("collector");
      const auto rows = [&] { return subscriber.received() + subscriber.dropped(); };
      EXPECT_TRUE(waitFor([&] { return subscriber.streaming() && rows() == c.snapshot; })) << rows();
      db->sql("INSERT INTO " + c.table + " VALUES " + c.changes);
      EXPECT_TRUE(waitFor([&] { return rows() == c.snapshot + c.changed; })) << rows();
      db->sql("DELETE FROM " + c.table + " WHERE id >= 100");
      EXPECT_EQ(subscriber.binarySnapshot(), subscriber.binaryStream());
      binaryValues = subscriber.binaryStream();
      std::vector<std::string> received = collector.received();
      received.push_back("dropped " + std::to_string(subscriber.dropped()));
      return received;
    };
    bool textValues = true;
    bool binaryValues = false;
    const std::vector<std::string> text = run(false, textValues);
    const std::vector<std::string> binary = run(true, binaryValues);
    EXPECT_EQ(binary, text);
    EXPECT_FALSE(textValues);
    EXPECT_EQ(binaryValues, c.binary);
    EXPECT_GE(text.size(), 3u) << "rows published";
  }
}

TEST(PgSubscriber, Errors) {
  NEEDS_SERVER();
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb, other; DROP TABLE IF EXISTS quotes, others");
  const auto startError = [&](const std::string &nodes) { return errorOf([&] { Fixture f(nodes); }); };
  EXPECT_NE(startError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade } }"))
                .find("table quotes doesn't exist"),
            std::string::npos);
  db->sql("CREATE TABLE quotes (symbol text PRIMARY KEY, id bigint); CREATE TABLE others (id bigint)");
  db->sql("CREATE PUBLICATION other FOR TABLE others");
  EXPECT_NE(startError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade } }, "
                                           "publication: other"))
                .find("the publication other doesn't have the table quotes"),
            std::string::npos);

  const auto configError = [&](const std::string &nodes) { return errorOf([&] { Fixture f(nodes, false); }); };
  EXPECT_NE(configError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: nope } }"))
                .find("unknown message type nope"),
            std::string::npos);
  EXPECT_NE(configError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, key: x } }"))
                .find("unknown key key"),
            std::string::npos);
  EXPECT_NE(configError(subscriberNode(*db, "tables: [quotes]")).find("tables: a map of tables"), std::string::npos);
  // The columns of the config: fields of the type, and columns of the table
  EXPECT_NE(configError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, columns: { "
                                            "prize: px } } }"))
                .find("columns: type pgtest.Trade has no field prize"),
            std::string::npos);
  EXPECT_NE(startError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, columns: { "
                                           "price: px, qty: amount } } }"))
                .find("table quotes has no column px, amount"),
            std::string::npos);
  EXPECT_NE(startError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, symbol: ticker "
                                           "} }"))
                .find("table quotes has no column ticker"),
            std::string::npos);
  // A column of a type its field can't take
  db->sql("DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE quotes; CREATE TABLE quotes (symbol text PRIMARY KEY, id "
          "bigint, price timestamptz, ix interval)");
  std::string error = startError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade } }"));
  EXPECT_NE(error.find("table quotes: the field price (int64_t) can't take the column price (timestamp with time "
                       "zone)"),
            std::string::npos)
      << error;
  db->sql("ALTER TABLE quotes DROP COLUMN price");
  error = startError(subscriberNode(*db, "tables: { quotes: { message: Copies, type: pgtest.Trade, columns: { "
                                         "inner.x: ix } } }"));
  EXPECT_NE(error.find("table quotes: the field inner.x (int32_t) can't take the column ix (interval)"),
            std::string::npos)
      << error;
}
