// KdbPublisher: the messages of a ring node into the tables of a q process, here a fake one on a thread of the test
// that speaks q's IPC: its login, meta, and the async calls it gets

#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/Loop.hpp>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/EngineThread.hpp>
#include <native/engine/KdbNodes.hpp>

#include "../../src/engine/KdbIpc.hpp"
#include "../../src/engine/NetIo.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace kdbtest {

struct TradeMsg {
  NN_MSG("kdbtest.Trade", 1)
  uint64_t id;
  int64_t price;
  double qty;
  bool buy;
  char note[15];
  NanoTimestamp stamp;
  NanoDuration age;
  int32_t size;
  NN_FIELDS(TradeMsg, id, price, qty, buy, note, stamp, age, size)
};

/// A quote of a venue: a time for a ThrottleDisruptor, a symbol of the table main
struct TickMsg {
  NN_MSG("kdbtest.Tick", 1)
  NanoTimestamp time;
  double bid;
  SymbolIdOf<MainSymbol> venue;
  NN_FIELDS(TickMsg, time, bid, venue)
};

struct Leg {
  int64_t qty;
  NN_FIELDS(Leg, qty)
};

/// An array of legs, compacted in the ring
struct BasketMsg {
  NN_VMSG("kdbtest.Basket", 1, (Leg, legs))
  uint64_t id;
  NN_FIELDS(BasketMsg, id)
};

/// A field of each type that the node writes itself into the column of its natural type
struct EdgeMsg {
  NN_MSG("kdbtest.Edge", 1)
  int64_t l;
  uint64_t u;
  int32_t i;
  double f;
  float e;
  bool b;
  uint16_t w; // through cell(): followed by the texts
  char chars[4];
  char name[4];
  NanoTimestamp p;
  NanoDuration n;
  Leg leg; // at the offset of the struct plus its own
  NN_FIELDS(EdgeMsg, l, u, i, f, e, b, w, chars, name, p, n, leg)
};

/// A column per value: a row of 2400 bytes
struct WideMsg {
  NN_MSG("kdbtest.Wide", 1)
  int64_t values[300];
  NN_FIELDS(WideMsg, values)
};

} // namespace kdbtest

NN_REGISTER_MSG(kdbtest::TradeMsg)
NN_REGISTER_MSG(kdbtest::TickMsg)
NN_REGISTER_MSG(kdbtest::WideMsg)
NN_REGISTER_MSG(kdbtest::EdgeMsg)
NN_REGISTER_MSG(kdbtest::BasketMsg)

namespace {

using kdbtest::TickMsg;
using kdbtest::TradeMsg;
namespace netio = native::engine::netio;

/// Publishes Trades, Positions, Quotes and Ticks from the test's thread
class KdbTradeSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _trades = registerMsg<TradeMsg, MainSymbol>("Trades");
    _positions = registerMsg<TradeMsg, MainSymbol>("Positions");
    _quotes = registerMsg<TradeMsg, MainSymbol>("Quotes");
    _ticks = registerMsg<TickMsg, MainSymbol>("Ticks");
    _baskets = registerMsg<kdbtest::BasketMsg, MainSymbol>("Baskets", std::array<uint32_t, 1>{8});
    _edges = registerMsg<kdbtest::EdgeMsg, MainSymbol>("Edges");
    _narrow = registerMsg<kdbtest::EdgeMsg, MainSymbol>("Narrow");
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
  void quote(const char *name, const TradeMsg &msg) {
    EXPECT_EQ(_quotes.publish(symbol(name), msg), PublishResult::Ok);
  }
  PublishResult tick(const char *name, const TickMsg &msg) { return _ticks.publish(symbol(name), msg); }
  void basket(const char *name, uint64_t id, const std::vector<int64_t> &qtys) {
    MsgBuffer<kdbtest::BasketMsg> msg(8);
    msg->id = id;
    for (const int64_t qty : qtys) {
      msg->legs().push()->qty = qty;
    }
    EXPECT_EQ(_baskets.publish(symbol(name), *msg), PublishResult::Ok);
  }
  void edge(const char *name, const kdbtest::EdgeMsg &msg) {
    EXPECT_EQ(_edges.publish(symbol(name), msg), PublishResult::Ok);
  }
  void narrow(const char *name, const kdbtest::EdgeMsg &msg) {
    EXPECT_EQ(_narrow.publish(symbol(name), msg), PublishResult::Ok);
  }

private:
  Publisher _trades, _positions, _quotes, _ticks, _baskets, _edges, _narrow;
};
NN_REGISTER_NODE(KdbTradeSource)

/// Publishes Wide
class KdbWideSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _wide = registerMsg<kdbtest::WideMsg, MainSymbol>("Wide"); }

private:
  Publisher _wide;
};
NN_REGISTER_NODE(KdbWideSource)

TradeMsg trade(uint64_t id) {
  TradeMsg msg{};
  msg.id = id;
  msg.price = -int64_t(id) * 100;
  msg.qty = 1.5 * double(id);
  msg.buy = id % 2 == 1;
  std::snprintf(msg.note, sizeof(msg.note), "it's #%llu", static_cast<unsigned long long>(id));
  msg.stamp = NanoTimestamp(NanoDuration(1'766'224'800'123'456'001 + int64_t(id) * 1'000)); // 2025-12-20T10:00:00
  msg.age = NanoDuration(-1'500'000 * int64_t(id));
  msg.size = int32_t(id * 10);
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

/// An object as text: atoms and lists as q shows them, vectors as their type and items, "j[1 2 0N]"
std::string show(const kdb::Object &object) {
  using kdb::Type;
  std::string text;
  const auto number = [](double value) {
    if (std::isnan(value)) {
      return std::string("0n");
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.15g", value);
    return std::string(buffer);
  };
  switch (object.type()) {
  case Type::List:
    for (const kdb::Object &each : object.objects()) {
      text += (text.empty() ? "(" : ";") + show(each);
    }
    return text + ")";
  case Type::Char:
    return "\"" + std::string(object.text()) + "\"";
  case Type::Symbol:
    if (object.isAtom()) {
      return "`" + std::string(object.text());
    }
    for (const std::string_view each : object.symbols()) {
      text += "`" + std::string(each);
    }
    return text;
  case Type::Table:
    return "+" + show(object.keys()) + "!" + show(object.values());
  default:
    break;
  }
  const auto items = [&](char code, auto item) {
    text = std::string(1, code) + "[";
    for (uint32_t i = 0; i < object.size(); ++i) {
      text += (i == 0 ? "" : " ") + item(i);
    }
    return text + "]";
  };
  const auto integer = [&]<class T>(T, char code) {
    return items(code, [&](uint32_t i) {
      const T value = object.at<T>(i);
      return value == std::numeric_limits<T>::min() && code != 'x' && code != 'b' ? std::string("0N")
                                                                                  : std::to_string(int64_t(value));
    });
  };
  switch (object.type()) {
  case Type::Boolean:
    return integer(uint8_t(), 'b');
  case Type::Byte:
    return integer(uint8_t(), 'x');
  case Type::Short:
    return integer(int16_t(), 'h');
  case Type::Int:
    return integer(int32_t(), 'i');
  case Type::Long:
    return integer(int64_t(), 'j');
  case Type::Timestamp:
    return integer(int64_t(), 'p');
  case Type::Date:
    return integer(int32_t(), 'd');
  case Type::Timespan:
    return integer(int64_t(), 'n');
  case Type::Time:
    return integer(int32_t(), 't');
  case Type::Real:
    return items('e', [&](uint32_t i) { return number(object.at<float>(i)); });
  case Type::Float:
    return items('f', [&](uint32_t i) { return number(object.at<double>(i)); });
  case Type::Datetime:
    return items('z', [&](uint32_t i) { return number(object.at<double>(i)); });
  default:
    return "type " + std::to_string(int(object.type()));
  }
}

/// q's columns of a table, and their types in meta
using Columns = std::vector<std::pair<std::string, char>>;

/// The columns of Trades, as a tickerplant has them: its time first, without a value
const Columns TradeColumns = {{"time", 'n'}, {"sym", 's'},  {"id", 'j'},    {"price", 'j'}, {"qty", 'f'},
                              {"buy", 'b'},  {"note", 'C'}, {"stamp", 'p'}, {"age", 'n'},   {"size", 'i'}};

/// The columns of a table of positions: those of Trades without the time (q's upsert fills none), keyed by sym
const Columns PositionColumns(TradeColumns.begin() + 1, TradeColumns.end());

/// Those of TradeColumns, some changed or removed (type 0)
Columns tradeColumns(const std::vector<std::pair<std::string, char>> &changes) {
  Columns columns = TradeColumns;
  for (const auto &[name, type] : changes) {
    for (auto &column : columns) {
      if (column.first == name) {
        column.second = type;
      }
    }
  }
  std::erase_if(columns, [](const auto &column) { return column.second == 0; });
  return columns;
}

/// What q answers to meta: a keyed table, the names of the columns c to their types t, f and a
void writeMeta(kdb::Writer &writer, const Columns &columns) {
  writer.dict();
  writer.table();
  writer.symbols(1);
  writer.symbolItem("c");
  writer.list(1);
  writer.symbols(uint32_t(columns.size()));
  std::string types;
  for (const auto &[name, type] : columns) {
    writer.symbolItem(name);
    types += type;
  }
  writer.table();
  writer.symbols(3);
  writer.symbolItem("t");
  writer.symbolItem("f");
  writer.symbolItem("a");
  writer.list(3);
  writer.chars(types);
  for (int k = 0; k < 2; ++k) {
    writer.symbols(uint32_t(columns.size()));
    for (size_t i = 0; i < columns.size(); ++i) {
      writer.symbolItem("");
    }
  }
}

/// The response of q to "meta `t", or to "(keys `t;meta `t)" with the keys
std::string metaResponse(const Columns &columns, const std::vector<std::string> *keys = nullptr) {
  std::string out;
  kdb::Writer writer(out);
  writer.begin(kdb::MessageType::Response);
  if (keys != nullptr) {
    writer.list(2);
    writer.symbols(uint32_t(keys->size()));
    for (const std::string &key : *keys) {
      writer.symbolItem(key);
    }
  }
  writeMeta(writer, columns);
  writer.end();
  return out;
}

/// A q process on a port of 127.0.0.1, on a thread: it takes one connection at a time, logs it in (with a login, that
/// one only, else it closes it as q does), answers "meta `t" and "(keys `t;meta `t)" for its tables (unkeyed but for
/// setKeys()) and an error for the others, and keeps the
/// async messages it gets. Its connections have a small receive buffer: one that it doesn't read fills soon.
class FakeQ {
public:
  explicit FakeQ(std::map<std::string, Columns> tables, std::string login = {})
      : _tables(std::move(tables)), _login(std::move(login)),
        _listener(netio::tcpListen(netio::resolve("127.0.0.1:0"), {0, 4096})),
        _port(netio::portOf(_listener.localAddress())) {
    _thread = std::thread([this] { run(); });
  }
  ~FakeQ() {
    _stop = true;
    _thread.join();
  }
  std::string address() const { return "127.0.0.1:" + std::to_string(_port); }

  /// The async messages, as show() writes them
  std::vector<std::string> messages() {
    std::lock_guard lock(_mutex);
    return _messages;
  }
  /// The async messages as they came: maybe compressed
  std::vector<std::string> raw() {
    std::lock_guard lock(_mutex);
    return _raw;
  }
  /// The rows of the async messages: the items of their last column
  size_t rows() {
    std::lock_guard lock(_mutex);
    return _rows;
  }
  /// The rows of each async message
  std::vector<size_t> sizes() {
    std::lock_guard lock(_mutex);
    return _sizes;
  }
  /// The items of the second column of each async message, of type long: the IDs of the trades, in their order
  std::vector<int64_t> ids() {
    std::lock_guard lock(_mutex);
    return _ids;
  }
  /// show() of each async message: off for many messages
  void keep(bool keep) { _keep = keep; }
  size_t logins() const { return _logins.load(); }
  size_t metas() const { return _metas.load(); }
  /// Stops reading the connection, or reads it again
  void pause(bool paused) { _paused = paused; }
  /// Answers no login, or no query
  void muteLogin(bool mute) { _muteLogin = mute; }
  void muteQueries(bool mute) { _muteQueries = mute; }
  /// The queries it didn't answer
  size_t ignored() const { return _ignored.load(); }
  /// Closes the connection, without what it didn't read
  void drop() {
    _drop = true;
    waitFor([&] { return !_drop.load(); });
  }
  void setTable(const std::string &name, Columns columns) {
    std::lock_guard lock(_mutex);
    _tables[name] = std::move(columns);
  }
  void setKeys(const std::string &name, std::vector<std::string> keys) {
    std::lock_guard lock(_mutex);
    _keys[name] = std::move(keys);
  }

private:
  void run() {
    netio::Socket connection;
    std::string in;
    bool loggedIn = false;
    while (!_stop) {
      if (_drop) {
        connection.close();
        _paused = false;
        _drop = false;
      }
      if (!connection) {
        if (netio::waitReady(_listener, false, 10ms)) {
          connection = netio::tcpAccept(_listener);
          in.clear();
          loggedIn = false;
        }
        continue;
      }
      if (_paused || !netio::waitReady(connection, false, 10ms) || _paused) { // paused while it waited too
        std::this_thread::sleep_for(1ms);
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
        if (_muteLogin) {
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
        handle(connection, in.substr(0, size));
        in.erase(0, size);
      }
    }
  }

  void handle(netio::Socket &connection, const std::string &message) {
    const auto *bytes = reinterpret_cast<const std::byte *>(message.data());
    const kdb::Header header = kdb::readHeader({bytes, message.size()});
    std::string plain = message;
    if (header.compressed) {
      kdb::uncompress({bytes, message.size()}, plain, size_t(1) << 30);
    }
    const kdb::Object object = kdb::readMessage({reinterpret_cast<const std::byte *>(plain.data()), plain.size()});
    if (header.type == kdb::MessageType::Sync && _muteQueries) {
      ++_ignored;
      return;
    }
    if (header.type == kdb::MessageType::Sync) {
      const std::string query(object.text());
      const bool keyed = query.starts_with("(keys `");
      const std::string table = query.starts_with("meta `") ? query.substr(6)
                                : keyed                     ? query.substr(7, query.find(';') - 7)
                                                            : query;
      std::string response;
      {
        std::lock_guard lock(_mutex);
        if (const auto found = _tables.find(table); found != _tables.end()) {
          const std::vector<std::string> none;
          const auto keys = _keys.find(table);
          response = metaResponse(found->second, !keyed ? nullptr : keys != _keys.end() ? &keys->second : &none);
        } else {
          kdb::Writer writer(response);
          writer.begin(kdb::MessageType::Response);
          writer.error(table);
          writer.end();
        }
      }
      ++_metas;
      sendAll(connection, response);
      return;
    }
    std::lock_guard lock(_mutex);
    if (_keep) {
      _messages.push_back(show(object));
      _raw.push_back(message);
    }
    kdb::Object columns = object.objects()[2];
    if (columns.type() == kdb::Type::Table) {
      columns = columns.values();
    }
    const size_t rows = columns.objects()[columns.size() - 1].size();
    _rows += rows;
    _sizes.push_back(rows);
    if (const kdb::Object ids = columns.objects()[1]; ids.type() == kdb::Type::Long) {
      for (uint32_t i = 0; i < ids.size(); ++i) {
        _ids.push_back(ids.at<int64_t>(i));
      }
    }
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
  std::map<std::string, std::vector<std::string>> _keys;
  std::string _login;
  std::vector<std::string> _messages, _raw;
  size_t _rows = 0;
  std::vector<size_t> _sizes;
  std::vector<int64_t> _ids;
  std::atomic<bool> _keep{true};
  netio::Socket _listener;
  uint16_t _port;
  std::atomic<bool> _stop{false}, _paused{false}, _drop{false}, _muteLogin{false}, _muteQueries{false};
  std::atomic<size_t> _logins{0}, _metas{0}, _ignored{0};
  std::thread _thread;
};

/// The ring of the messages: a Disruptor that carries them all, large enough for the tests' batches
const std::string DisruptorRing =
    "{ name: ring, type: Disruptor, params: { capacity: 65536, messages: [Trades, Positions, Quotes, Ticks, Baskets, "
    "Edges, Narrow] } }";

/// An engine with the symbols A, B and C, a source on the test's thread, a ring, and a publisher on the thread kdb (and
/// kdbio, for a sendThread)
struct Fixture {
  Fixture(FakeQ &q,
          const std::string &params,
          bool start = true,
          const std::string &io = "libuv",
          const std::string &ring = DisruptorRing)
      : Fixture(q.address(), params, start, io, ring) {}
  Fixture(const std::string &address,
          const std::string &params,
          bool start = true,
          const std::string &io = "libuv",
          const std::string &ring = DisruptorRing) {
    engine.configure(parseYaml(R"(
tables:
  - { name: symbols, rows: [{ name: A }, { name: B }, { name: C }] }
symbols:
  - { type: main, capacity: 16, table: symbols }
threads:
  - { name: kdb, io: )" + io + R"( }
)" + (params.find("sendThread: kdbio") != std::string::npos ? "  - { name: kdbio, io: " + io + " }\n" : "") +
                                   R"(nodes:
  - { name: source, type: KdbTradeSource }
  - )" + ring + R"(
  - { name: toQ, type: KdbPublisher, thread: kdb, params: { ring: ring, address: ')" +
                                   address + "', reconnect: 20ms, " + params + R"( } }
)",
                               "test.yaml"));
    if (start) {
      this->start();
    }
  }
  void start() {
    engine.start();
    source = &node<KdbTradeSource>("source");
    publisher = &node<KdbPublisherNode>("toQ");
  }
  ~Fixture() { engine.stop(); }
  template <typename T> T &node(const char *name) { return dynamic_cast<T &>(*engine.findNode(name)); }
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
  /// Waits for a round of the thread of the publisher: it took what the ring had
  void sync() {
    auto done = std::make_shared<std::atomic<bool>>(false);
    publisher->engineThread()->loop()->post([done] { done->store(true); });
    while (!done->load()) {
      std::this_thread::sleep_for(100us);
    }
  }

  Engine engine;
  KdbTradeSource *source = nullptr;
  KdbPublisherNode *publisher = nullptr;
};

const std::string ThreeTrades =
    "(`.u.upd;`trades;(`A`A`;j[1 2 3];j[-100 -200 -300];f[1.5 3 4.5];b[1 0 1];(\"it's #1\";\"it's #2\";\"it's #3\");"
    "p[819540000123457001 819540000123458001 819540000123459001];n[-1500000 -3000000 -4500000];i[10 20 30]))";

testing::AssertionResult contains(const std::string &text, const std::string &part) {
  return text.find(part) != std::string::npos ? testing::AssertionSuccess()
                                              : testing::AssertionFailure() << text << " has no " << part;
}

} // namespace

// A batch of the ring is one call of .u.upd with the columns of q in their order, of their types, without the time of
// the tickerplant; a message alone is a call of its own. Both kinds of threads, with a thread that sends or without.
TEST(KdbPublisher, SendsColumns) {
  for (const char *io : {"libuv", "busy"}) {
    for (const std::string sendThread : {"", "kdbio"}) {
      SCOPED_TRACE(std::string(io) + " " + sendThread);
      FakeQ q({{"trades", TradeColumns}});
      Fixture f(q, "messages: { Trades: {} }" + (sendThread.empty() ? "" : ", sendThread: " + sendThread), true, io);
      f.batch([&] {
        for (uint64_t id = 1; id <= 3; ++id) {
          f.source->trade(id == 3 ? nullptr : "A", trade(id));
        }
      });
      ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 3; }));
      f.source->trade("C", trade(4));
      ASSERT_TRUE(waitFor([&] { return q.messages().size() == 2; }));
      EXPECT_EQ(q.messages()[0], ThreeTrades);
      EXPECT_EQ(q.messages()[1], "(`.u.upd;`trades;(`C;j[4];j[-400];f[6];b[0];(\"it's #4\");p[819540000123460001];"
                                 "n[-6000000];i[40]))");
      EXPECT_EQ(q.logins(), 1u);
      EXPECT_EQ(q.metas(), 1u);
      EXPECT_EQ(f.publisher->messages(), 2u);
      EXPECT_EQ(f.publisher->written(), 4u);
      EXPECT_EQ(f.publisher->outOfRange(), 0u);
      EXPECT_EQ(f.publisher->disconnections(), 0u);
      EXPECT_EQ(f.publisher->stalls(), 0u);
      EXPECT_EQ(f.publisher->describe(), "kdb publisher toQ: Trades -> trades; .u.upd at " + q.address() +
                                             "; ring ring, 4 x 4096 rows; thread kdb" +
                                             (sendThread.empty() ? "" : ", send thread kdbio"));
    }
  }
}

// The values go into columns of other types: an integer of fewer bytes (null when out of its range, and counted),
// reals, bytes, symbols for text and text for symbols, dates, times. A general column (' ') takes their own type, and
// symbols for text. columns renames a field; the function and the names of the tables are the config's.
TEST(KdbPublisher, OtherTypes) {
  FakeQ q({{"pos",
            {{"sym", 'C'},
             {"id", 'i'},
             {"price", 'h'},
             {"qty", 'e'},
             {"buy", 'x'},
             {"text", 's'},
             {"stamp", 'd'},
             {"age", 't'},
             {"size", 'f'}}},
           {".md.quote",
            {{"sym", ' '},
             {"id", ' '},
             {"price", ' '},
             {"qty", ' '},
             {"buy", ' '},
             {"note", ' '},
             {"stamp", 'z'},
             {"age", ' '},
             {"size", ' '}}}});
  Fixture f(q, "function: upd, messages: { Positions: { table: pos, columns: { note: text } }, Quotes: { table: "
               ".md.quote } }");
  const NanoTimestamp before2000(NanoDuration(946'641'600'000'000'000)); // 1999-12-31T12:00:00Z
  f.batch([&] {
    f.source->position("A", trade(1));
    f.source->position("B", trade(5'000'000'000));
    TradeMsg edges = trade(3);
    edges.id = 2'147'483'647; // the largest int
    edges.price = -32'768;    // the null of a short
    edges.stamp = before2000; // the day before 2000-01-01
    f.source->position("C", edges);
    TradeMsg old = trade(4);
    old.stamp = NanoTimestamp(NanoDuration(std::numeric_limits<int64_t>::min() + 1)); // before q's times
    f.source->position(nullptr, old);
  });
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 1; }));
  EXPECT_EQ(q.messages()[0], "(`upd;`pos;((\"A\";\"B\";\"C\";\"\");i[1 0N 2147483647 4];h[-100 0N 0N -400];"
                             "e[1.5 7500000256 4.5 6];x[1 0 1 0];`it's #1`it's #50000000`it's #3`it's #4;"
                             "d[9485 9485 -1 0N];t[-1 0N -4 -6];f[10 -1539607552 30 40]))");
  EXPECT_EQ(f.publisher->outOfRange(), 5u); // the id, the price and the age of the second, the price of the third,
                                            // the time of the fourth
  f.batch([&] {
    f.source->quote("C", trade(1));
    f.source->quote("C", trade(2));
    TradeMsg edges = trade(3);
    edges.stamp = before2000;
    f.source->quote("C", edges);
  });
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 2; }));
  EXPECT_EQ(q.messages()[1], "(`upd;`.md.quote;(`C`C`C;j[1 2 3];j[-100 -200 -300];f[1.5 3 4.5];b[1 0 1];"
                             "`it's #1`it's #2`it's #3;z[9485.41666809557 9485.41666809558 -0.5];"
                             "n[-1500000 -3000000 -4500000];j[10 20 30]))");
  EXPECT_EQ(f.publisher->describe(), "kdb publisher toQ: Positions -> pos, Quotes -> .md.quote; upd at " + q.address() +
                                         "; ring ring, 4 x 4096 rows; thread kdb");
}

// The values that the node writes itself (a field at its offset into the column of its natural type) at the edges of
// q's types, and texts that fill their fields; then the same fields through RecordSchema::cell(), into other types
TEST(KdbPublisher, Edges) {
  FakeQ q({{"edges",
            {{"sym", 's'},
             {"l", 'j'},
             {"u", 'j'},
             {"i", 'i'},
             {"f", 'f'},
             {"e", 'e'},
             {"b", 'b'},
             {"w", 'j'},
             {"chars", 'C'},
             {"name", 's'},
             {"p", 'p'},
             {"n", 'n'},
             {"qty", 'j'}}},
           {"narrow",
            {{"sym", 's'},
             {"l", 'i'},
             {"u", 'i'},
             {"i", 'j'},
             {"f", 'e'},
             {"e", 'f'},
             {"b", 'j'},
             {"w", 'h'},
             {"chars", 's'},
             {"name", 'C'},
             {"p", 'd'},
             {"n", 't'},
             {"qty", 'h'}}}});
  Fixture f(q, "messages: { Edges: { table: edges, columns: { leg.qty: qty } }, Narrow: { table: narrow, columns: { "
               "leg.qty: qty } } }");
  constexpr int64_t Year2000 = 946'684'800'000'000'000;
  kdbtest::EdgeMsg low{};
  low.l = std::numeric_limits<int64_t>::min();
  low.u = (uint64_t(1) << 63) + 5;
  low.i = std::numeric_limits<int32_t>::min();
  low.f = 1.5;
  low.e = 2.5F;
  low.b = true;
  low.w = 65'535;
  std::memcpy(low.chars, "abcd", 4); // no NUL
  std::memcpy(low.name, "wxyz", 4);
  low.p = NanoTimestamp(NanoDuration(std::numeric_limits<int64_t>::min() + 1)); // before q's times
  low.n = NanoDuration(std::numeric_limits<int64_t>::min());
  low.leg.qty = 11;
  kdbtest::EdgeMsg high{};
  high.l = std::numeric_limits<int64_t>::max();
  high.u = uint64_t(std::numeric_limits<int64_t>::max());
  high.i = std::numeric_limits<int32_t>::max();
  high.f = -2;
  high.w = 7;
  high.e = std::numeric_limits<float>::quiet_NaN();
  std::memcpy(high.chars, "ab", 3);
  high.p = NanoTimestamp(NanoDuration(Year2000 + 86'400'000'000'000 + 7));
  high.n = NanoDuration(5'000'000);
  high.leg.qty = 12;
  f.batch([&] {
    f.source->edge("A", low);
    f.source->edge("B", high);
  });
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 1; }));
  EXPECT_EQ(q.messages()[0], "(`.u.upd;`edges;(`A`B;j[0N 9223372036854775807];j[0N 9223372036854775807];"
                             "i[0N 2147483647];f[1.5 -2];e[2.5 0n];b[1 0];j[65535 7];(\"abcd\";\"ab\");`wxyz`;"
                             "p[0N 86400000000007];n[0N 5000000];j[11 12]))");
  EXPECT_EQ(f.publisher->outOfRange(), 5u); // l, u, i, p and n of the first
  f.batch([&] {
    f.source->narrow("A", low);
    f.source->narrow("B", high);
  });
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 2; }));
  EXPECT_EQ(q.messages()[1], "(`.u.upd;`narrow;(`A`B;i[0N 0N];i[0N 0N];j[-2147483648 2147483647];e[1.5 -2];"
                             "f[2.5 0n];j[1 0];h[0N 7];`abcd`ab;(\"wxyz\";\"\");d[0N 1];t[0N 5];h[11 12]))");
  EXPECT_EQ(f.publisher->outOfRange(), 5u + 7u); // l, u, w, p and n of the first, l and u of the second
}

// format: table sends a table of the columns, with their names, for a function that takes one; the bytes of the
// columns are those of a list
TEST(KdbPublisher, TableFormat) {
  FakeQ q({{"trades", TradeColumns}});
  Fixture f(q, "messages: { Trades: {} }, format: table, function: .u.ins");
  f.batch([&] {
    for (uint64_t id = 1; id <= 3; ++id) {
      f.source->trade(id == 3 ? nullptr : "A", trade(id));
    }
  });
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 1; }));
  EXPECT_EQ(q.messages()[0], "(`.u.ins;`trades;+`sym`id`price`qty`buy`note`stamp`age`size!(`A`A`;j[1 2 3];"
                             "j[-100 -200 -300];f[1.5 3 4.5];b[1 0 1];(\"it's #1\";\"it's #2\";\"it's #3\");"
                             "p[819540000123457001 819540000123458001 819540000123459001];"
                             "n[-1500000 -3000000 -4500000];i[10 20 30]))");
  EXPECT_TRUE(f.publisher->describe().starts_with("kdb publisher toQ: Trades -> trades; .u.ins (tables) at "))
      << f.publisher->describe();
}

// A full buffer goes at once; the copies take the next rows meanwhile
TEST(KdbPublisher, Buffers) {
  FakeQ q({{"trades", TradeColumns}});
  Fixture f(q, "messages: { Trades: {} }, buffer: { size: 2, copies: 3 }");
  f.batch([&] {
    for (uint64_t id = 1; id <= 5; ++id) {
      f.source->trade("B", trade(id));
    }
  });
  ASSERT_TRUE(waitFor([&] { return q.rows() == 5; }));
  EXPECT_EQ(q.sizes(), (std::vector<size_t>{2, 2, 1}));
  EXPECT_EQ(q.ids(), (std::vector<int64_t>{1, 2, 3, 4, 5}));
  EXPECT_EQ(f.publisher->messages(), 3u);
  EXPECT_TRUE(contains(f.publisher->describe(), "; ring ring, 3 x 2 rows; thread kdb"));
}

// flushInterval: a buffer that isn't full waits that long for more rows, then goes
TEST(KdbPublisher, FlushInterval) {
  for (const char *io : {"libuv", "busy"}) {
    for (const std::string sendThread : {"", ", sendThread: kdbio"}) { // then nothing else wakes the node's thread
      SCOPED_TRACE(std::string(io) + sendThread);
      FakeQ q({{"trades", TradeColumns}});
      Fixture f(q, "messages: { Trades: {} }, flushInterval: 300ms" + sendThread, true, io);
      const auto start = std::chrono::steady_clock::now();
      f.source->trade("A", trade(1));
      std::this_thread::sleep_for(20ms);
      f.source->trade("A", trade(2));
      std::this_thread::sleep_for(50ms);
      if (std::chrono::steady_clock::now() - start < 250ms) { // a busy machine may be late
        EXPECT_EQ(q.rows(), 0u);
      }
      ASSERT_TRUE(waitFor([&] { return q.rows() == 2; }));
      EXPECT_GE(std::chrono::steady_clock::now() - start, 300ms);
      EXPECT_EQ(q.sizes(), (std::vector<size_t>{2}));
      EXPECT_TRUE(contains(f.publisher->describe(), "4 x 4096 rows, flush 300ms; thread kdb"));
    }
  }
}

// When all the buffers of a table wait for q, the node stops reading the ring, and goes on once q took one: here while
// q is gone. Rows keep their order.
TEST(KdbPublisher, Stalls) {
  for (const char *io : {"libuv", "busy"}) {
    for (const std::string sendThread : {"", ", sendThread: kdbio"}) {
      SCOPED_TRACE(std::string(io) + sendThread);
      FakeQ q({{"trades", TradeColumns}});
      Fixture f(q, "messages: { Trades: {} }, buffer: { size: 10, copies: 2 }, timeout: 100ms" + sendThread, true, io);
      f.source->trade("A", trade(0));
      ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
      q.muteLogin(true);
      q.drop();
      ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 1; }));
      for (uint64_t id = 1; id <= 45; ++id) {
        f.source->trade("A", trade(id));
      }
      ASSERT_TRUE(waitFor([&] { return f.publisher->stalls() == 1; }));
      std::this_thread::sleep_for(20ms);
      EXPECT_EQ(q.rows(), 1u);
      q.muteLogin(false);
      ASSERT_TRUE(waitFor([&] { return q.rows() == 46; })) << q.rows();
      std::vector<int64_t> ids(46);
      for (size_t i = 0; i < ids.size(); ++i) {
        ids[i] = int64_t(i);
      }
      EXPECT_EQ(q.ids(), ids);
      EXPECT_EQ(f.publisher->written(), 46u);
      EXPECT_GE(f.publisher->stalls(), 1u);
    }
  }
}

// While q reads slowly, the rows wait in the buffer that is filled, which then goes with all of them. The buffers of
// the system are small: Linux grows them to several MB on loopback, which would take the whole message.
TEST(KdbPublisher, BatchesGrow) {
#ifdef _WIN32
  GTEST_SKIP() << "Windows takes a send whole into its buffers, whatever SO_SNDBUF: a q that doesn't read can't hold "
                  "a message back";
#else
  FakeQ q({{"trades", TradeColumns}, {"positions", TradeColumns}});
  Fixture f(q, "messages: { Trades: {}, Positions: {} }, buffer: { size: 30000, copies: 2 }, sendBuffer: 65536");
  q.pause(true);
  constexpr uint64_t Rows = 20'000; // a message of 1 MB: more than the buffers of a connection that isn't read
  f.batch([&] {
    for (uint64_t id = 0; id < Rows; ++id) {
      f.source->position("B", trade(id));
    }
  });
  f.sync();                              // the positions go first
  for (uint64_t id = 1; id <= 5; ++id) { // each in a batch of its own
    f.source->trade("A", trade(id));
    std::this_thread::sleep_for(2ms);
  }
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(f.publisher->written(), 0u);
  q.pause(false);
  ASSERT_TRUE(waitFor([&] { return q.rows() == Rows + 5; })) << q.rows();
  EXPECT_EQ(q.sizes(), (std::vector<size_t>{Rows, 5}));
  EXPECT_EQ(f.publisher->stalls(), 0u);
#endif
}

// A path through the array of a message: its records are compacted in the ring
TEST(KdbPublisher, Arrays) {
  FakeQ q({{"baskets", {{"sym", 's'}, {"id", 'j'}, {"qtys", 'C'}, {"second", 'j'}}}});
  Fixture f(q, "messages: { Baskets: { columns: { 'legs[].qty': qtys, 'legs[1].qty': second } } }");
  f.batch([&] {
    f.source->basket("A", 1, {10, 20});
    f.source->basket("B", 2, {});
    f.source->basket("C", 3, {5, 6, 7});
  });
  ASSERT_TRUE(waitFor([&] { return q.rows() == 3; }));
  EXPECT_EQ(q.messages()[0], "(`.u.upd;`baskets;(`A`B`C;j[1 2 3];(\"[10,20]\";\"[]\";\"[5,6,7]\");j[20 0N 6]))");
}

// A thread that sends is woken for each buffer, full or closed at the end of a batch. libuv threads, which sleep.
TEST(KdbPublisher, Wakes) {
  FakeQ q({{"trades", TradeColumns}, {"positions", TradeColumns}});
  Fixture f(q, "messages: { Trades: {}, Positions: {} }, buffer: { size: 2, copies: 2 }, sendThread: kdbio");
  constexpr int Rounds = 20;
  for (int i = 0; i < Rounds; ++i) {
    f.source->trade("A", trade(uint64_t(i))); // a buffer closed at the end of its batch
    ASSERT_TRUE(waitFor([&] { return q.rows() == size_t(i + 1); }));
  }
  for (int i = 0; i < Rounds; ++i) {
    f.batch([&] { // a full buffer
      f.source->position("B", trade(1));
      f.source->position("B", trade(2));
    });
    ASSERT_TRUE(waitFor([&] { return q.rows() == size_t(Rounds + 2 * (i + 1)); }));
  }
  EXPECT_EQ(f.publisher->messages(), size_t(2 * Rounds));
}

// A buffer larger than what the socket takes at once goes on when the socket takes more
TEST(KdbPublisher, LargeBuffer) {
  for (const std::string sendThread : {"", ", sendThread: kdbio"}) {
    SCOPED_TRACE(sendThread);
    FakeQ q({{"positions", TradeColumns}});
    Fixture f(q, "messages: { Positions: {} }, buffer: { size: 60000, copies: 1 }" + sendThread);
    constexpr uint64_t Rows = 60'000; // 4 MB, in the ring of 65536 while the thread waits
    f.batch([&] {
      for (uint64_t id = 0; id < Rows; ++id) {
        f.source->position("B", trade(id));
      }
    });
    ASSERT_TRUE(waitFor([&] { return q.rows() == Rows; }));
    EXPECT_EQ(q.sizes(), (std::vector<size_t>{Rows}));
  }
}

// Many rows through small buffers and a thread that sends: all of them, in their order
TEST(KdbPublisher, ManyRows) {
  for (const char *io : {"libuv", "busy"}) {
    SCOPED_TRACE(io);
    FakeQ q({{"trades", TradeColumns}});
    q.keep(false);
    Fixture f(q, "messages: { Trades: {} }, buffer: { size: 64, copies: 2 }, sendThread: kdbio", true, io);
    constexpr int64_t Rows = 100'000;
    for (int64_t id = 0; id < Rows; ++id) {
      f.source->trade("A", trade(uint64_t(id)));
    }
    ASSERT_TRUE(waitFor([&] { return q.rows() == size_t(Rows); }, 60s)) << q.rows();
    const std::vector<int64_t> ids = q.ids();
    ASSERT_EQ(ids.size(), size_t(Rows));
    for (int64_t id = 0; id < Rows; ++id) {
      ASSERT_EQ(ids[size_t(id)], id);
    }
    EXPECT_EQ(f.publisher->written(), uint64_t(Rows));
  }
}

// From a ConflatedDisruptor, the latest message of each symbol
TEST(KdbPublisher, ConflatedRing) {
  FakeQ q({{"trades", TradeColumns}});
  Fixture f(q, "messages: { Trades: {} }", true, "libuv",
            "{ name: ring, type: ConflatedDisruptor, params: { symbols: main, messages: [Trades] } }");
  f.batch([&] {
    for (uint64_t id = 1; id <= 5; ++id) {
      f.source->trade(id == 4 ? "B" : "A", trade(id));
    }
  });
  ASSERT_TRUE(waitFor([&] { return q.rows() == 2; }));
  std::vector<int64_t> ids = q.ids();
  std::ranges::sort(ids);
  EXPECT_EQ(ids, (std::vector<int64_t>{4, 5}));
}

// From a ThrottleDisruptor, a message per symbol and interval; a SymbolIdOf goes as the name of its symbol
TEST(KdbPublisher, ThrottledRing) {
  FakeQ q({{"ticks", {{"sym", 's'}, {"time", 'p'}, {"bid", 'f'}, {"venue", 's'}}}});
  Fixture f(q, "messages: { Ticks: {} }", true, "libuv",
            "{ name: ring, type: ThrottleDisruptor, params: { capacity: 1024, symbols: main, messages: { Ticks: 1s } "
            "} }");
  const NanoTimestamp start(NanoDuration(1'766'224'800'000'000'000));
  const auto tick = [&](const char *symbol, NanoDuration after, double bid, const char *venue) {
    TickMsg msg{};
    msg.time = start + after;
    msg.bid = bid;
    msg.venue = SymbolIdOf<MainSymbol>(f.source->symbol(venue));
    return f.source->tick(symbol, msg);
  };
  f.batch([&] {
    EXPECT_EQ(tick("A", 0ms, 1.5, "C"), PublishResult::Ok);
    tick("A", 10ms, 2.5, "C"); // dropped: within the second of the first
    EXPECT_EQ(tick("B", 10ms, 3.5, "A"), PublishResult::Ok);
    EXPECT_EQ(tick("A", 1500ms, 4.5, "C"), PublishResult::Ok);
    EXPECT_EQ(tick("C", 1500ms, 5.5, "A"), PublishResult::Ok); // a name read before, not the first
  });
  ASSERT_TRUE(waitFor([&] { return q.rows() == 4; }));
  EXPECT_EQ(q.messages()[0], "(`.u.upd;`ticks;(`A`B`A`C;p[819540000000000000 819540000010000000 819540001500000000 "
                             "819540001500000000];f[1.5 3.5 4.5 5.5];`C`A`C`A))");
}

// A table of q that can't take the messages, or a q out of reach, fails the start, which says why
TEST(KdbPublisher, StartErrors) {
  const auto startError = [](const Columns &columns, const std::string &params = "messages: { Trades: {} }") {
    FakeQ q({{"trades", columns}});
    return errorOf([&] { Fixture f(q, params); });
  };
  const std::string unknown = startError(TradeColumns, "messages: { Trades: { table: trade } }");
  EXPECT_TRUE(contains(unknown, "table trade: kdb+ 127.0.0.1:"));
  EXPECT_TRUE(contains(unknown, ": 'trade"));
  Columns more = TradeColumns;
  more.emplace_back("venue", 's');
  EXPECT_TRUE(contains(startError(more), "the column venue has no value of message Trades: name the field"));
  EXPECT_TRUE(contains(startError(tradeColumns({{"size", 0}, {"qty", 0}})), "no column qty, size for message Trades"));
  EXPECT_TRUE(contains(startError(tradeColumns({{"sym", 0}})), "no column sym for message Trades"));
  EXPECT_TRUE(contains(startError(tradeColumns({{"price", 'p'}})),
                       "the column price (timestamp (p)) can't take the field price (int64_t)"));
  EXPECT_TRUE(contains(startError(tradeColumns({{"id", 'g'}})),
                       "the column id is of type guid (g), which no value of the engine gives"));
  EXPECT_TRUE(contains(startError(tradeColumns({{"sym", 'j'}})),
                       "the column sym (long (j)) can't take the names of the symbols"));
  Columns timeSecond = TradeColumns;
  std::swap(timeSecond[0], timeSecond[1]); // the function fills only a first column
  EXPECT_TRUE(contains(startError(timeSecond), "the column time has no value of message Trades"));
  Columns wide = {{"sym", 's'}};
  for (int i = 0; i < 300; ++i) {
    wide.emplace_back("values." + std::to_string(i), 'j');
  }
  const auto wideError = [&](uint32_t rows) {
    FakeQ q({{"wide", wide}});
    return errorOf([&] {
      Fixture f(q, "messages: { Wide: {} }, buffer: { size: " + std::to_string(rows) + " }", true, "libuv",
                "{ name: wide, type: KdbWideSource }\n  - { name: ring, type: Disruptor, params: { capacity: 16, "
                "messages: [Wide] } }");
    });
  };
  EXPECT_TRUE(contains(wideError(1'000'000), "a buffer of 1000000 rows takes more than the 2 GiB of a message of q"));
  // mode latest: q's upsert needs a table keyed by the symbol's column alone, and fills no time
  const auto latestError = [](const Columns &columns, const std::vector<std::string> &keys) {
    FakeQ q({{"positions", columns}});
    q.setKeys("positions", keys);
    return errorOf([&] { Fixture f(q, "messages: { Positions: { mode: latest } }"); });
  };
  const std::string unkeyed = latestError(PositionColumns, {});
  EXPECT_TRUE(contains(unkeyed, "table positions of q at 127.0.0.1:"));
  EXPECT_TRUE(contains(unkeyed, ": mode latest upserts by the column sym: the table must be keyed by it alone, not "
                                "unkeyed"));
  EXPECT_TRUE(contains(latestError(PositionColumns, {"sym", "id"}), "keyed by it alone, not by sym, id"));
  EXPECT_TRUE(contains(latestError(PositionColumns, {"id"}), "keyed by it alone, not by id"));
  EXPECT_TRUE(contains(latestError(TradeColumns, {"sym"}), "the column time has no value of message Positions"));
  std::string closed; // a port that nothing listens to
  {
    const netio::Socket listener = netio::tcpListen(netio::resolve("127.0.0.1:0"));
    closed = "127.0.0.1:" + std::to_string(netio::portOf(listener.localAddress()));
  }
  EXPECT_TRUE(contains(errorOf([&] { Fixture f(closed, "messages: { Trades: {} }"); }), "kdb+ " + closed + ": "));
  // The config
  const auto configError = [&](const std::string &params, const std::string &ring = DisruptorRing) {
    return errorOf([&] { Fixture f(closed, params, true, "libuv", ring); });
  };
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, password: x"), "password: with a user"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, user: 'a:b'"), "user: a name, without ':'"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, function: '{x}'"), "function: the name of a function"));
  EXPECT_TRUE(contains(configError("messages: { Trades: { table: '1t' } }"), "table: the name of a table of q"));
  EXPECT_TRUE(contains(configError("messages: { Trades: { size: 1 } }"),
                       "unknown key size (table, symbol, columns, mode, function)"));
  EXPECT_TRUE(contains(configError("messages: { Trades: { mode: last } }"), "mode: append (every message) or latest"));
  EXPECT_TRUE(contains(configError("messages: { Trades: { function: '{x}' } }"), "function: the name of a function"));
  EXPECT_TRUE(contains(configError("messages: []"), "messages: a map of message names"));
  EXPECT_TRUE(
      contains(configError("messages: { Trades: {} }, format: dict"), "format: list (of the columns) or table"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, buffer: 10"), "buffer: {size, copies}"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, buffer: { rows: 10 }"), "buffer: unknown key rows"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, buffer: { size: 0 }"), "buffer: size: the rows"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, buffer: { copies: 0 }"), "buffer: copies: the buffers"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, buffer: { copies: 65 }"), "from 0 to 64, found 65"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, sendThread: kdb"), "sendThread: another thread"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {} }, flushInterval: -1ms"), "flushInterval"));
  EXPECT_TRUE(
      contains(configError("messages: { Trades: {} }, sendBuffer: -1"), "an integer from 0 to 2147483647, found -1"));
  EXPECT_TRUE(contains(configError("messages: { Trades: {}, Orders: {} }"),
                       "messages: Orders: the ring ring doesn't carry it"));
  const auto bare = [&](const std::string &node) {
    return errorOf([&] {
      Engine engine;
      engine.configure(
          parseYaml("nodes:\n  - { name: ring, type: Disruptor, params: { capacity: 16, messages: [Trades] } }\n  - " +
                        node + "\n",
                    "test.yaml"));
      engine.start();
      engine.stop();
    });
  };
  EXPECT_TRUE(contains(bare("{ name: toQ, type: KdbPublisher, thread: kdb, params: { ring: other, address: '" + closed +
                            "', messages: { Trades: {} } } }"),
                       "other"));
  EXPECT_TRUE(contains(bare("{ name: toQ, type: KdbPublisher, params: { ring: ring, address: '" + closed +
                            "', messages: { Trades: {} } } }"),
                       "give the node a thread"));
  EXPECT_TRUE(contains(bare("{ name: toQ, type: KdbPublisher, thread: kdb, params: { address: '" + closed +
                            "', messages: { Trades: {} } } }"),
                       "ring: the Disruptor, ThrottleDisruptor or ConflatedDisruptor node"));
}

/// show() of an update of q's upsert of the positions of trade(id), as a table
std::string upserted(const std::string &syms, const std::vector<uint64_t> &ids) {
  std::string columns[8];
  for (const uint64_t id : ids) {
    const TradeMsg m = trade(id);
    const auto add = [&](int k, const std::string &item) { columns[k] += (columns[k].empty() ? "" : " ") + item; };
    add(0, std::to_string(m.id));
    add(1, std::to_string(m.price));
    char qty[32];
    std::snprintf(qty, sizeof(qty), "%.15g", m.qty);
    add(2, qty);
    add(3, m.buy ? "1" : "0");
    columns[4] += (columns[4].empty() ? "" : ";") + ("\"" + std::string(m.note) + "\"");
    add(5, std::to_string(m.stamp.time_since_epoch().count() - 946'684'800'000'000'000));
    add(6, std::to_string(m.age.count()));
    add(7, std::to_string(m.size));
  }
  return "(\"upsert\";`positions;+`sym`id`price`qty`buy`note`stamp`age`size!(" + syms + ";j[" + columns[0] + "];j[" +
         columns[1] + "];f[" + columns[2] + "];b[" + columns[3] + "];(" + columns[4] + ");p[" + columns[5] + "];n[" +
         columns[6] + "];i[" + columns[7] + "]))";
}

// mode latest: a call of q's upsert, with a table of the latest message of each symbol of the batch, one row each, in
// the order the symbols first changed; a message without a symbol has no row. Both kinds of threads, with a thread
// that sends or without.
TEST(KdbPublisher, Latest) {
  for (const char *io : {"libuv", "busy"}) {
    for (const std::string sendThread : {"", ", sendThread: kdbio"}) {
      SCOPED_TRACE(std::string(io) + sendThread);
      FakeQ q({{"positions", PositionColumns}});
      q.setKeys("positions", {"sym"});
      Fixture f(q, "messages: { Positions: { mode: latest } }" + sendThread, true, io);
      f.batch([&] {
        f.source->position("A", trade(1));
        f.source->position("B", trade(2));
        f.source->position(nullptr, trade(3));
        f.source->position("A", trade(4));
        f.source->position("C", trade(5));
        f.source->position("B", trade(6));
      });
      ASSERT_TRUE(waitFor([&] { return q.messages().size() == 1; }));
      EXPECT_EQ(q.messages()[0], upserted("`A`B`C", {4, 6, 5}));
      f.source->position("A", trade(7));
      ASSERT_TRUE(waitFor([&] { return q.messages().size() == 2; }));
      EXPECT_EQ(q.messages()[1], upserted("`A", {7}));
      EXPECT_EQ(f.publisher->written(), 4u);
      EXPECT_EQ(f.publisher->messages(), 2u);
      EXPECT_EQ(f.publisher->dropped(), 1u);
      EXPECT_EQ(f.publisher->stalls(), 0u);
      EXPECT_EQ(q.metas(), 1u);
      EXPECT_EQ(f.publisher->describe(), "kdb publisher toQ: Positions -> positions (latest, upsert); .u.upd at " +
                                             q.address() + "; ring ring, 4 x 4096 rows; thread kdb" +
                                             (sendThread.empty() ? "" : ", send thread kdbio"));
    }
  }
}

// mode latest: the symbols that changed fill as many buffers as they need, a row each
TEST(KdbPublisher, LatestBuffers) {
  FakeQ q({{"positions", PositionColumns}});
  q.setKeys("positions", {"sym"});
  Fixture f(q, "messages: { Positions: { mode: latest } }, buffer: { size: 2, copies: 3 }");
  f.batch([&] {
    for (uint64_t id = 1; id <= 6; ++id) {
      f.source->position(id % 3 == 1 ? "A" : id % 3 == 2 ? "B" : "C", trade(id));
    }
  });
  ASSERT_TRUE(waitFor([&] { return q.rows() == 3; }));
  EXPECT_EQ(q.sizes(), (std::vector<size_t>{2, 1}));
  EXPECT_EQ(q.ids(), (std::vector<int64_t>{4, 5, 6}));
}

// mode latest: while q is gone, the node keeps reading the ring, and the latest message of each symbol waits for a
// buffer: what q gets then ends with the last of each
TEST(KdbPublisher, LatestWaits) {
  for (const char *io : {"libuv", "busy"}) {
    for (const std::string sendThread : {"", ", sendThread: kdbio"}) {
      SCOPED_TRACE(std::string(io) + sendThread);
      FakeQ q({{"positions", PositionColumns}});
      q.setKeys("positions", {"sym"});
      Fixture f(
          q, "messages: { Positions: { mode: latest } }, buffer: { size: 2, copies: 1 }, timeout: 100ms" + sendThread,
          true, io);
      f.source->position("A", trade(0));
      ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
      q.muteLogin(true);
      q.drop();
      ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 1; }));
      for (uint64_t id = 1; id <= 300; ++id) {
        f.source->position(id % 3 == 0 ? "A" : id % 3 == 1 ? "B" : "C", trade(id));
      }
      f.sync();
      std::this_thread::sleep_for(20ms);
      EXPECT_EQ(q.rows(), 1u);
      EXPECT_EQ(f.publisher->stalls(), 0u);
      q.muteLogin(false);
      const auto last = [&] { // the last ID that q got of each symbol: A, B, C
        std::array<int64_t, 3> ids{-1, -1, -1};
        for (const int64_t id : q.ids()) {
          ids[size_t(id % 3)] = id;
        }
        return ids;
      };
      ASSERT_TRUE(waitFor([&] { return last() == std::array<int64_t, 3>{300, 298, 299}; })) << q.rows();
      EXPECT_LE(q.rows(), 6u) << q.rows(); // A 0, a buffer of 2 that waited, then the last 3
      EXPECT_EQ(f.publisher->stalls(), 0u);
      EXPECT_EQ(f.publisher->dropped(), 0u);
    }
  }
}

// mode latest with a thread that sends and flushInterval (ticks every 500 ms): a symbol that waits for a buffer goes
// when that thread gives one back, which wakes the node's thread, not at the next tick
TEST(KdbPublisher, LatestWakes) {
  FakeQ q({{"positions", PositionColumns}});
  q.setKeys("positions", {"sym"});
  Fixture f(q, "messages: { Positions: { mode: latest } }, flushInterval: 2s, buffer: { size: 1, copies: 1 }, "
               "sendThread: kdbio, timeout: 100ms");
  const auto start = std::chrono::steady_clock::now(); // the ticks of flushInterval came from about now
  q.muteLogin(true);
  q.drop();
  ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 1; }));
  f.batch([&] {
    f.source->position("A", trade(1));
    f.source->position("B", trade(2));
  });
  std::this_thread::sleep_until(start + 2550ms); // at the tick of 2.5 s, A filled the buffer, which waits for q
  q.muteLogin(false);
  ASSERT_TRUE(waitFor([&] { return q.rows() >= 1; })); // B may come with it
  const auto a = std::chrono::steady_clock::now();
  ASSERT_TRUE(waitFor([&] { return q.rows() == 2; }));
  if (a < start + 2900ms) { // else the machine was too slow for the ticks to tell
    EXPECT_LT(std::chrono::steady_clock::now() - a, 200ms);
  }
  EXPECT_EQ(q.ids(), (std::vector<int64_t>{1, 2}));
}

// mode latest with flushInterval: the symbols that changed wait that long after the first, then go
TEST(KdbPublisher, LatestFlushInterval) {
  FakeQ q({{"positions", PositionColumns}});
  q.setKeys("positions", {"sym"});
  Fixture f(q, "messages: { Positions: { mode: latest } }, flushInterval: 300ms");
  const auto start = std::chrono::steady_clock::now();
  f.source->position("A", trade(1));
  std::this_thread::sleep_for(20ms);
  f.source->position("A", trade(2));
  f.source->position("B", trade(3));
  std::this_thread::sleep_for(50ms);
  if (std::chrono::steady_clock::now() - start < 250ms) { // a busy machine may be late
    EXPECT_EQ(q.rows(), 0u);
  }
  ASSERT_TRUE(waitFor([&] { return q.rows() == 2; }));
  EXPECT_GE(std::chrono::steady_clock::now() - start, 300ms);
  EXPECT_EQ(q.sizes(), (std::vector<size_t>{2}));
  EXPECT_EQ(q.ids(), (std::vector<int64_t>{2, 3}));
}

// A function of a message's own: for its table only. With mode latest, the node asks q no keys: the function decides.
TEST(KdbPublisher, MessageFunctions) {
  FakeQ q({{"trades", TradeColumns}, {"positions", PositionColumns}});
  Fixture f(q, "messages: { Trades: { function: .u.updt }, Positions: { mode: latest, function: .u.pos } }");
  f.source->trade("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 1; }));
  f.source->position("B", trade(2));
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 2; }));
  EXPECT_EQ(q.messages()[0], "(`.u.updt;`trades;(`A;j[1];j[-100];f[1.5];b[1];(\"it's #1\");p[819540000123457001];"
                             "n[-1500000];i[10]))");
  std::string position = upserted("`B", {2});
  position.replace(1, 8, "`.u.pos"); // "upsert"
  EXPECT_EQ(q.messages()[1], position);
  EXPECT_EQ(f.publisher->describe(), "kdb publisher toQ: Trades -> trades (.u.updt), Positions -> positions (latest, "
                                     ".u.pos); .u.upd at " +
                                         q.address() + "; ring ring, 4 x 4096 rows; thread kdb");
}

// mode latest: after a reconnect, a table keyed otherwise than at the start gets nothing until it is again
TEST(KdbPublisher, LatestKeysChanged) {
  FakeQ q({{"positions", PositionColumns}});
  q.setKeys("positions", {"sym"});
  Fixture f(q, "messages: { Positions: { mode: latest } }");
  q.setKeys("positions", {});
  q.drop();
  ASSERT_TRUE(waitFor([&] { return q.metas() >= 3; })); // the start, then two reconnects
  f.source->position("A", trade(1));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(q.rows(), 0u);
  EXPECT_GE(f.publisher->disconnections(), 2u);
  q.setKeys("positions", {"sym"});
  ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
  EXPECT_EQ(f.publisher->written(), 1u);
}

// mode latest: the symbols that changed go before the stop; while q is gone, they are counted in dropped(), those in
// a buffer and those that wait for one
TEST(KdbPublisher, LatestStop) {
  FakeQ q({{"positions", PositionColumns}});
  q.setKeys("positions", {"sym"});
  {
    Fixture f(q, "messages: { Positions: { mode: latest } }, flushInterval: 1h");
    f.source->position("B", trade(4));
    f.source->position("B", trade(5));
    f.source->position("C", trade(6));
    f.sync();
    EXPECT_EQ(q.rows(), 0u);
    f.engine.stop();
    EXPECT_EQ(f.publisher->dropped(), 0u);
  }
  ASSERT_TRUE(waitFor([&] { return q.rows() == 2; }));
  EXPECT_EQ(q.ids(), (std::vector<int64_t>{5, 6}));
  Fixture f(q, "messages: { Positions: { mode: latest } }, flushInterval: 1h, timeout: 100ms, buffer: { size: 1, "
               "copies: 1 }");
  q.muteLogin(true);
  q.drop();
  ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 1; }));
  f.batch([&] {
    f.source->position("A", trade(1));
    f.source->position("B", trade(2));
    f.source->position("A", trade(3));
  });
  f.engine.stop();
  EXPECT_EQ(f.publisher->dropped(), 2u);
  EXPECT_EQ(q.rows(), 2u);
}

// q's login: user:password. q closes the connection of another one.
TEST(KdbPublisher, Login) {
  FakeQ q({{"trades", TradeColumns}}, "engine:secret");
  const std::string refused = errorOf([&] { Fixture f(q, "messages: { Trades: {} }, user: engine, password: wrong"); });
  EXPECT_NE(refused.find("kdb+ " + q.address() + ": q closed the connection at the login: a wrong user or password?"),
            std::string::npos)
      << refused;
  Fixture f(q, "messages: { Trades: {} }, user: engine, password: secret");
  f.source->trade("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 1; }));
  EXPECT_EQ(q.logins(), 1u);
}

// A lost connection: the node connects again, checks the tables, and sends again the buffer that didn't go whole. One
// that went whole is lost with the connection: here q didn't read it.
TEST(KdbPublisher, Reconnects) {
#ifdef _WIN32
  GTEST_SKIP() << "Windows takes a send whole into its buffers, whatever SO_SNDBUF: a q that doesn't read can't hold "
                  "a message back";
#else
  FakeQ q({{"trades", TradeColumns}, {"positions", TradeColumns}});
  Fixture f(q, "messages: { Trades: {}, Positions: {} }, buffer: { size: 30000, copies: 2 }, timeout: 200ms, "
               "sendBuffer: 65536"); // see BatchesGrow
  f.source->trade("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
  q.pause(true);
  constexpr uint64_t Rows = 20'000; // a message of 1 MB: more than the buffers of a connection that isn't read
  f.batch([&] {
    f.source->trade("A", trade(2)); // first: it goes whole
    for (uint64_t id = 0; id < Rows; ++id) {
      f.source->position("B", trade(id));
    }
  });
  ASSERT_TRUE(waitFor([&] { return f.publisher->written() == 2; }));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(f.publisher->written(), 2u); // the positions aren't whole yet
  q.muteLogin(true);
  q.drop();
  ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 2; })); // and a login without answer
  EXPECT_EQ(f.publisher->written(), 2u);                                    // the positions wait
  q.muteLogin(false);
  ASSERT_TRUE(waitFor([&] { return q.rows() == 1 + Rows; })) << q.rows();
  EXPECT_EQ(f.publisher->written(), 2 + Rows);
  EXPECT_GE(q.logins(), 2u);
  f.source->trade("C", trade(3));
  ASSERT_TRUE(waitFor([&] { return q.rows() == 2 + Rows; }));
  const std::vector<std::string> messages = q.messages();
  ASSERT_EQ(messages.size(), 3u); // 1, the positions, 3
  EXPECT_TRUE(messages[1].starts_with("(`.u.upd;`positions;(`B`B`B")) << messages[1].substr(0, 100);
  EXPECT_TRUE(messages[2].starts_with("(`.u.upd;`trades;(`C;j[3]")) << messages[2];
#endif
}

// After a reconnect, a table whose columns changed gets nothing until it has those of the start again
TEST(KdbPublisher, TableChanged) {
  FakeQ q({{"trades", TradeColumns}});
  Fixture f(q, "messages: { Trades: {} }");
  q.setTable("trades", tradeColumns({{"size", 'j'}}));
  q.drop();
  ASSERT_TRUE(waitFor([&] { return q.metas() >= 3; })); // the start, then two reconnects
  f.source->trade("A", trade(1));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(q.rows(), 0u);
  EXPECT_GE(f.publisher->disconnections(), 2u);
  q.setTable("trades", TradeColumns);
  ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
  EXPECT_EQ(f.publisher->written(), 1u);
}

// A q that doesn't answer the login or meta: timeout, at the start and after a reconnect
TEST(KdbPublisher, Timeouts) {
  FakeQ q({{"trades", TradeColumns}});
  const std::string params = "messages: { Trades: {} }, timeout: 100ms";
  q.muteLogin(true);
  const std::string login = errorOf([&] { Fixture f(q, params); });
  EXPECT_NE(login.find("kdb+ " + q.address() + ": no answer to the login after 100 ms"), std::string::npos) << login;
  q.muteLogin(false);
  q.muteQueries(true);
  const std::string meta = errorOf([&] { Fixture f(q, params); });
  EXPECT_NE(meta.find("table trades: kdb+ " + q.address() + ": no response after 100 ms"), std::string::npos) << meta;
  q.muteQueries(false);
  Fixture f(q, params);
  q.muteLogin(true);
  q.drop();
  ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 2; })); // the drop, then a login without answer
  q.muteQueries(true);
  q.muteLogin(false);
  const size_t ignored = q.ignored();
  ASSERT_TRUE(waitFor([&] { return q.ignored() >= ignored + 2; })); // meta without answer, again after a reconnect
  q.muteQueries(false);
  f.source->trade("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
}

// compress: a buffer of more than 2000 bytes goes compressed when that halves it, a smaller one as it is
TEST(KdbPublisher, Compresses) {
  FakeQ q({{"trades", TradeColumns}});
  Fixture f(q, "messages: { Trades: {} }, compress: true");
  f.source->trade("A", trade(1));
  ASSERT_TRUE(waitFor([&] { return q.rows() == 1; }));
  f.batch([&] {
    for (uint64_t id = 0; id < 200; ++id) {
      f.source->trade("A", trade(7));
    }
  });
  ASSERT_TRUE(waitFor([&] { return q.rows() == 201; }));
  const std::vector<std::string> raw = q.raw();
  ASSERT_EQ(raw.size(), 2u);
  EXPECT_EQ(raw[0][2], 0); // the byte of compression
  EXPECT_EQ(raw[1][2], 1);
  EXPECT_LT(raw[1].size(), 3000u);
  EXPECT_TRUE(q.messages()[1].starts_with("(`.u.upd;`trades;(`A`A`A")) << q.messages()[1];
  EXPECT_TRUE(contains(f.publisher->describe(), ", compressed; ring ring"));
}

// The stop sends what the publishers put in before it; what q doesn't take in 5 seconds is dropped, and counted
TEST(KdbPublisher, StopSends) {
  FakeQ q({{"trades", TradeColumns}});
  {
    Fixture f(q, "messages: { Trades: {} }");
    f.batch([&] {
      for (uint64_t id = 1; id <= 3; ++id) {
        f.source->trade(id == 3 ? nullptr : "A", trade(id));
      }
    });
    f.engine.stop();
    EXPECT_EQ(f.publisher->dropped(), 0u);
  }
  ASSERT_TRUE(waitFor([&] { return q.messages().size() == 1; }));
  EXPECT_EQ(q.messages()[0], ThreeTrades);
  {
    Fixture f(q, "messages: { Trades: {} }, flushInterval: 1h"); // rows that wait in a buffer
    f.source->trade("B", trade(4));
    f.source->trade("B", trade(5));
    f.sync();
    EXPECT_EQ(q.rows(), 3u);
    f.engine.stop();
    EXPECT_EQ(f.publisher->dropped(), 0u);
  }
  ASSERT_TRUE(waitFor([&] { return q.rows() == 5; }));
  Fixture f(q, "messages: { Trades: {} }, timeout: 100ms");
  q.muteLogin(true);
  q.drop();
  ASSERT_TRUE(waitFor([&] { return f.publisher->disconnections() >= 1; }));
  for (uint64_t id = 1; id <= 3; ++id) {
    f.source->trade("A", trade(id));
  }
  f.engine.stop();
  EXPECT_EQ(f.publisher->dropped(), 3u);
  EXPECT_EQ(q.rows(), 5u);
}
