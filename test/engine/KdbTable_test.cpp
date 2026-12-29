// The table format kdb: a table of q read at the load from a fake q on a thread of the test, whose message the table
// keeps

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/Table.hpp>

#include "../../src/engine/KdbIpc.hpp"
#include "../../src/engine/KdbLink.hpp"
#include "../../src/engine/KdbTable.hpp"
#include "../../src/engine/NetIo.hpp"
#include "KdbWrite.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;
using namespace kdbtest;

namespace {

/// q's times start at 2000-01-01
constexpr int64_t Epoch = 946'684'800'000'000'000;
constexpr int64_t Day = 86'400'000'000'000;

/// q on a port of 127.0.0.1, on a thread: it logs a connection in (with a login, that one only, else it closes it as q
/// does) and answers each sync query, a string, with the object that the test gives for it, else with q's error
/// 'query. compressed: answers compressed as q does across hosts; trailing: an async message sent with each answer.
class FakeQ {
public:
  explicit FakeQ(std::map<std::string, Write> answers, std::string login = {})
      : _answers(std::move(answers)), _login(std::move(login)),
        _listener(netio::tcpListen(netio::resolve("127.0.0.1:0"))), _port(netio::portOf(_listener.localAddress())) {
    _thread = std::thread([this] { run(); });
  }
  ~FakeQ() {
    _stop = true;
    _thread.join();
  }
  std::string address() const { return "127.0.0.1:" + std::to_string(_port); }
  std::vector<std::string> queries() {
    std::lock_guard lock(_mutex);
    return _queries;
  }
  size_t logins() const { return _logins.load(); }
  std::atomic<bool> compressed{false}, mute{false}, trailing{false};

private:
  void run() {
    netio::Socket connection;
    std::string in;
    bool loggedIn = false;
    while (!_stop) {
      if (!connection) {
        if (netio::waitReady(_listener, false, 10ms)) {
          connection = netio::tcpAccept(_listener);
          in.clear();
          loggedIn = false;
        }
        continue;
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
        handle(connection, in.substr(0, size));
        in.erase(0, size);
      }
    }
  }

  void handle(netio::Socket &connection, const std::string &bytes) {
    const auto *data = reinterpret_cast<const std::byte *>(bytes.data());
    const kdb::Object object = kdb::readMessage({data, bytes.size()});
    const std::string query(object.text());
    std::string response;
    {
      std::lock_guard lock(_mutex);
      _queries.push_back(query);
      if (mute) {
        return;
      }
      if (const auto found = _answers.find(query); found != _answers.end()) {
        response = message(kdb::MessageType::Response, found->second);
      } else {
        kdb::Writer writer(response);
        writer.begin(kdb::MessageType::Response);
        writer.error(query);
        writer.end();
      }
    }
    if (compressed) {
      std::string out;
      EXPECT_TRUE(kdb::compress({reinterpret_cast<const std::byte *>(response.data()), response.size()}, out));
      response = std::move(out);
    }
    if (trailing) { // in the same write: the link reads both at once
      response += message(kdb::MessageType::Async, list({symbol("upd"), symbol("x"), longs({1})}));
    }
    sendAll(connection, response);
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
  std::map<std::string, Write> _answers;
  std::string _login;
  std::vector<std::string> _queries;
  netio::Socket _listener;
  uint16_t _port;
  std::atomic<bool> _stop{false};
  std::atomic<size_t> _logins{0};
  std::thread _thread;
};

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

/// An engine whose config has the tables of a YAML list
struct Loaded {
  Engine engine;
  explicit Loaded(const std::string &tables) { engine.configure(parseYaml("tables: " + tables, "test.yaml")); }
  const Table &table(const std::string &name = "t") { return engine.table(name); }
};

std::string typesOf(const Table &table) {
  std::string out;
  for (const Table::Column &column : table.columns()) {
    out += (out.empty() ? "" : " ") + column.name + ":" + std::string(columnTypeName(column.type));
  }
  return out;
}

/// The cells of a column: - for null, the nanoseconds of a time or a duration
std::string column(const Table &table, const std::string &name) {
  const int i = table.find(name);
  if (i < 0) {
    return "no column " + name;
  }
  const auto c = size_t(i);
  std::string out;
  for (size_t row = 0; row < table.size(); ++row) {
    out += row == 0 ? "" : " ";
    if (table.null(row, c)) {
      out += "-";
      continue;
    }
    switch (table.columns()[c].type) {
    case ColumnType::Timestamp:
    case ColumnType::Duration:
      out += std::to_string(table.integer(row, c));
      break;
    case ColumnType::Float:
      out += std::format("{}", table.number(row, c));
      break;
    default:
      out += table.toText(row, c);
    }
  }
  return out;
}

template <class T> Write items(Type type, std::vector<T> values) { return vec(type, std::move(values)); }
Write charAtom(char c) {
  return [c](kdb::Writer &writer) { writer.atom(Type::Char, c); };
}
Write string(std::string text) {
  return [text](kdb::Writer &writer) { writer.chars(text); };
}

constexpr int16_t NullH = std::numeric_limits<int16_t>::min();
constexpr int32_t NullI = std::numeric_limits<int32_t>::min();
constexpr int64_t NullJ = std::numeric_limits<int64_t>::min();
const float NullE = std::nanf("");
const double NullF = std::nan("");

/// A column of each type that a table takes, 3 rows
const Columns AllTypes = {
    {"b", items<uint8_t>(Type::Boolean, {1, 0, 1})},
    {"b2", items<uint8_t>(Type::Boolean, {2, 0, 1})}, // not 0 or 1: copied as 1
    {"x", items<uint8_t>(Type::Byte, {0, 255, 7})},
    {"h", items<int16_t>(Type::Short, {1, NullH, -3})},
    {"i", items<int32_t>(Type::Int, {NullI, 2, -3})},
    {"j", longs({10, -20, 30})},
    {"f", floats({1.5, -2.5, 1e300})},
    {"jn", longs({10, NullJ, 30})},
    {"e", items<float>(Type::Real, {1.5f, NullE, 0.25f})},
    {"fn", floats({NullF, 2.5, 3.5})},
    {"n", items<int64_t>(Type::Timespan, {1, 2, NullJ})},
    {"p", items<int64_t>(Type::Timestamp, {0, NullJ, -Day})},
    {"d", items<int32_t>(Type::Date, {0, 1, NullI})},
    {"z", items<double>(Type::Datetime, {0.5, NullF, -1})},
    {"u", items<int32_t>(Type::Minute, {1, NullI, 60})},
    {"v", items<int32_t>(Type::Second, {1, 2, -3})},
    {"t", items<int32_t>(Type::Time, {1, 2, NullI})},
    {"s", syms({"a", "", "ccc"})},
    {"c", items<char>(Type::Char, {'x', ' ', 'z'})},
    {"str", strings({"hello", "", "w"})},
    {"chars", list({charAtom('c'), charAtom(' '), string(" ")})}, // a char atom is a string; " " null
};

} // namespace

// Each type of q into the column of its kind, its nulls null; the times from 2000 to 1970
TEST(KdbTable, Types) {
  FakeQ q({{"select from all", table(AllTypes)}});
  Loaded loaded("[{ name: t, kdb: select from all, address: " + q.address() + " }]");
  const Table &t = loaded.table();
  EXPECT_EQ(typesOf(t), "b:bool b2:bool x:int h:int i:int j:int f:float jn:int e:float fn:float n:duration p:timestamp "
                        "d:timestamp z:timestamp u:duration v:duration t:duration s:string c:string str:string "
                        "chars:string");
  ASSERT_EQ(t.size(), 3u);
  EXPECT_EQ(column(t, "b"), "true false true");
  EXPECT_EQ(column(t, "b2"), "true false true");
  EXPECT_EQ(t.cells<bool>(size_t(t.find("b2")))[0], true);
  EXPECT_EQ(column(t, "x"), "0 255 7");
  EXPECT_EQ(column(t, "h"), "1 - -3");
  EXPECT_EQ(column(t, "i"), "- 2 -3");
  EXPECT_EQ(column(t, "j"), "10 -20 30");
  EXPECT_EQ(column(t, "f"), "1.5 -2.5 1e+300");
  EXPECT_EQ(column(t, "jn"), "10 - 30");
  EXPECT_EQ(column(t, "e"), "1.5 - 0.25");
  EXPECT_EQ(column(t, "fn"), "- 2.5 3.5");
  EXPECT_EQ(column(t, "n"), "1 2 -");
  EXPECT_EQ(column(t, "p"), std::format("{} - {}", Epoch, Epoch - Day));
  EXPECT_EQ(column(t, "d"), std::format("{} {} -", Epoch, Epoch + Day));
  EXPECT_EQ(column(t, "z"), std::format("{} - {}", Epoch + Day / 2, Epoch - Day));
  EXPECT_EQ(column(t, "u"), std::format("{} - {}", 60'000'000'000, 3'600'000'000'000));
  EXPECT_EQ(column(t, "v"), std::format("{} {} {}", 1'000'000'000, 2'000'000'000, -3'000'000'000));
  EXPECT_EQ(column(t, "t"), "1000000 2000000 -");
  EXPECT_EQ(column(t, "s"), "a - ccc");
  EXPECT_EQ(column(t, "c"), "x - z");
  EXPECT_EQ(column(t, "str"), "hello - w");
  EXPECT_EQ(column(t, "chars"), "c -  ");
  EXPECT_EQ(t.nullCount(size_t(t.find("jn"))), 1u);
  EXPECT_TRUE(t.validity(size_t(t.find("j"))).empty());
  EXPECT_EQ(q.queries(), (std::vector<std::string>{"select from all"}));
  EXPECT_EQ(q.logins(), 1u);
}

// The cells of a vector of longs or floats without a null, and the texts, are those of the message: not copied
TEST(KdbTable, InPlace) {
  FakeQ q({{"t", table(AllTypes)}});
  Loaded loaded("[{ name: t, kdb: t, address: " + q.address() + " }]");
  const Table &t = loaded.table();
  const std::byte *j = t.cells<int64_t>(size_t(t.find("j"))).data();
  const std::byte *f = t.cells<double>(size_t(t.find("f"))).data();
  const std::byte *jn = t.cells<int64_t>(size_t(t.find("jn"))).data();
  EXPECT_EQ(f - j, 6 + 3 * 8) << "the vector of f after j's: its type, attribute and count, then 3 longs";
  EXPECT_NE(jn - f, 6 + 3 * 8) << "a copy, for its null";
  const std::string_view s = t.text(2, size_t(t.find("s")));
  const std::string_view c = t.text(2, size_t(t.find("c")));
  const std::string_view str = t.text(0, size_t(t.find("str")));
  EXPECT_EQ(c.data() - s.data(), 4 + 6 + 2)
      << "c's vector after the symbols \"ccc\": its type, attribute, count, x, ' '";
  EXPECT_EQ(str.data() - c.data(), 1 + 6 + 6) << "z, then the list's header and the string's";
}

// Without the message, every column is a copy: the same cells, which don't change with the message. With it, the
// table keeps the message.
TEST(KdbTable, Copied) {
  const std::string bytes = message(kdb::MessageType::Response, table(AllTypes));
  std::string copy = bytes;
  const auto read = [](const std::string &message) {
    return kdb::readMessage({reinterpret_cast<const std::byte *>(message.data()), message.size()});
  };
  const Table copied = kdb::toTable("t", read(copy), nullptr);
  copy.assign(copy.size(), '\x55');
  auto kept = std::make_shared<std::string>(bytes);
  const Table borrowed = kdb::toTable("t", read(*kept), kept);
  kept.reset();
  ASSERT_EQ(typesOf(copied), typesOf(borrowed));
  for (const Table::Column &each : borrowed.columns()) {
    EXPECT_EQ(column(copied, each.name), column(borrowed, each.name)) << each.name;
  }
  EXPECT_EQ(column(copied, "j"), "10 -20 30");
  EXPECT_EQ(column(copied, "s"), "a - ccc");
  const std::byte *j = copied.cells<int64_t>(size_t(copied.find("j"))).data();
  const std::byte *f = copied.cells<double>(size_t(copied.find("f"))).data();
  EXPECT_NE(f - j, 6 + 3 * 8);
}

// queryNow() with keep: the answer is in the string kept, which the link lets go with what q sent after it, and the
// link reads on into a new string; a compressed answer is in the string the link expands it into
TEST(KdbTable, KeptAnswers) {
  FakeQ q({{"seven", [](kdb::Writer &writer) { writer.atom(Type::Long, int64_t(7)); }},
           {"ids", table({{"id", longs(std::vector<int64_t>(1000, 5))}})}});
  kdb::Link link(netio::resolve(q.address()), "", 1 << 20);
  link.connectNow(2s);
  const auto query = [&](const std::string &text, std::shared_ptr<const std::string> &kept) {
    std::string request;
    kdb::Writer writer(request);
    writer.begin(kdb::MessageType::Sync);
    writer.chars(text);
    writer.end();
    return link.queryNow(request, 2s, &kept);
  };
  std::shared_ptr<const std::string> kept;
  q.trailing = true;
  const kdb::Object seven = query("seven", kept);
  q.trailing = false;
  ASSERT_NE(kept, nullptr);
  EXPECT_EQ(seven.at<int64_t>(0), 7);
  EXPECT_GE(seven.data(), reinterpret_cast<const std::byte *>(kept->data()));
  EXPECT_LT(seven.data(), reinterpret_cast<const std::byte *>(kept->data() + kept->size()));

  q.compressed = true;
  std::shared_ptr<const std::string> expanded;
  const kdb::Object ids = query("ids", expanded);
  EXPECT_EQ(seven.at<int64_t>(0), 7) << "the first answer still kept";
  ASSERT_NE(expanded, nullptr);
  EXPECT_EQ(ids.size(), 1000u);
  EXPECT_GE(ids.data(), reinterpret_cast<const std::byte *>(expanded->data()));
  EXPECT_LT(ids.data(), reinterpret_cast<const std::byte *>(expanded->data() + expanded->size()));
  q.compressed = false;
  std::shared_ptr<const std::string> again;
  EXPECT_EQ(query("seven", again).at<int64_t>(0), 7) << "the link reads on, into new strings";
}

// A keyed table: the columns of its keys, then those of its values
TEST(KdbTable, Keyed) {
  for (const bool sorted : {false, true}) { // sorted: q's attribute s, a dict of type 127
    SCOPED_TRACE(sorted);
    FakeQ q({{"fees", keyed({{"venue", syms({"XLON", "XNYS"})}, {"side", items<char>(Type::Char, {'b', 's'})}},
                            {{"fee", floats({1.5, 2})}, {"max", longs({5, NullJ})}}, sorted)}});
    Loaded loaded("[{ name: fees, kdb: fees, address: " + q.address() + " }]");
    const Table &t = loaded.table("fees");
    EXPECT_EQ(typesOf(t), "venue:string side:string fee:float max:int");
    EXPECT_EQ(column(t, "venue"), "XLON XNYS");
    EXPECT_EQ(column(t, "side"), "b s");
    EXPECT_EQ(column(t, "fee"), "1.5 2");
    EXPECT_EQ(column(t, "max"), "5 -");
  }
}

// An answer that q compressed: the table keeps the message it expands to
TEST(KdbTable, Compressed) {
  std::vector<int64_t> ids(10'000);
  for (size_t i = 0; i < ids.size(); ++i) {
    ids[i] = int64_t(i % 10);
  }
  FakeQ q({{"ids", table({{"id", longs(ids)}, {"name", syms(std::vector<std::string>(ids.size(), "same"))}})}});
  q.compressed = true;
  Loaded loaded("[{ name: t, kdb: ids, address: " + q.address() + " }]");
  const Table &t = loaded.table();
  ASSERT_EQ(t.size(), ids.size());
  const size_t id = size_t(t.find("id"));
  const size_t name = size_t(t.find("name"));
  for (size_t row = 0; row < ids.size(); ++row) {
    ASSERT_EQ(t.integer(row, id), ids[row]) << row;
    ASSERT_EQ(t.text(row, name), "same") << row;
  }
}

// The options of the format, and the table read after the others of the config: its columns renamed, converted
TEST(KdbTable, Options) {
  FakeQ q({{"select from fees", table({{"venue", syms({"XLON"})}, {"fee", longs({2})}})}}, "nn:secret");
  Loaded loaded("[{ name: t, kdb: select from fees, address: " + q.address() +
                ", user: nn, password: secret, timeout: 2s, columns: { name: venue }, types: { fee: float } }]");
  EXPECT_EQ(typesOf(loaded.table()), "name:string fee:float");
  EXPECT_EQ(column(loaded.table(), "fee"), "2");
  EXPECT_EQ(q.logins(), 1u);
}

// The errors: of the config, of the connection, of q, and of an answer that a table doesn't take
TEST(KdbTable, Errors) {
  FakeQ q({{"atom", [](kdb::Writer &writer) { writer.atom(Type::Long, int64_t(7)); }},
           {"guids", table({{"g", empty(Type::Guid)}})},
           {"months", table({{"m", items<int32_t>(Type::Month, {1})}})},
           {"lists", table({{"l", list({longs({1})})}})},
           {"late", table({{"p", items<int64_t>(Type::Timestamp, {std::numeric_limits<int64_t>::max() - 1})}})},
           {"early", table({{"d", items<int32_t>(Type::Date, {-200'000})}})},
           {"far", table({{"z", items<double>(Type::Datetime, {1e9})}})},
           {"fine", table({{"a", longs({1})}})}},
          "nn:secret");
  const auto load = [&](const std::string &entry) {
    return errorOf([&] { Loaded loaded("[{ name: t, " + entry + " }]"); });
  };
  const std::string at = ", address: " + q.address() + ", user: nn, password: secret";
  EXPECT_TRUE(contains(load("kdb: [fine]" + at), "kdb: a query of q, e.g. \"select from fees\""));
  EXPECT_TRUE(contains(load("kdb: fine"), "address"));
  EXPECT_TRUE(contains(load("kdb: fine, address: " + q.address() + ", password: secret"), "password: with a user"));
  EXPECT_TRUE(contains(load("kdb: fine" + at + ", other: 1"), "unknown key other in table t"));
  EXPECT_TRUE(
      contains(load("kdb: atom" + at), "kdb+ " + q.address() + ": the answer of atom: q's type -7, not a table"));
  EXPECT_TRUE(contains(load("kdb: none" + at), "kdb+ " + q.address() + ": 'none"));
  EXPECT_TRUE(contains(load("kdb: guids" + at),
                       "the answer of guids: row 0, column g: q's type 2, which no column of a table takes"));
  EXPECT_TRUE(contains(load("kdb: months" + at), "row 0, column m: q's type 13, which no column of a table takes"));
  EXPECT_TRUE(contains(load("kdb: lists" + at), "row 0, column l: a list of other things than strings"));
  EXPECT_TRUE(contains(load("kdb: late" + at), "row 0, column p: a time out of the years 1678 to 2261"));
  EXPECT_TRUE(contains(load("kdb: early" + at), "row 0, column d: a time out of the years 1678 to 2261"));
  EXPECT_TRUE(contains(load("kdb: far" + at), "row 0, column z: a time out of the years 1678 to 2261"));
  EXPECT_EQ(load("kdb: fine" + at), "no error");

  const size_t logins = q.logins();
  EXPECT_TRUE(contains(load("kdb: fine, address: " + q.address() + ", user: nn, password: wrong"), "kdb+ "));
  EXPECT_EQ(q.logins(), logins) << "refused";
  q.mute = true;
  EXPECT_TRUE(contains(load("kdb: fine" + at + ", timeout: 50ms"), "no response after 50 ms"));

  std::string closed; // a port that nothing listens to
  {
    const netio::Socket listener = netio::tcpListen(netio::resolve("127.0.0.1:0"));
    closed = "127.0.0.1:" + std::to_string(netio::portOf(listener.localAddress()));
  }
  EXPECT_TRUE(contains(load("kdb: fine, address: " + closed), "kdb+ " + closed));
}
