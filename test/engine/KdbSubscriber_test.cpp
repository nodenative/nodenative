// KdbSubscriber: the rows of the tables of a q process as messages, here from a fake tickerplant on a thread of the
// test that speaks q's IPC: its login, the subscriptions it answers, and the updates that the test sends

#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/KdbNodes.hpp>
#include <native/engine/SymbolNodes.hpp>

#include "../../src/engine/KdbIpc.hpp"
#include "../../src/engine/NetIo.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;
using kdb::Type;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace kdbsubtest {

struct TradeMsg {
  NN_MSG("kdbsubtest.Trade", 1)
  int64_t price = 0;
  double qty = 0;
  int32_t size = -1; // the default that a null leaves
  bool buy = false;
  char note[8] = {};
  NanoTimestamp stamp;
  SymbolIdOf<MainSymbol> venue;
  NN_FIELDS(TradeMsg, price, qty, size, buy, note, stamp, venue)
};

/// A field of each kind, with defaults that a null of q leaves
struct AllMsg {
  NN_MSG("kdbsubtest.All", 1)
  bool flag = true;
  int8_t i8 = 7;
  int16_t i16 = 7;
  int32_t i32 = 7;
  int64_t i64 = 7;
  uint8_t u8 = 7;
  uint16_t u16 = 7;
  uint32_t u32 = 7;
  uint64_t u64 = 7;
  float f32 = 7;
  double f64 = 7;
  NanoTimestamp ts{NanoDuration(7)};
  NanoDuration dur{7};
  char text[6] = "dflt";
  SymbolIdOf<MainSymbol> venue{7};
  NN_FIELDS(AllMsg, flag, i8, i16, i32, i64, u8, u16, u32, u64, f32, f64, ts, dur, text, venue)
};

/// A symbol that has a name first, its limits later: the rows of a table of q fill them
struct FlowSym {
  NN_SYM("kdbsubtest.Flow", 1)
  MainSymbol h;
  int64_t maxQty;
  NN_FIELDS(FlowSym, h, maxQty)
};

} // namespace kdbsubtest

NN_REGISTER_MSG(kdbsubtest::TradeMsg)
NN_REGISTER_MSG(kdbsubtest::AllMsg)
NN_REGISTER_SYM(kdbsubtest::FlowSym)

namespace kdbsubtest {

namespace {

/// q's times start at 2000-01-01
constexpr int64_t Epoch = 946'684'800'000'000'000;
constexpr int64_t Day = 86'400'000'000'000;

/// Keeps the messages of a type, with the names of their symbols, on the thread of the subscriber
template <class T> class Collector : public NodeBase {
public:
  using NodeBase::NodeBase;
  void onMsg(SymbolId symbol, const T &msg) {
    const MainSymbol *found = engine().template getSymbolTable<MainSymbol>().get(symbol);
    std::lock_guard lock(_mutex);
    _symbols.emplace_back(found == nullptr ? "-" : std::string(found->nameView()));
    _messages.push_back(msg);
  }
  std::vector<T> messages() {
    std::lock_guard lock(_mutex);
    return _messages;
  }
  std::vector<std::string> symbols() {
    std::lock_guard lock(_mutex);
    return _symbols;
  }
  size_t count() {
    std::lock_guard lock(_mutex);
    return _messages.size();
  }

private:
  std::mutex _mutex;
  std::vector<T> _messages;
  std::vector<std::string> _symbols;
};

class KdbSubTrades : public Collector<TradeMsg> {
public:
  using Collector::Collector;
  void init() override { engine().subscribeMsg<TradeMsg, MainSymbol, &KdbSubTrades::onMsg>(*this, "Trades"); }
};

class KdbSubAll : public Collector<AllMsg> {
public:
  using Collector::Collector;
  void init() override { engine().subscribeMsg<AllMsg, MainSymbol, &KdbSubAll::onMsg>(*this, "Alls"); }
};

} // namespace
} // namespace kdbsubtest

using kdbsubtest::KdbSubAll;
using kdbsubtest::KdbSubTrades;
NN_REGISTER_NODE(KdbSubTrades)
NN_REGISTER_NODE(KdbSubAll)

namespace kdbsubtest {

namespace {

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

testing::AssertionResult contains(const std::string &text, const std::string &part) {
  return text.find(part) != std::string::npos ? testing::AssertionSuccess()
                                              : testing::AssertionFailure() << text << " has no " << part;
}

/// Writes an object of q
using Write = std::function<void(kdb::Writer &)>;

/// A vector of a fixed width
template <class T> Write vec(Type type, std::vector<T> items) {
  return [type, items](kdb::Writer &writer) {
    std::byte *at = writer.vector(type, uint32_t(items.size()));
    if (!items.empty()) {
      std::memcpy(at, items.data(), items.size() * sizeof(T));
    }
  };
}
Write longs(std::vector<int64_t> items) { return vec(Type::Long, std::move(items)); }
Write floats(std::vector<double> items) { return vec(Type::Float, std::move(items)); }
Write syms(std::vector<std::string> items) {
  return [items](kdb::Writer &writer) {
    writer.symbols(uint32_t(items.size()));
    for (const std::string &item : items) {
      writer.symbolItem(item);
    }
  };
}
/// A general list of char vectors
Write strings(std::vector<std::string> items) {
  return [items](kdb::Writer &writer) {
    writer.list(uint32_t(items.size()));
    for (const std::string &item : items) {
      writer.chars(item);
    }
  };
}
/// An empty column of a type: () for a general list
Write empty(Type type) {
  return [type](kdb::Writer &writer) {
    if (type == Type::Symbol) {
      writer.symbols(0);
    } else if (type == Type::List) {
      writer.list(0);
    } else {
      writer.vector(type, 0);
    }
  };
}

using Columns = std::vector<std::pair<std::string, Write>>;

/// A table of q
Write table(Columns columns) {
  return [columns](kdb::Writer &writer) {
    writer.table();
    writer.symbols(uint32_t(columns.size()));
    for (const auto &column : columns) {
      writer.symbolItem(column.first);
    }
    writer.list(uint32_t(columns.size()));
    for (const auto &column : columns) {
      column.second(writer);
    }
  };
}

/// A keyed table: the table of its keys, the table of its values
Write keyed(Columns keys, Columns values) {
  return [keys, values](kdb::Writer &writer) {
    writer.dict();
    table(keys)(writer);
    table(values)(writer);
  };
}

/// A list of objects
Write list(std::vector<Write> items) {
  return [items](kdb::Writer &writer) {
    writer.list(uint32_t(items.size()));
    for (const Write &item : items) {
      item(writer);
    }
  };
}

Write symbol(std::string text) {
  return [text](kdb::Writer &writer) { writer.symbol(text); };
}

std::string message(kdb::MessageType type, const Write &object) {
  std::string out;
  kdb::Writer writer(out);
  writer.begin(type);
  object(writer);
  writer.end();
  return out;
}

/// An update as tick.q sends it: (`upd; `table; rows)
std::string update(const std::string &name, const Write &rows) {
  return message(kdb::MessageType::Async, list({symbol("upd"), symbol(name), rows}));
}

/// The columns of the trades of tick.q: time first, which no field takes
const Columns TradeSchema = {
    {"time", empty(Type::Timespan)}, {"sym", empty(Type::Symbol)},      {"price", empty(Type::Long)},
    {"qty", empty(Type::Float)},     {"size", empty(Type::Int)},        {"buy", empty(Type::Boolean)},
    {"note", empty(Type::List)},     {"stamp", empty(Type::Timestamp)}, {"venue", empty(Type::Symbol)}};

/// Trades of tick.q: a time, then the columns of TradeMsg
Write trades(std::vector<std::string> sym, std::vector<int64_t> price, std::vector<std::string> venue) {
  const size_t n = sym.size();
  return table({{"time", vec(Type::Timespan, std::vector<int64_t>(n, 1))},
                {"sym", syms(std::move(sym))},
                {"price", longs(std::move(price))},
                {"qty", floats(std::vector<double>(n, 1.5))},
                {"size", vec(Type::Int, std::vector<int32_t>(n, 10))},
                {"buy", vec(Type::Boolean, std::vector<uint8_t>(n, 1))},
                {"note", strings(std::vector<std::string>(n, "hi"))},
                {"stamp", vec(Type::Timestamp, std::vector<int64_t>(n, 0))},
                {"venue", syms(std::move(venue))}});
}

/// A tickerplant on a port of 127.0.0.1, on a thread: it takes one connection at a time, logs it in (with a login,
/// that one only, else it closes it as q does), answers the sync calls (function; `table; syms) with (`table; rows):
/// an empty table of its schema, or an answer that the test gives, and sends the messages that the test gives to the
/// connection that is open once it answered a call of it, as tick.q publishes to its subscribers only
class FakeTp {
public:
  explicit FakeTp(std::map<std::string, Columns> tables, std::string login = {})
      : _tables(std::move(tables)), _login(std::move(login)),
        _listener(netio::tcpListen(netio::resolve("127.0.0.1:0"))), _port(netio::portOf(_listener.localAddress())) {
    _thread = std::thread([this] { run(); });
  }
  ~FakeTp() {
    _stop = true;
    _thread.join();
  }
  std::string address() const { return "127.0.0.1:" + std::to_string(_port); }

  /// The answer to the calls for a table: the whole object
  void answer(const std::string &name, Write object) {
    std::lock_guard lock(_mutex);
    _answers[name] = std::move(object);
  }
  /// Sends a message to the connection that is open, after the answer of a call, in the order of the calls
  void send(std::string bytes) {
    std::lock_guard lock(_mutex);
    _out.push_back(std::move(bytes));
  }
  /// The messages not sent yet
  size_t unsent() {
    std::lock_guard lock(_mutex);
    return _out.size();
  }
  /// The sync calls, "function table syms" with the syms as q writes them: ` or `A`B
  std::vector<std::string> calls() {
    std::lock_guard lock(_mutex);
    return _calls;
  }
  /// The answers to a sync call of the tickerplant: "'text" for an error
  std::vector<std::string> responses() {
    std::lock_guard lock(_mutex);
    return _responses;
  }
  size_t logins() const { return _logins.load(); }
  /// Answers no sync call
  void muteCalls(bool mute) { _muteCalls = mute; }
  /// Closes the connection
  void drop() {
    _drop = true;
    waitFor([&] { return !_drop.load(); });
  }

private:
  void run() {
    netio::Socket connection;
    std::string in;
    bool loggedIn = false;
    bool subscribed = false;
    while (!_stop) {
      if (_drop) {
        connection.close();
        _drop = false;
      }
      if (!connection) {
        if (netio::waitReady(_listener, false, 10ms)) {
          connection = netio::tcpAccept(_listener);
          in.clear();
          loggedIn = false;
          subscribed = false;
        }
        continue;
      }
      if (subscribed) {
        std::deque<std::string> out;
        {
          std::lock_guard lock(_mutex);
          out.swap(_out);
        }
        for (const std::string &bytes : out) {
          sendAll(connection, bytes);
        }
      }
      if (!netio::waitReady(connection, false, 1ms)) {
        continue;
      }
      char buffer[65536];
      const ssize_t got = netio::receiveSome(connection, buffer, sizeof(buffer));
      if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        continue;
      }
      if (got <= 0) {
        connection.close();
        continue;
      }
      in.append(buffer, size_t(got));
      if (!loggedIn) {
        const size_t end = in.find('\0');
        if (end == std::string::npos) {
          continue;
        }
        if (!_login.empty() && in.substr(0, end - 1) != _login) { // without the capability
          connection.close();
          continue;
        }
        in.erase(0, end + 1);
        sendAll(connection, std::string(1, '\3'));
        loggedIn = true;
        ++_logins;
      }
      while (in.size() >= kdb::HeaderSize) {
        uint32_t size;
        std::memcpy(&size, in.data() + 4, 4);
        if (in.size() < size) {
          break;
        }
        subscribed = handle(connection, in.substr(0, size)) || subscribed;
        in.erase(0, size);
      }
    }
  }

  /// Whether it answered a call
  bool handle(netio::Socket &connection, const std::string &bytes) {
    const auto *data = reinterpret_cast<const std::byte *>(bytes.data());
    const kdb::Header header = kdb::readHeader({data, bytes.size()});
    const kdb::Object object = kdb::readMessage({data, bytes.size()});
    std::lock_guard lock(_mutex);
    if (header.type == kdb::MessageType::Response) {
      _responses.push_back(object.type() == Type::Error ? "'" + std::string(object.text()) : "?");
      return false;
    }
    if (header.type != kdb::MessageType::Sync || object.type() != Type::List || object.size() != 3) {
      return false;
    }
    const kdb::Object::Objects items = object.objects();
    auto item = items.begin();
    const std::string function(item->text());
    ++item;
    const std::string name(item->text());
    ++item;
    std::string symbols = item->isAtom() ? "`" : "";
    if (!item->isAtom()) {
      for (const std::string_view each : item->symbols()) {
        symbols += "`" + std::string(each);
      }
    }
    _calls.push_back(function + " " + name + " " + symbols);
    if (_muteCalls) {
      return false;
    }
    std::string response;
    if (const auto given = _answers.find(name); given != _answers.end()) {
      response = message(kdb::MessageType::Response, given->second);
    } else if (const auto found = _tables.find(name); found != _tables.end()) {
      response = message(kdb::MessageType::Response, list({symbol(name), table(found->second)}));
    } else {
      kdb::Writer writer(response);
      writer.begin(kdb::MessageType::Response);
      writer.error(name);
      writer.end();
    }
    sendAll(connection, response);
    return true;
  }

  static void sendAll(netio::Socket &connection, const std::string &bytes) {
    for (size_t sent = 0; sent < bytes.size();) {
      const ssize_t n = netio::sendSome(connection, bytes.data() + sent, bytes.size() - sent);
      if (n < 0) {
        return;
      }
      sent += size_t(n);
      if (n == 0) {
        netio::waitReady(connection, true, 10ms);
      }
    }
  }

  std::mutex _mutex;
  std::map<std::string, Columns> _tables;
  std::map<std::string, Write> _answers;
  std::string _login;
  std::deque<std::string> _out;
  std::vector<std::string> _calls, _responses;
  netio::Socket _listener;
  uint16_t _port;
  std::atomic<bool> _stop{false}, _drop{false}, _muteCalls{false};
  std::atomic<size_t> _logins{0};
  std::thread _thread;
};

/// An engine with a KdbSubscriber, collectors of its messages, and the nodes and symbol tables that a test adds
struct Fixture {
  Fixture(FakeTp &tp,
          const std::string &params,
          const std::string &io = "libuv",
          const std::string &nodes = {},
          const std::string &symbols = {})
      : Fixture(tp.address(), params, io, nodes, symbols) {}
  Fixture(const std::string &address,
          const std::string &params,
          const std::string &io = "libuv",
          const std::string &nodes = {},
          const std::string &symbols = {}) {
    engine.configure(parseYaml(
        R"(
tables:
  - { name: symbols, rows: [{ name: A }, { name: B }, { name: N1 }, { name: N2 }] }
symbols:
  - { type: main, capacity: 16, table: symbols }
)" + symbols +
            R"(
threads:
  - { name: kdb, io: )" +
            io + R"( }
nodes:
  - { name: fromQ, type: KdbSubscriber, thread: kdb, params: { address: ')" +
            address + "', reconnect: 20ms, " + (params.find("timeout:") == std::string::npos ? "timeout: 2s, " : "") +
            params + " } }\n" +
            (params.find("message: Trades") != std::string::npos ? "  - { name: trades, type: KdbSubTrades }\n" : "") +
            (params.find("message: Alls") != std::string::npos ? "  - { name: alls, type: KdbSubAll }\n" : "") + nodes,
        "test.yaml"));
    engine.start();
    subscriber = &node<KdbSubscriberNode>("fromQ");
    trades = dynamic_cast<KdbSubTrades *>(engine.findNode("trades"));
    alls = dynamic_cast<KdbSubAll *>(engine.findNode("alls"));
  }
  ~Fixture() { engine.stop(); }
  template <typename T> T &node(const char *name) { return dynamic_cast<T &>(*engine.findNode(name)); }
  SymbolId symbol(const char *name) { return engine.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of(name)); }

  Engine engine;
  KdbSubscriberNode *subscriber = nullptr;
  KdbSubTrades *trades = nullptr;
  KdbSubAll *alls = nullptr;
};

const std::string TradesConfig = "tables: { trade: { message: Trades, type: kdbsubtest.Trade } }";

} // namespace
} // namespace kdbsubtest

using namespace kdbsubtest;

// tick.q's way: .u.sub[`trade; `] at the check of the start and at the connection, then the updates, tables of rows.
// Each column fills the field of its name, the time of the tickerplant none; the symbols are added to the table.
TEST(KdbSubscriber, Subscribes) {
  for (const char *io : {"libuv", "busy"}) {
    SCOPED_TRACE(io);
    FakeTp tp({{"trade", TradeSchema}});
    Fixture f(tp, TradesConfig, io);
    ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
    EXPECT_EQ(tp.calls(), (std::vector<std::string>{".u.sub trade `", ".u.sub trade `"}));
    tp.send(update("trade", trades({"A", "C"}, {100, -200}, {"B", ""})));
    ASSERT_TRUE(waitFor([&] { return f.trades->count() == 2; }));
    const std::vector<TradeMsg> got = f.trades->messages();
    EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{"A", "C"})); // C added
    EXPECT_EQ(got[0].price, 100);
    EXPECT_EQ(got[1].price, -200);
    EXPECT_EQ(got[0].qty, 1.5);
    EXPECT_EQ(got[0].size, 10);
    EXPECT_TRUE(got[0].buy);
    EXPECT_STREQ(got[0].note, "hi");
    EXPECT_EQ(got[0].stamp.time_since_epoch().count(), Epoch);
    EXPECT_EQ(got[0].venue.id, f.symbol("B"));
    EXPECT_EQ(got[1].venue.id, UndefinedSymbol); // the empty symbol
    EXPECT_EQ(f.subscriber->received(), 2u);
    EXPECT_EQ(f.subscriber->dropped(), 0u);
    EXPECT_EQ(f.subscriber->answers(), 1u);
  }
}

// The answer of the function may have rows: a snapshot, published before the updates. Here a keyed table, the rows
// alone (without the table's name), as `select by sym from trade` gives them. A list after it has its columns, keys
// first.
TEST(KdbSubscriber, Snapshot) {
  FakeTp tp({{"trade", TradeSchema}});
  tp.answer("trade", keyed({{"sym", syms({"A", "B"})}}, {{"price", longs({1, 2})}, {"qty", floats({0.5, 0.25})}}));
  Fixture f(tp, TradesConfig);
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 2; }));
  tp.send(update("trade", list({syms({"B"}), longs({3}), floats({0.75})})));
  tp.send(update("trade", trades({"A"}, {4}, {"A"})));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 4; }));
  const std::vector<TradeMsg> got = f.trades->messages();
  EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{"A", "B", "B", "A"}));
  EXPECT_EQ(got[0].price, 1);
  EXPECT_EQ(got[1].price, 2);
  EXPECT_EQ(got[1].qty, 0.25);
  EXPECT_EQ(got[1].size, -1); // a column that the snapshot doesn't have: the default
  EXPECT_EQ(got[2].price, 3);
  EXPECT_EQ(got[2].qty, 0.75);
  EXPECT_EQ(got[3].price, 4);
  EXPECT_EQ(f.subscriber->answers(), 1u); // the check of the start publishes nothing
}

namespace {

/// An update of the table all: one row, one column
std::string one(const std::string &column, Write values) { return update("all", table({{column, std::move(values)}})); }

template <class T> Write item(Type type, T value) { return vec(type, std::vector<T>{value}); }

} // namespace

// Each type of q into each kind of field it can fill, chosen by the type of each update; a null leaves the default;
// a value that the field can't hold drops its row, a column that the field can't take its update
TEST(KdbSubscriber, Types) {
  Columns untyped; // the types come with the rows
  for (const char *name :
       {"flag", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64", "ts", "dur", "text", "venue"}) {
    untyped.emplace_back(name, empty(Type::List));
  }
  FakeTp tp({{"all", untyped}});
  Fixture f(tp, "tables: { all: { message: Alls, type: kdbsubtest.All } }");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  const SymbolId a = f.symbol("A");
  using Check = std::function<void(const AllMsg &)>;
  const std::vector<std::pair<std::string, Check>> cases = {
      {one("i8", item<int16_t>(Type::Short, 100)), [](const AllMsg &m) { EXPECT_EQ(m.i8, 100); }},
      {one("i8", item<int16_t>(Type::Short, 300)), nullptr},
      {one("i8", item<int16_t>(Type::Short, INT16_MIN)), [](const AllMsg &m) { EXPECT_EQ(m.i8, 7); }},
      {one("i16", item<uint8_t>(Type::Byte, 200)), [](const AllMsg &m) { EXPECT_EQ(m.i16, 200); }},
      {one("i32", item<int64_t>(Type::Long, int64_t(INT32_MAX) + 1)), nullptr},
      {one("i32", item<int64_t>(Type::Long, INT32_MIN + 1)), [](const AllMsg &m) { EXPECT_EQ(m.i32, INT32_MIN + 1); }},
      {one("i64", item<int32_t>(Type::Int, -5)), [](const AllMsg &m) { EXPECT_EQ(m.i64, -5); }},
      {one("u8", item<int64_t>(Type::Long, -1)), nullptr},
      {one("u16", item<int64_t>(Type::Long, 65535)), [](const AllMsg &m) { EXPECT_EQ(m.u16, 65535); }},
      {one("u16", item<int64_t>(Type::Long, 65536)), nullptr},
      {one("u32", item<uint8_t>(Type::Boolean, 1)), [](const AllMsg &m) { EXPECT_EQ(m.u32, 1u); }},
      {one("u64", item<int64_t>(Type::Long, INT64_MIN)), [](const AllMsg &m) { EXPECT_EQ(m.u64, 7u); }},
      {one("flag", item<uint8_t>(Type::Boolean, 0)), [](const AllMsg &m) { EXPECT_FALSE(m.flag); }},
      {one("flag", item<int64_t>(Type::Long, 2)), nullptr},
      {one("f32", item<float>(Type::Real, 1.5f)), [](const AllMsg &m) { EXPECT_EQ(m.f32, 1.5f); }},
      {one("f32", item<double>(Type::Float, 2.5)), [](const AllMsg &m) { EXPECT_EQ(m.f32, 2.5f); }},
      {one("f64", item<int64_t>(Type::Long, 3)), [](const AllMsg &m) { EXPECT_EQ(m.f64, 3.0); }},
      {one("f64", item<double>(Type::Float, std::numeric_limits<double>::quiet_NaN())),
       [](const AllMsg &m) { EXPECT_EQ(m.f64, 7.0); }},
      {one("f64", item<float>(Type::Real, std::numeric_limits<float>::quiet_NaN())),
       [](const AllMsg &m) { EXPECT_EQ(m.f64, 7.0); }},
      {one("f64", item<int32_t>(Type::Int, INT32_MIN)), [](const AllMsg &m) { EXPECT_EQ(m.f64, 7.0); }},
      {one("ts", item<int64_t>(Type::Timestamp, 1)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), Epoch + 1); }},
      {one("ts", item<int64_t>(Type::Timestamp, INT64_MIN)), // 0Np
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), 7); }},
      {one("ts", item<double>(Type::Datetime, 31.0 / 86'400'000)), // 31 ms: 30999999.999999996 ns, rounded
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), Epoch + 31'000'000); }},
      {one("ts", item<int64_t>(Type::Timestamp, -Epoch - 1)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), -1); }},
      {one("ts", item<int32_t>(Type::Date, 1)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), Epoch + Day); }},
      {one("ts", item<int32_t>(Type::Date, -10'958)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), -Day); }},
      {one("ts", item<double>(Type::Datetime, 0.5)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), Epoch + Day / 2); }},
      {one("ts", item<int64_t>(Type::Timestamp, INT64_MAX)), nullptr},             // 0Wp
      {one("ts", item<int64_t>(Type::Timestamp, INT64_MAX - Epoch + 1)), nullptr}, // the first past the range
      {one("ts", item<int64_t>(Type::Timestamp, INT64_MAX - Epoch)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), INT64_MAX); }},
      {one("ts", item<int32_t>(Type::Date, INT32_MAX)), nullptr},
      {one("ts", item<int32_t>(Type::Date, 106'751 - 10'957)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), 106'751 * Day); }},
      {one("ts", item<int32_t>(Type::Date, 106'752 - 10'957)), nullptr},
      {one("ts", item<int32_t>(Type::Date, -106'751 - 10'957)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), -106'751 * Day); }},
      {one("ts", item<int32_t>(Type::Date, -106'752 - 10'957)), nullptr},
      {one("ts", item<double>(Type::Datetime, 1e9)), nullptr},
      {one("ts", item<int32_t>(Type::Date, INT32_MIN)),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), 7); }},
      {one("ts", item<double>(Type::Datetime, std::numeric_limits<double>::quiet_NaN())),
       [](const AllMsg &m) { EXPECT_EQ(m.ts.time_since_epoch().count(), 7); }},
      {one("dur", item<int64_t>(Type::Timespan, 5)), [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), 5); }},
      {one("dur", item<int64_t>(Type::Timespan, INT64_MIN)), [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), 7); }},
      {one("dur", item<int32_t>(Type::Time, -2)), [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), -2'000'000); }},
      {one("dur", item<int32_t>(Type::Second, 3)), [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), 3'000'000'000); }},
      {one("dur", item<int32_t>(Type::Minute, 4)), [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), 240'000'000'000); }},
      {one("dur", item<int32_t>(Type::Minute, 153'722'867)),
       [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), 153'722'867 * 60'000'000'000); }},
      {one("dur", item<int32_t>(Type::Minute, 153'722'868)), nullptr},
      {one("dur", item<int32_t>(Type::Minute, -153'722'868)), nullptr},
      {one("dur", item<int32_t>(Type::Second, INT32_MIN)), [](const AllMsg &m) { EXPECT_EQ(m.dur.count(), 7); }},
      {one("text", syms({"abc"})), [](const AllMsg &m) { EXPECT_STREQ(m.text, "abc"); }},
      {one("text", strings({"hello!"})), [](const AllMsg &m) { EXPECT_STREQ(m.text, "hello!"); }},
      {one("text", [](kdb::Writer &w) { w.chars("x"); }), [](const AllMsg &m) { EXPECT_STREQ(m.text, "x"); }},
      {one("text", [](kdb::Writer &w) { w.chars(" "); }), [](const AllMsg &m) { EXPECT_STREQ(m.text, "dflt"); }},
      {one("text",
           [](kdb::Writer &w) {
             w.list(1);
             w.atom(Type::Char, 'y');
           }),
       [](const AllMsg &m) { EXPECT_STREQ(m.text, "y"); }},
      {one("text",
           [](kdb::Writer &w) {
             w.list(1);
             w.atom(Type::Char, ' ');
           }),
       [](const AllMsg &m) { EXPECT_STREQ(m.text, "dflt"); }},
      {one("text", syms({"toolong"})), nullptr},
      {one("text", strings({"toolong"})), nullptr},
      {one("text", syms({""})), [](const AllMsg &m) { EXPECT_STREQ(m.text, "dflt"); }},
      {one("text", strings({""})), [](const AllMsg &m) { EXPECT_STREQ(m.text, "dflt"); }},
      {one("venue", syms({"A"})), [a](const AllMsg &m) { EXPECT_EQ(m.venue.id, a); }},
      {one("venue", syms({""})), [](const AllMsg &m) { EXPECT_EQ(m.venue.id, UndefinedSymbol); }},
      {one("venue", syms({"Z"})), nullptr}, // not in the table: not added
      {one("i64", syms({"x"})), nullptr},   // a column that the field can't take
      {one("text", list({longs({1})})), nullptr},
  };
  // Two rows: each column goes on from where the row before ended
  const auto both = [](const char *first, const char *second) {
    return std::vector<Check>{[first](const AllMsg &m) { EXPECT_STREQ(m.text, first); },
                              [second](const AllMsg &m) { EXPECT_STREQ(m.text, second); }};
  };
  const SymbolId b = f.symbol("B");
  const std::vector<std::pair<std::string, std::vector<Check>>> pairs = {
      {one("text", syms({"a", "bc"})), both("a", "bc")},
      {one("text", strings({"de", "f"})), both("de", "f")},
      {one("text", [](kdb::Writer &w) { w.chars("gh"); }), both("g", "h")},
      {one("text",
           [](kdb::Writer &w) {
             w.list(2);
             w.atom(Type::Char, 'i');
             w.chars("jk");
           }),
       both("i", "jk")},
      {one("venue", syms({"A", "B"})),
       {[a](const AllMsg &m) { EXPECT_EQ(m.venue.id, a); }, [b](const AllMsg &m) { EXPECT_EQ(m.venue.id, b); }}},
  };
  for (const auto &[bytes, check] : cases) {
    tp.send(bytes);
  }
  for (const auto &[bytes, checks] : pairs) {
    tp.send(bytes);
  }
  const auto drops =
      size_t(std::ranges::count_if(cases, [](const std::pair<std::string, Check> &c) { return !c.second; }));
  const size_t rows = cases.size() + 2 * pairs.size();
  ASSERT_TRUE(waitFor([&] { return f.subscriber->received() + f.subscriber->dropped() == rows; }))
      << f.subscriber->received() << " " << f.subscriber->dropped();
  EXPECT_EQ(f.subscriber->dropped(), drops);
  const std::vector<AllMsg> got = f.alls->messages();
  ASSERT_EQ(got.size(), rows - drops);
  size_t i = 0;
  for (size_t c = 0; c < cases.size(); ++c) {
    if (cases[c].second) {
      SCOPED_TRACE("case " + std::to_string(c));
      cases[c].second(got[i++]);
    }
  }
  for (size_t c = 0; c < pairs.size(); ++c) {
    SCOPED_TRACE("pair " + std::to_string(c));
    pairs[c].second[0](got[i++]);
    pairs[c].second[1](got[i++]);
  }
  EXPECT_EQ(f.engine.getSymbolTable<MainSymbol>().find(MainSymbol::of("Z")), UndefinedSymbol);
  // A symbol not found is looked up again, even the last one looked up: here added since
  tp.send(one("venue", syms({"Z"})));
  ASSERT_TRUE(waitFor([&] { return f.subscriber->dropped() == drops + 1; }));
  const SymbolId z = f.symbol("Z");
  tp.send(one("venue", syms({"Z"})));
  ASSERT_TRUE(waitFor([&] { return f.alls->count() == got.size() + 1; }));
  EXPECT_EQ(f.alls->messages().back().venue.id, z);
  // A general list of strings of each kind, then an item that isn't one: its update is dropped, all 4 rows
  tp.send(one("text", [](kdb::Writer &w) {
    w.list(4);
    w.chars("ab");
    w.atom(Type::Char, 'c');
    w.chars("");
    w.atom(Type::Long, int64_t(1));
  }));
  ASSERT_TRUE(waitFor([&] { return f.subscriber->dropped() == drops + 1 + 4; })) << f.subscriber->dropped();
  EXPECT_EQ(f.alls->count(), got.size() + 1);
}

// The names of the symbols: up to the size of the name field (MainSymbol: 64), added while the table has room
TEST(KdbSubscriber, SymbolNames) {
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig);
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  const std::string longest(64, 'L');
  tp.send(update("trade", trades({longest, longest + "L"}, {1, 2}, {"A", "A"})));
  ASSERT_TRUE(waitFor([&] { return f.subscriber->received() + f.subscriber->dropped() == 2; }));
  EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{longest}));
  EXPECT_EQ(f.subscriber->dropped(), 1u);
  std::vector<std::string> many;
  std::vector<int64_t> prices;
  for (int i = 0; i < 20; ++i) { // more than the room of the table, 16
    many.push_back("M" + std::to_string(i));
    prices.push_back(i);
  }
  tp.send(update("trade", trades(many, prices, std::vector<std::string>(many.size(), "A"))));
  ASSERT_TRUE(waitFor([&] { return f.subscriber->received() + f.subscriber->dropped() == 22; }));
  EXPECT_GT(f.subscriber->dropped(), 1u);
  EXPECT_EQ(f.subscriber->received(), f.engine.findSymbolStore(MainSymbol::SYM_ID)->size() - 4); // A B N1 N2 before
  tp.send(update("trade", trades({"A"}, {3}, {"A"})));
  ASSERT_TRUE(
      waitFor([&] { return f.trades->count() == f.subscriber->received() && f.trades->messages().back().price == 3; }));
}

// unknownSymbols: add (the default) adds the symbol of a row that the table doesn't have; ignore drops the row, counted
// apart from the other drops, and fail fails the engine at the first. A name too long for the table is a drop in each.
// A row counts once, for the first of its columns that doesn't fit.
TEST(KdbSubscriber, UnknownSymbols) {
  const std::string tooLong(65, 'L');
  for (const char *mode : {"add", "ignore", "fail"}) {
    SCOPED_TRACE(mode);
    const bool add = mode == std::string_view("add");
    FakeTp tp({{"trade", TradeSchema}});
    tp.answer("trade", table({{"sym", syms({"X", "A"})}, {"price", longs({1, 2})}}));
    Fixture f(tp, std::string("unknownSymbols: ") + mode + ", " + TradesConfig);
    ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
    tp.send(update("trade", trades({"Y", "B", tooLong, "X", "N1"}, {3, 4, 5, 6, 7}, {"A", "A", "Z", "A", "A"})));
    tp.send(update("trade", table({{"sym", syms({"Y", "A"})}, {"note", strings({"too long!", "ok"})}})));
    ASSERT_TRUE(waitFor(
        [&] { return f.subscriber->received() + f.subscriber->dropped() + f.subscriber->unknownSymbols() == 9; }));
    const SymbolTable<MainSymbol> main = f.engine.getSymbolTable<MainSymbol>();
    if (add) {
      EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{"X", "A", "Y", "B", "X", "N1", "A"}));
      EXPECT_NE(main.find(MainSymbol::of("Y")), UndefinedSymbol);
    } else {
      EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{"A", "B", "N1", "A"}));
      EXPECT_EQ(main.find(MainSymbol::of("X")), UndefinedSymbol);
      EXPECT_EQ(main.find(MainSymbol::of("Y")), UndefinedSymbol);
      EXPECT_EQ(main.size(), 4u) << "A, B, N1 and N2 of the config";
    }
    EXPECT_EQ(f.subscriber->unknownSymbols(), add ? 0u : 4u)
        << "X of the snapshot, Y and X, then Y (its note too long)";
    EXPECT_EQ(f.subscriber->dropped(), add ? 2u : 1u) << "the name too long (its venue unknown), and with add Y's note";
    if (mode == std::string_view("fail")) {
      EXPECT_EQ(f.engine.failure(),
                "node fromQ: a row of trade names the symbol main X, which our table doesn't have (unknownSymbols: "
                "fail)");
    } else {
      EXPECT_EQ(f.engine.failure(), "");
    }
  }
  FakeTp tp({{"trade", TradeSchema}});
  EXPECT_TRUE(contains(errorOf([&] { Fixture f(tp, "unknownSymbols: maybe, " + TradesConfig); }),
                       "unknownSymbols: add (the default), ignore or fail"));
}

// unknownSymbols, at a SymbolIdOf, whose symbol is never added: with add, its row is dropped; with ignore, counted
// apart; with fail, it fails the engine
TEST(KdbSubscriber, UnknownSymbolOfAField) {
  for (const char *mode : {"add", "ignore", "fail"}) {
    SCOPED_TRACE(mode);
    const bool add = mode == std::string_view("add");
    FakeTp tp({{"trade", TradeSchema}});
    Fixture f(tp, std::string("unknownSymbols: ") + mode + ", " + TradesConfig);
    ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
    tp.send(update("trade", trades({"A", "B", "A"}, {1, 2, 3}, {"N1", "Z", ""})));
    ASSERT_TRUE(waitFor(
        [&] { return f.subscriber->received() + f.subscriber->dropped() + f.subscriber->unknownSymbols() == 3; }));
    const std::vector<TradeMsg> got = f.trades->messages();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].venue.id, f.symbol("N1"));
    EXPECT_EQ(got[1].venue.id, UndefinedSymbol); // the empty symbol
    EXPECT_EQ(f.subscriber->dropped(), add ? 1u : 0u);
    EXPECT_EQ(f.subscriber->unknownSymbols(), add ? 0u : 1u);
    EXPECT_EQ(f.engine.getSymbolTable<MainSymbol>().find(MainSymbol::of("Z")), UndefinedSymbol);
    EXPECT_EQ(f.engine.failure(), mode == std::string_view("fail")
                                      ? "node fromQ: a row of trade names the symbol main Z, which our table doesn't "
                                        "have (unknownSymbols: fail)"
                                      : "");
  }
}

// The rows of an update go column by column in chunks of 1024: they come in order, a dropped one doesn't stop the
// others. A compressed message is expanded first.
TEST(KdbSubscriber, ManyRows) {
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig);
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  constexpr int64_t Rows = 5000;
  std::vector<std::string> sym, venue;
  std::vector<int64_t> price;
  for (int64_t i = 0; i < Rows; ++i) {
    sym.emplace_back(i % 2 == 0 ? "A" : "B");
    venue.emplace_back(i == 2500 ? "Z" : "A"); // dropped
    price.push_back(i);
  }
  const std::string plain = update("trade", trades(sym, price, venue));
  std::string packed;
  ASSERT_TRUE(kdb::compress({reinterpret_cast<const std::byte *>(plain.data()), plain.size()}, packed));
  tp.send(plain);
  tp.send(packed);
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 2 * (Rows - 1); })) << f.trades->count();
  const std::vector<TradeMsg> got = f.trades->messages();
  const std::vector<std::string> symbols = f.trades->symbols();
  size_t at = 0;
  for (int k = 0; k < 2; ++k) {
    for (int64_t i = 0; i < Rows; ++i) {
      if (i == 2500) {
        continue;
      }
      ASSERT_EQ(got[at].price, i) << at;
      ASSERT_EQ(symbols[at], i % 2 == 0 ? "A" : "B") << at;
      ++at;
    }
  }
  EXPECT_EQ(f.subscriber->dropped(), 2u);
}

// An update may be a list of the columns of the answer, in their order; one of another count is dropped, one of atoms
// or of columns of other lengths too
TEST(KdbSubscriber, Lists) {
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig);
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  const std::vector<Write> columns = {vec(Type::Timespan, std::vector<int64_t>{1, 2}),
                                      syms({"A", "B"}),
                                      longs({5, 6}),
                                      floats({1, 2}),
                                      vec(Type::Int, std::vector<int32_t>{1, 2}),
                                      vec(Type::Boolean, std::vector<uint8_t>{0, 1}),
                                      strings({"a", "b"}),
                                      vec(Type::Timestamp, std::vector<int64_t>{0, 0}),
                                      syms({"A", "B"})};
  tp.send(update("trade", list(columns)));
  tp.send(update("trade", list({columns[0], columns[1], longs({11, 12})}))); // 3 columns of 9
  std::vector<Write> longer = columns;
  longer[2] = longs({13, 14, 15});
  tp.send(update("trade", list(longer))); // columns of 2 and 3 rows
  const std::vector<Write> atoms = {[](kdb::Writer &w) { w.atom(Type::Timespan, int64_t(1)); },
                                    symbol("A"),
                                    [](kdb::Writer &w) { w.atom(Type::Long, int64_t(8)); },
                                    [](kdb::Writer &w) { w.atom(Type::Float, 1.0); },
                                    [](kdb::Writer &w) { w.atom(Type::Int, int32_t(1)); },
                                    [](kdb::Writer &w) { w.atom(Type::Boolean, uint8_t(1)); },
                                    [](kdb::Writer &w) { w.atom(Type::Char, 'c'); },
                                    [](kdb::Writer &w) { w.atom(Type::Timestamp, int64_t(0)); },
                                    symbol("A")};
  tp.send(update("trade", list(atoms))); // a row of atoms: not columns
  tp.send(update("trade", list(columns)));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 4; }));
  const std::vector<TradeMsg> got = f.trades->messages();
  EXPECT_EQ(got[1].price, 6);
  EXPECT_TRUE(got[1].buy);
  EXPECT_EQ(got[2].price, 5);
  EXPECT_EQ(got[3].price, 6);
  EXPECT_EQ(f.subscriber->dropped(), 5u); // the rows of their first column: 2, 2, 1
}

// Columns go by their names: in another order, with others, renamed by the config; an update without a column that the
// config names is dropped
TEST(KdbSubscriber, ColumnsByName) {
  Columns schema = TradeSchema;
  schema[3].first = "quantity";
  schema[1].first = "ticker";
  FakeTp tp({{"trade", schema}});
  Fixture f(tp, "tables: { trade: { message: Trades, type: kdbsubtest.Trade, symbol: ticker, columns: { qty: "
                "quantity } } }");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  tp.send(update(
      "trade",
      table({{"extra", longs({9})}, {"quantity", floats({2.5})}, {"price", longs({4})}, {"ticker", syms({"B"})}})));
  tp.send(update("trade", table({{"price", longs({5})}, {"ticker", syms({"B"})}}))); // no quantity
  tp.send(update("trade", table({{"quantity", floats({3.5})}, {"ticker", syms({"A"})}})));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 2; }));
  const std::vector<TradeMsg> got = f.trades->messages();
  EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{"B", "A"}));
  EXPECT_EQ(got[0].qty, 2.5);
  EXPECT_EQ(got[0].price, 4);
  EXPECT_EQ(got[1].qty, 3.5);
  EXPECT_EQ(got[1].price, 0);
  EXPECT_EQ(f.subscriber->dropped(), 1u);
}

// The rows of a table of symbols, into a symbol table by a SymbolSubscriber: the column name fills the name of the
// symbol's parent (h.name), as PgSubscriber's
TEST(KdbSubscriber, RowsOfSymbols) {
  FakeTp tp({{"flows", {{"name", empty(Type::Symbol)}, {"maxQty", empty(Type::Long)}}}});
  Fixture f(tp, "tables: { flows: { message: Flows, type: kdbsubtest.Flow } }", "libuv",
            "  - { name: flows, type: SymbolSubscriber, params: { symbols: kdbsubtest.Flow, message: Flows } }\n",
            "  - { type: kdbsubtest.Flow, capacity: 8 }\n");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  tp.send(update("flows", table({{"name", syms({"F1", "F2"})}, {"maxQty", longs({500, 300})}})));
  auto &subscriber = f.node<SymbolSubscriberNode>("flows");
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 2; })) << subscriber.received();
  SymbolTable<FlowSym> flows = f.engine.getSymbolTable<FlowSym>();
  const auto maxQty = [&](const char *name) {
    const SymbolId id = flows.find(FlowSym{.h = MainSymbol::of(name)});
    return id == UndefinedSymbol ? -1 : flows.at(id).maxQty;
  };
  EXPECT_EQ(maxQty("F1"), 500);
  EXPECT_EQ(maxQty("F2"), 300);
}

// The function of the config, with the symbols of a table; a table without the column of the symbols' names publishes
// its rows about no symbol
TEST(KdbSubscriber, Function) {
  Columns schema = TradeSchema;
  schema.erase(schema.begin() + 1); // no sym
  FakeTp tp({{"trade", schema}});
  Fixture f(tp, "function: .my.sub, tables: { trade: { message: Trades, type: kdbsubtest.Trade, syms: [A, B] } }");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  EXPECT_EQ(tp.calls(), (std::vector<std::string>{".my.sub trade `A`B", ".my.sub trade `A`B"}));
  tp.send(update("trade", table({{"price", longs({1})}})));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 1; }));
  EXPECT_EQ(f.trades->symbols(), (std::vector<std::string>{"-"}));
}

// What isn't an update of a table subscribed to is counted: .u.end, another table, another shape; a sync call of q is
// answered with an error, or q would wait
TEST(KdbSubscriber, Ignored) {
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig);
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  tp.send(message(kdb::MessageType::Async, list({symbol(".u.end"), item<int32_t>(Type::Date, 9862)})));
  tp.send(update("quote", trades({"A"}, {1}, {"A"})));
  tp.send(message(kdb::MessageType::Async, list({symbol("upd"), longs({1}), trades({"A"}, {1}, {"A"})})));
  tp.send(message(kdb::MessageType::Async,
                  list({symbol("upd"), symbol("trade"), trades({"A"}, {1}, {"A"}), symbol("extra")})));
  tp.send(message(kdb::MessageType::Sync, symbol("hello")));
  tp.send(message(kdb::MessageType::Response, symbol("late")));
  tp.send(update("trade", trades({"A"}, {2}, {"A"})));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 1; }));
  EXPECT_EQ(f.trades->messages()[0].price, 2);
  EXPECT_EQ(f.subscriber->ignored(), 6u);
  ASSERT_TRUE(waitFor([&] { return tp.responses().size() == 1; }));
  EXPECT_EQ(tp.responses()[0], "'nodenative: a subscriber takes no sync call");
}

// A lost connection: the node connects again and subscribes again. A table that changed so that the record can't take
// its columns gets nothing until a later connection finds them again.
TEST(KdbSubscriber, Reconnects) {
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig);
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  // A connection is made again when the answers count it: disconnections() comes first, streaming() after
  const auto again = [&](uint64_t connections) {
    return waitFor([&] { return f.subscriber->answers() == connections && f.subscriber->streaming(); });
  };
  tp.drop();
  ASSERT_TRUE(again(2));
  EXPECT_EQ(f.subscriber->disconnections(), 1u);
  EXPECT_EQ(tp.calls().size(), 3u);
  EXPECT_EQ(tp.logins(), 3u);
  tp.send(update("trade", trades({"A"}, {1}, {"A"})));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 1; }));
  Columns changed = TradeSchema;
  changed[2].second = empty(Type::Symbol); // price
  tp.answer("trade", list({symbol("trade"), table(changed)}));
  tp.drop();
  ASSERT_TRUE(again(3));
  tp.send(update("trade", trades({"A"}, {2}, {"A"})));
  ASSERT_TRUE(waitFor([&] { return f.subscriber->ignored() == 1; }));
  tp.answer("trade", list({symbol("trade"), table(TradeSchema)}));
  tp.drop();
  ASSERT_TRUE(again(4));
  tp.send(update("trade", trades({"A"}, {3}, {"A"})));
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 2; }));
  EXPECT_EQ(f.trades->messages()[1].price, 3);
  EXPECT_EQ(f.subscriber->disconnections(), 3u);
}

// An answer that doesn't come in time: at the start it fails it, later the connection is lost and made again
TEST(KdbSubscriber, Timeouts) {
  {
    FakeTp tp({{"trade", TradeSchema}});
    tp.muteCalls(true);
    EXPECT_TRUE(
        contains(errorOf([&] { Fixture f(tp, TradesConfig + ", timeout: 100ms"); }), "no response after 100 ms"));
  }
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig + ", timeout: 100ms");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  tp.muteCalls(true);
  tp.drop();
  ASSERT_TRUE(waitFor([&] { return f.subscriber->disconnections() >= 2; })); // lost, then no answer
  EXPECT_FALSE(f.subscriber->streaming());
  tp.muteCalls(false);
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
}

// q's login: user:password. q closes the connection of another one.
TEST(KdbSubscriber, Login) {
  FakeTp tp({{"trade", TradeSchema}}, "engine:secret");
  EXPECT_TRUE(contains(errorOf([&] { Fixture f(tp, TradesConfig + ", user: engine, password: wrong"); }),
                       "q closed the connection at the login: a wrong user or password?"));
  Fixture f(tp, TradesConfig + ", user: engine, password: secret");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
}

TEST(KdbSubscriber, StartErrors) {
  const auto startError = [](const Columns &schema, const std::string &params = TradesConfig,
                             const Write &answer = nullptr) {
    FakeTp tp({{"trade", schema}});
    if (answer) {
      tp.answer("trade", answer);
    }
    return errorOf([&] { Fixture f(tp, params); });
  };
  const std::string unknown = startError(TradeSchema, "tables: { quote: { message: Trades, type: kdbsubtest.Trade } }");
  EXPECT_TRUE(contains(unknown, "test.yaml:"));
  EXPECT_TRUE(contains(unknown, "table quote of q at 127.0.0.1:"));
  EXPECT_TRUE(contains(unknown, ": 'quote"));
  Columns price = TradeSchema;
  price[2].second = empty(Type::Symbol);
  EXPECT_TRUE(contains(startError(price), "the column price (symbol (s)) can't fill the field price (int64_t)"));
  Columns sym = TradeSchema;
  sym[1].second = empty(Type::Long);
  EXPECT_TRUE(contains(startError(sym), "the column sym (long (j)) can't fill the names of the symbols: symbol (s)"));
  Columns guid = TradeSchema;
  guid[2].second = empty(Type::Guid);
  EXPECT_TRUE(contains(startError(guid), "the column price (guid (g)) can't fill the field price (int64_t)"));
  EXPECT_TRUE(contains(
      startError(TradeSchema, "tables: { trade: { message: Trades, type: kdbsubtest.Trade, columns: { qty: q } } }"),
      "no column q"));
  EXPECT_TRUE(
      contains(startError(TradeSchema, "tables: { trade: { message: Trades, type: kdbsubtest.Trade, symbol: s } }"),
               "no column s"));
  EXPECT_TRUE(contains(startError(TradeSchema, TradesConfig, symbol("trade")), "rows that aren't a table"));
  EXPECT_TRUE(
      contains(startError(TradeSchema, TradesConfig, list({symbol("trade"), longs({1})})), "rows that aren't a table"));
  std::string closed; // a port that nothing listens to
  {
    const netio::Socket listener = netio::tcpListen(netio::resolve("127.0.0.1:0"));
    closed = "127.0.0.1:" + std::to_string(netio::portOf(listener.localAddress()));
  }
  EXPECT_TRUE(contains(errorOf([&] { Fixture f(closed, TradesConfig); }), "kdb+ " + closed + ": "));
  // The config
  const auto configError = [&](const std::string &params) { return errorOf([&] { Fixture f(closed, params); }); };
  EXPECT_TRUE(contains(configError(""), "tables: a map of q's tables to {message, type, symbol, columns, syms}"));
  EXPECT_TRUE(contains(configError("tables: [trade]"), "tables: a map"));
  EXPECT_TRUE(contains(configError("tables: { trade: 1 }"), "tables: trade: {message, type, symbol, columns, syms}"));
  EXPECT_TRUE(contains(configError("tables: { '1t': { message: Trades, type: kdbsubtest.Trade } }"),
                       "tables: 1t: the name of a table of q"));
  EXPECT_TRUE(contains(configError("tables: { trade: { message: Trades, type: kdbsubtest.Trade, mode: latest } }"),
                       "tables: trade: unknown key mode"));
  EXPECT_TRUE(contains(configError("tables: { trade: { message: Trades, type: Nope } }"), "unknown message type Nope"));
  EXPECT_TRUE(contains(configError("tables: { trade: { type: kdbsubtest.Trade } }"), "message"));
  EXPECT_TRUE(contains(configError("tables: { trade: { message: Trades, type: kdbsubtest.Trade, syms: A } }"),
                       "syms: a list of the symbols to subscribe to"));
  EXPECT_TRUE(contains(configError(TradesConfig + ", function: '{x}'"), "function: the name of a function of q"));
  EXPECT_TRUE(contains(configError(TradesConfig + ", password: x"), "password: with a user"));
  EXPECT_TRUE(contains(configError(TradesConfig + ", symbols: nope"), "unknown symbol type nope"));
  EXPECT_TRUE(contains(configError(TradesConfig + ", receiveBuffer: -1"), "an integer from 0 to 2147483647, found -1"));
  EXPECT_TRUE(contains(configError(TradesConfig + ", other: 1"), "other"));
  EXPECT_TRUE(contains(errorOf([&] {
                         Engine engine;
                         engine.configure(parseYaml("nodes:\n  - { name: fromQ, type: KdbSubscriber, params: { "
                                                    "address: '" +
                                                        closed + "', " + TradesConfig + " } }\n",
                                                    "test.yaml"));
                       }),
                       "give the node a thread"));
}

// A small receive buffer, as a param
TEST(KdbSubscriber, ReceiveBuffer) {
  FakeTp tp({{"trade", TradeSchema}});
  Fixture f(tp, TradesConfig + ", receiveBuffer: 8192");
  ASSERT_TRUE(waitFor([&] { return f.subscriber->streaming(); }));
  std::vector<std::string> sym(20'000, "A");
  std::vector<int64_t> price(20'000, 1);
  tp.send(update("trade", trades(sym, price, sym))); // more than the buffer: read in pieces
  ASSERT_TRUE(waitFor([&] { return f.trades->count() == 20'000; }));
}
