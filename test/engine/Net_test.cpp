#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/LatencyMonitorNode.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/Registry.hpp>

#include "../../src/engine/NetIo.hpp"
#include "../../src/engine/NetQuic.hpp"
#include "../TestCerts.hpp"
#include "test_msgs.hpp"


#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

using namespace native::engine;
using namespace test_msgs;
using namespace std::chrono_literals;

namespace {

ConfigValue strings(std::initializer_list<const char *> items) {
  ConfigValue list = ConfigValue::list();
  for (const char *item : items) {
    list.push(item);
  }
  return list;
}

ConfigValue node(const char *type, const char *name, const char *thread = nullptr, ConfigValue params = {}) {
  ConfigValue entry = ConfigValue::map();
  entry.setLocation(std::string("test.yaml:") + name);
  entry.set("type", type);
  entry.set("name", name);
  if (thread != nullptr) {
    entry.set("thread", thread);
  }
  if (!params.isNull()) {
    entry.set("params", std::move(params)).setLocation(std::string("test.yaml:") + name + ".params");
  }
  return entry;
}

std::string errorOf(auto &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    std::string text = e.what();
    try {
      std::rethrow_if_nested(e);
    } catch (const std::exception &nested) {
      text += " / " + std::string(nested.what());
    }
    return text;
  }
  return "no error";
}

bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout = 5000ms) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

/// Publishes Orders and Book, on symbols of the table main
class NetFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _orders = registerMsg<OrderMsg, MainSymbol>("Orders");
    _book = registerMsg<BookMsg, MainSymbol>("Book", {4, 2});
    _bigBook = registerMsg<BookMsg, MainSymbol>("BigBook", {8192, 2}); // larger than a datagram
  }
  SymbolId symbol(const char *name) { return engine().getSymbolTable<MainSymbol>().getIndex(MainSymbol::of(name)); }
  void order(const char *symbolName, uint64_t id) {
    OrderMsg msg{};
    msg.orderId = id;
    msg.price = int64_t(id) * 10;
    msg.qty = uint32_t(id % 100);
    EXPECT_EQ(_orders.publish(symbol(symbolName), msg), PublishResult::Ok);
  }
  void book(const char *symbolName, uint32_t levels) {
    MsgBuffer<BookMsg> book(4, 2);
    book->seq = levels;
    for (uint32_t i = 0; i < levels; ++i) {
      *book->levels().push() = {int64_t(100 + i), i + 1, 0};
    }
    EXPECT_EQ(_book.publish(symbol(symbolName), *book), PublishResult::Ok);
  }
  void bigBook(const char *symbolName, uint32_t levels) {
    MsgBuffer<BookMsg> book(8192, 2);
    for (uint32_t i = 0; i < levels; ++i) {
      *book->levels().push() = {int64_t(100 + i), i + 1, 0};
    }
    EXPECT_EQ(_bigBook.publish(symbol(symbolName), *book), PublishResult::Ok);
  }

private:
  Publisher _orders, _book, _bigBook;
};

/// Receives Orders (as version 2) and Book, on the thread of the network subscriber
class CollectorNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<OrderV2Msg, MainSymbol, &CollectorNode::onOrder>(*this, "Orders");
    engine().subscribeMsg<BookMsg, MainSymbol, &CollectorNode::onBook>(*this, "Book");
  }
  void onOrder(SymbolId symbol, const OrderV2Msg &msg) {
    while (hold.load()) { // the test stops the I/O thread of the subscriber
      holding = true;
      std::this_thread::sleep_for(1ms);
    }
    std::lock_guard lock(mutex);
    last[symbolName(symbol)] = msg.orderId;
    orders.push_back(symbolName(symbol) + ":" + std::to_string(msg.orderId) + ":" + std::to_string(msg.price) + ":" +
                     std::to_string(msg.flags));
  }
  void onBook(SymbolId symbol, const BookMsg &msg) {
    std::lock_guard lock(mutex);
    std::string text = symbolName(symbol) + ":";
    for (const BookLevel &level : msg.levels()) {
      text += std::to_string(level.price) + "x" + std::to_string(level.qty) + " ";
    }
    books.push_back(text);
  }
  size_t orderCount() {
    std::lock_guard lock(mutex);
    return orders.size();
  }
  SymbolTable<MainSymbol> table() { return engine().getSymbolTable<MainSymbol>(); }
  std::string symbolName(SymbolId symbol) {
    const MainSymbol *found = table().get(symbol);
    return found == nullptr ? std::string("-") : std::string(found->nameView());
  }

  uint64_t lastOf(const std::string &symbol) {
    std::lock_guard lock(mutex);
    auto it = last.find(symbol);
    return it == last.end() ? 0 : it->second;
  }

  std::mutex mutex;
  std::vector<std::string> orders, books;
  std::map<std::string, uint64_t> last; // the last orderId of each symbol
  std::atomic<bool> hold{false}, holding{false};
};

/// Checks the BigBook messages it gets: the levels of NetFeedNode::bigBook(), on the thread of the network subscriber
class BigBookNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<BookMsg, MainSymbol, &BigBookNode::onBook>(*this, "BigBook"); }
  void onBook(SymbolId, const BookMsg &msg) {
    uint32_t i = 0;
    for (const BookLevel &level : msg.levels()) {
      if (level.price != int64_t(100 + i) || level.qty != i + 1) {
        wrong.fetch_add(1);
      }
      ++i;
    }
    std::lock_guard lock(mutex);
    levels.push_back(i);
  }
  std::vector<uint32_t> received() {
    std::lock_guard lock(mutex);
    return levels;
  }
  std::mutex mutex;
  std::vector<uint32_t> levels; // of each book
  std::atomic<uint64_t> wrong{0};
};

/// Keeps the LatencyMsg it gets, on the thread of the LatencyMonitor
class LatencyCollectorNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<LatencyMsg, NoSymbol, &LatencyCollectorNode::onLatency>(*this, "Latency");
  }
  void onLatency(SymbolId, const LatencyMsg &msg) {
    std::lock_guard lock(mutex);
    messages.push_back(msg);
  }
  uint64_t count() {
    std::lock_guard lock(mutex);
    uint64_t total = 0;
    for (const LatencyMsg &msg : messages) {
      total += msg.count;
    }
    return total;
  }
  std::mutex mutex;
  std::vector<LatencyMsg> messages;
};

/// A symbol type of two levels: the feed adds names, another node fills the rest
struct NetStockSym {
  NN_SYM("net.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

/// A third level, for processes whose tables are of different levels
struct NetOptionSym {
  NN_SYM("net.Option", 1)
  NetStockSym h;
  int64_t strike;
};

Registry &registry(bool withV2) {
  const auto make = [](bool v2) {
    Registry r;
    r.addSymbol<NetOptionSym>(); // and its parents
    r.addMessage<OrderMsg>();
    if (v2) {
      r.addMessage<OrderV2Msg>();
    }
    r.addMessage<BookMsg>();
    r.addNode("NetFeedNode", nodeFactory<NetFeedNode>());
    r.addNode("CollectorNode", nodeFactory<CollectorNode>());
    r.addNode("BigBookNode", nodeFactory<BigBookNode>());
    r.addNode("LatencyCollectorNode", nodeFactory<LatencyCollectorNode>());
    return r;
  };
  static Registry v1 = make(false), v2 = make(true);
  return withV2 ? v2 : v1;
}

template <typename T> T &nodeOf(Engine &engine, const char *name) { return *dynamic_cast<T *>(engine.findNode(name)); }

// io: the mode of the node's thread, which Sender and Receiver move to the threads; nullptr for none
ConfigValue publisherParams(const char *addressKey, const std::string &address, const char *io) {
  ConfigValue params = ConfigValue::map();
  params.set(addressKey, address);
  params.set("messages", strings({"Orders", "Book"}));
  params.set("symbols", "main");
  if (io != nullptr) {
    params.set("io", io);
  }
  return params;
}

ConfigValue subscriberParams(const char *addressKey, const std::string &address, const char *io) {
  ConfigValue params = ConfigValue::map();
  params.set(addressKey, address);
  ConfigValue &messages = params.set("messages", ConfigValue::map());
  messages.set("Orders", "trading.Order");
  ConfigValue &book = messages.set("Book", ConfigValue::map());
  book.set("type", "md.Book");
  ConfigValue &capacities = book.set("capacities", ConfigValue::list());
  capacities.push(int64_t(4));
  capacities.push(int64_t(2));
  params.set("symbols", "main");
  if (io != nullptr) {
    params.set("io", io);
  }
  return params;
}

/// The io of the params as the mode of the node's thread (thread if the entry has none)
ConfigValue onThread(Engine &engine, const ConfigValue &entry, const char *thread) {
  ConfigValue moved = ConfigValue::map();
  for (const std::string &key : entry.keys()) {
    if (key != "params") {
      moved.set(key, entry[key]);
    }
  }
  if (!entry.has("thread")) {
    moved.set("thread", thread);
  }
  ConfigValue &params = moved.set("params", ConfigValue::map());
  ThreadOptions options;
  for (const std::string &key : entry["params"].keys()) {
    if (key == "io") {
      options.mode = entry["params"][key].asString() == "busy" ? ThreadMode::Busy : ThreadMode::Libuv;
    } else {
      params.set(key, entry["params"][key]);
    }
  }
  engine.setThreadOptions(moved["thread"].asString(), options);
  return moved;
}

/// The publishing process
struct Sender {
  explicit Sender(ConfigValue publisher,
                  const std::function<void(Engine &)> &setup = {},
                  uint64_t symbols = 16,
                  const char *symbolType = "main")
      : engine(registry(false)) {
    engine.addSymbolTable(symbolType, symbols);
    engine.addNode(node("NetFeedNode", "feed", "feed"));
    engine.addNode(onThread(engine, publisher, "io")); // not the thread that publishes
    if (setup) {
      setup(engine);
    }
    engine.start();
  }
  NetFeedNode &feed() { return nodeOf<NetFeedNode>(engine, "feed"); }
  Engine engine;
};

/// The subscribing process: its table has another symbol first, so the indexes differ
struct Receiver {
  explicit Receiver(ConfigValue subscriber,
                    const std::function<void(Engine &)> &setup = {},
                    uint64_t symbols = 16,
                    const char *symbolType = "main")
      : engine(registry(true)) {
    engine.addSymbolTable(symbolType, symbols);
    engine.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("OTHER"));
    engine.addNode(onThread(engine, subscriber, "net"));
    engine.addNode(node("CollectorNode", "collector", "net")); // called by the subscriber's thread
    if (setup) {
      setup(engine);
    }
    engine.start();
  }
  CollectorNode &collector() { return nodeOf<CollectorNode>(engine, "collector"); }
  Engine engine;
};

class NetModes : public testing::TestWithParam<const char *> {};

/// A tls param: {cert: file of the test certificates, ...}, the files made by the build
ConfigValue tlsOf(std::initializer_list<std::pair<const char *, const char *>> files) {
  ConfigValue tls = ConfigValue::map();
  for (const auto &[key, file] : files) {
    tls.set(key, key == std::string_view("serverName") ? std::string(file) : testCert(file));
  }
  return tls;
}

/// A TcpPublisher with the tls param, and a TcpSubscriber with its own, connecting again every 50 ms
struct TlsPair {
  TlsPair(const ConfigValue &publisherTls, const ConfigValue &subscriberTls, const char *io) {
    ConfigValue out = publisherParams("listen", "127.0.0.1:0", io);
    if (!publisherTls.isNull()) {
      out.set("tls", publisherTls);
    }
    sender = std::make_unique<Sender>(node("TcpPublisher", "out", nullptr, out));
    ConfigValue in = subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher().port()), io);
    in.set("reconnect", "50ms");
    if (!subscriberTls.isNull()) {
      in.set("tls", subscriberTls);
    }
    receiver = std::make_unique<Receiver>(node("TcpSubscriber", "in", "net", in));
  }
  ~TlsPair() {
    receiver.reset();
    sender.reset();
  }
  TcpPublisherNode &publisher() { return nodeOf<TcpPublisherNode>(sender->engine, "out"); }
  TcpSubscriberNode &subscriber() { return nodeOf<TcpSubscriberNode>(receiver->engine, "in"); }
  std::unique_ptr<Sender> sender;
  std::unique_ptr<Receiver> receiver;
};

/// A UdpPublisher with the quic param, and a UdpSubscriber with its own, connecting again every 50 ms
struct QuicPair {
  QuicPair(const ConfigValue &publisherQuic,
           const ConfigValue &subscriberQuic,
           const char *io,
           const std::function<void(ConfigValue &, ConfigValue &)> &more = {},
           uint64_t symbols = 16,
           const std::function<void(Engine &)> &receiverSetup = {}) {
    ConfigValue out = publisherParams("address", "127.0.0.1:0", io);
    out.set("quic", publisherQuic);
    ConfigValue in = subscriberParams("address", "127.0.0.1:0", io);
    in.set("quic", subscriberQuic);
    in.set("reconnect", "50ms");
    if (more) {
      more(out, in);
    }
    sender = std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, out), nullptr, symbols);
    in.set("address", "127.0.0.1:" + std::to_string(publisher().port()));
    receiver = std::make_unique<Receiver>(node("UdpSubscriber", "in", "net", in), receiverSetup, symbols + 1);
  }
  ~QuicPair() {
    receiver.reset();
    sender.reset();
  }
  UdpPublisherNode &publisher() { return nodeOf<UdpPublisherNode>(sender->engine, "out"); }
  UdpSubscriberNode &subscriber() { return nodeOf<UdpSubscriberNode>(receiver->engine, "in"); }
  /// The messages published before go to no subscriber
  bool connected() {
    return waitFor([&] { return subscriber().connected() && publisher().clients() == 1; });
  }
  std::unique_ptr<Sender> sender;
  std::unique_ptr<Receiver> receiver;
};

} // namespace

// QUIC: the messages in datagrams, encrypted; the subscriber verifies the publisher's certificate, and with clientCa
// the publisher verifies the subscriber's
TEST_P(NetModes, Quic) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  struct Case {
    const char *name;
    ConfigValue publisher, subscriber;
  };
  const Case cases[] = {
      {"server certificate", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}})},
      {"client certificates", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}, {"clientCa", "client-ca.pem"}}),
       tlsOf({{"ca", "cert.pem"}, {"cert", "client-cert.pem"}, {"key", "client-key.pem"}})},
  };
  for (const Case &test : cases) {
    SCOPED_TRACE(test.name);
    QuicPair pair(test.publisher, test.subscriber, GetParam());
    ASSERT_NE(pair.publisher().port(), 0);
    ASSERT_TRUE(pair.connected());
    pair.sender->feed().order("MSFT", 1);
    for (uint64_t i = 2; i <= 100; ++i) {
      pair.sender->feed().order(i % 2 == 0 ? "AAPL" : "MSFT", i);
    }
    pair.sender->feed().book("AAPL", 3);
    CollectorNode &collector = pair.receiver->collector();
    ASSERT_TRUE(waitFor([&] { return collector.orderCount() == 100 && collector.books.size() == 1; }))
        << pair.subscriber().received() << " received, " << pair.subscriber().gaps() << " gaps";
    {
      std::lock_guard lock(collector.mutex);
      EXPECT_EQ(collector.orders.back(), "AAPL:100:1000:7");
      EXPECT_EQ(collector.books.front(), "AAPL:100x1 101x2 102x3 ");
    }
    EXPECT_EQ(pair.subscriber().gaps(), 0u);
    EXPECT_EQ(pair.subscriber().invalidDatagrams(), 0u);
    EXPECT_EQ(pair.subscriber().connections(), 1u);
    EXPECT_EQ(pair.publisher().refusedClients(), 0u);
    EXPECT_EQ(pair.publisher().lostDatagrams(), 0u);
    EXPECT_NE(pair.publisher().describe().find("; QUIC"), std::string::npos) << pair.publisher().describe();
  }
}

// Handshakes that fail: the subscriber never counts a connection, receives nothing, and tries again; the publisher
// counts the refusals
TEST(Net, QuicRefused) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  const ConfigValue server = tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}});
  const ConfigValue clientsOnly = tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}, {"clientCa", "client-ca.pem"}});
  struct Case {
    const char *name;
    ConfigValue publisher, subscriber;
  };
  const Case cases[] = {
      {"no client certificate", clientsOnly, tlsOf({{"ca", "cert.pem"}})},
      {"untrusted client certificate", clientsOnly,
       tlsOf({{"ca", "cert.pem"}, {"cert", "untrusted-cert.pem"}, {"key", "untrusted-key.pem"}})},
      {"expired client certificate", clientsOnly,
       tlsOf({{"ca", "cert.pem"}, {"cert", "expired-client-cert.pem"}, {"key", "expired-client-key.pem"}})},
      {"expired server certificate", tlsOf({{"cert", "expired-cert.pem"}, {"key", "expired-key.pem"}}),
       tlsOf({{"ca", "expired-cert.pem"}})},
      {"server certificate not valid yet", tlsOf({{"cert", "future-cert.pem"}, {"key", "future-key.pem"}}),
       tlsOf({{"ca", "future-cert.pem"}})},
      {"untrusted server certificate", server, tlsOf({{"ca", "client-ca.pem"}})},
      {"another server name", server, tlsOf({{"ca", "cert.pem"}, {"serverName", "other.example"}})},
  };
  for (const Case &test : cases) {
    SCOPED_TRACE(test.name);
    QuicPair pair(test.publisher, test.subscriber, "libuv");
    ASSERT_TRUE(waitFor([&] { return pair.publisher().refusedClients() >= 2; })) << "refused, and refused again";
    pair.sender->feed().order("AAPL", 1);
    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(pair.subscriber().connected());
    EXPECT_EQ(pair.subscriber().connections(), 0u);
    EXPECT_EQ(pair.subscriber().received(), 0u);
    EXPECT_EQ(pair.publisher().clients(), 0u);
  }
}

// A subscriber that stops reading loses the datagrams (QUIC doesn't send them again), then gets the latest values
// on a stream of the connection
TEST_P(NetModes, QuicRecovers) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  QuicPair pair(tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), GetParam(),
                [](ConfigValue &out, ConfigValue &in) {
                  out.set("recovery", true);
                  out.set("heartbeat", "20ms");
                  in.set("recover", true);
                  in.set("receiveBuffer", 4096); // the system drops what the stopped subscriber doesn't read
                });
  UdpPublisherNode &publisher = pair.publisher();
  UdpSubscriberNode &in = pair.subscriber();
  ASSERT_EQ(publisher.recoveryPort(), publisher.port());
  CollectorNode &collector = pair.receiver->collector();
  ASSERT_TRUE(pair.connected());
  pair.sender->feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));

  collector.hold = true;
  pair.sender->feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return collector.holding.load(); }));
  const char *symbols[] = {"AAPL", "MSFT", "IBM"};
  uint64_t id = 2;
  for (int i = 0; i < 30000; ++i) { // more than the publisher keeps for a subscriber: 1 MiB
    ++id;
    pair.sender->feed().order(symbols[id % 3], id);
  }
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == id; }));
  collector.hold = false;
  ASSERT_TRUE(waitFor([&] {
    return in.recoveries() >= 1 && collector.lastOf("AAPL") >= id - 2 && collector.lastOf("MSFT") >= id - 2 &&
           collector.lastOf("IBM") >= id - 2;
  })) << in.received()
      << " received, " << in.gaps() << " gaps, " << in.conflated() << " conflated, " << publisher.lostDatagrams()
      << " lost datagrams";
  EXPECT_GT(in.gaps(), 0u);
  EXPECT_GE(publisher.recoveries(), 1u);
  EXPECT_TRUE(in.connected()) << "the same connection";
  EXPECT_EQ(in.connections(), 1u);
  std::lock_guard lock(collector.mutex);
  std::map<std::string, uint64_t> seen;
  for (const std::string &order : collector.orders) {
    const std::string symbol = order.substr(0, order.find(':'));
    const uint64_t orderId = std::stoull(order.substr(symbol.size() + 1));
    EXPECT_GT(orderId, seen[symbol]) << order;
    seen[symbol] = orderId;
  }
}

// QUIC: an announcement larger than what may wait for a subscriber (1 MiB) goes in slices as the connection takes
// them. Whole, it was dropped as too far behind, and announced again, forever: the live messages were lost with it.
TEST(Net, QuicAnnouncementInSlices) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  // Datagrams are not sent again: a network that loses them (here a small receive buffer, on Linux CI the slow ASan
  // build) makes gaps, which the subscriber counts. What the slices must avoid are the datagrams that the publisher
  // drops itself, because the announcement fills the connection.
  constexpr uint64_t Symbols = 20000; // their Symbol frames: more than 1 MiB
  QuicPair pair(
      tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), "libuv",
      [](ConfigValue &out, ConfigValue &in) {
        out.set("announce", "300ms");
        out.set("capacity", 4096);
        in.set("receiveBuffer", 32768);
      },
      Symbols);
  UdpPublisherNode &publisher = pair.publisher();
  UdpSubscriberNode &in = pair.subscriber();
  ASSERT_TRUE(pair.connected());
  // Received, lost on the way (gaps, the heartbeat shows the last ones), or before their Symbol frame (dropped)
  const auto accounted = [&] { return in.received() + in.gaps() + in.dropped(); };
  const auto counts = [&] {
    return std::to_string(in.received()) + " received, " + std::to_string(in.gaps()) + " in gaps, " +
           std::to_string(in.dropped()) + " dropped, " + std::to_string(publisher.lostDatagrams()) +
           " datagrams lost by the publisher";
  };
  for (uint64_t i = 0; i < Symbols; ++i) { // in batches that the connection takes: nothing waits 1 MiB
    pair.sender->feed().order(("S" + std::to_string(i)).c_str(), i + 1);
    if (i % 500 == 499) {
      ASSERT_TRUE(waitFor([&] { return accounted() == i + 1; }, 10000ms)) << counts();
    }
  }
  ASSERT_TRUE(waitFor([&] { return accounted() == Symbols; }, 10000ms)) << counts();
  ASSERT_EQ(publisher.lostDatagrams(), 0u) << counts();
  std::this_thread::sleep_for(1s); // 3 announcements
  for (uint64_t i = 0; i < 10; ++i) {
    pair.sender->feed().order("S0", Symbols + 1 + i);
  }
  ASSERT_TRUE(waitFor([&] { return accounted() == Symbols + 10; }, 5000ms)) << counts();
  EXPECT_EQ(publisher.lostDatagrams(), 0u) << counts();
}

// The publisher starts again on the same port: the subscriber connects again, and its sequence starts again
TEST(Net, QuicReconnects) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  QuicPair pair(tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), "libuv");
  ASSERT_TRUE(pair.connected());
  pair.sender->feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return pair.subscriber().received() == 1; }));
  const uint16_t port = pair.publisher().port();
  pair.sender.reset(); // closes the connection: the subscriber knows at once
  ASSERT_TRUE(waitFor([&] { return !pair.subscriber().connected(); }));
  ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(port), "libuv");
  out.set("quic", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}));
  pair.sender = std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, out));
  ASSERT_TRUE(pair.connected());
  pair.sender->feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return pair.subscriber().connections() == 2 && pair.subscriber().received() == 2; }))
      << pair.subscriber().connections() << " connections, " << pair.subscriber().received() << " received";
  EXPECT_EQ(pair.subscriber().gaps(), 0u) << "a new session";
}

// The subscriber acknowledges at most once a millisecond, not each datagram: a system call less on both sides for
// each message
TEST_P(NetModes, QuicAcknowledgesInBatches) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  QuicPair pair(tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), GetParam());
  ASSERT_TRUE(pair.connected());
  pair.sender->feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return pair.subscriber().received() == 1; }));
  const uint64_t before = pair.subscriber().packetsSent();
  const auto start = std::chrono::steady_clock::now();
  constexpr uint64_t Count = 500;
  for (uint64_t i = 2; i <= Count + 1; ++i) { // one datagram each: the next once this one arrived
    pair.sender->feed().order("AAPL", i);
    const auto end = std::chrono::steady_clock::now() + 5s;
    while (pair.subscriber().received() != i) { // not waitFor: its sleep would be longer than the interval
      ASSERT_LT(std::chrono::steady_clock::now(), end) << "message " << i;
      std::this_thread::yield();
    }
  }
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
  const uint64_t sent = pair.subscriber().packetsSent() - before;
  EXPECT_LE(sent, uint64_t(ms.count()) * 2 + 10) << Count << " datagrams in " << ms.count() << " ms";
  EXPECT_LT(sent, Count) << "in " << ms.count() << " ms";
  EXPECT_EQ(pair.subscriber().gaps(), 0u);
}

// A message larger than a datagram goes in Parts, each in a datagram: the subscriber puts them together
TEST(Net, QuicLargeMessages) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  QuicPair pair(
      tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), "libuv",
      [](ConfigValue &out, ConfigValue &in) {
        out.set("messages", strings({"Orders", "BigBook"}));
        out.set("capacity", 4096);
        ConfigValue messages = in["messages"];
        ConfigValue &bigBook = in.set("messages", std::move(messages)).set("BigBook", ConfigValue::map());
        bigBook.set("type", "md.Book");
        ConfigValue &capacities = bigBook.set("capacities", ConfigValue::list());
        capacities.push(int64_t(8192));
        capacities.push(int64_t(2));
      },
      16, [](Engine &engine) { engine.addNode(node("BigBookNode", "big", "net")); });
  ASSERT_TRUE(pair.connected());
  auto &big = nodeOf<BigBookNode>(pair.receiver->engine, "big");
  pair.sender->feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return pair.subscriber().received() == 1; }));
  pair.sender->feed().bigBook("AAPL", 200);  // 3.2 KB: 3 Parts
  pair.sender->feed().bigBook("MSFT", 8192); // 128 KB: about 100
  pair.sender->feed().bigBook("AAPL", 1);    // fits in a datagram
  pair.sender->feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return pair.subscriber().received() == 5; }))
      << pair.subscriber().received() << " received, " << pair.subscriber().gaps() << " gaps";
  EXPECT_EQ(big.received(), (std::vector<uint32_t>{200, 8192, 1}));
  EXPECT_EQ(big.wrong.load(), 0u);
  EXPECT_EQ(pair.publisher().lostDatagrams(), 0u);
  EXPECT_EQ(pair.publisher().sendError(), 0);
  EXPECT_EQ(pair.subscriber().gaps(), 0u);
  EXPECT_EQ(pair.subscriber().invalidDatagrams(), 0u);
}

// TLS: the subscriber verifies the publisher's certificate; with clientCa, the publisher verifies the subscriber's
TEST_P(NetModes, TcpTls) {
  struct Case {
    const char *name;
    ConfigValue publisher, subscriber;
  };
  const Case cases[] = {
      {"server certificate", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}})},
      {"client certificates", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}, {"clientCa", "client-ca.pem"}}),
       tlsOf({{"ca", "cert.pem"}, {"cert", "client-cert.pem"}, {"key", "client-key.pem"}})},
      {"server name", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}),
       tlsOf({{"ca", "cert.pem"}, {"serverName", "localhost"}})},
  };
  for (const Case &test : cases) {
    SCOPED_TRACE(test.name);
    TlsPair pair(test.publisher, test.subscriber, GetParam());
    ASSERT_TRUE(waitFor([&] { return pair.subscriber().connected() && pair.publisher().clients() == 1; }));
    for (uint64_t i = 1; i <= 100; ++i) {
      pair.sender->feed().order(i % 2 == 0 ? "AAPL" : "MSFT", i);
    }
    pair.sender->feed().book("AAPL", 3);
    CollectorNode &collector = pair.receiver->collector();
    ASSERT_TRUE(waitFor([&] { return collector.orderCount() == 100 && pair.subscriber().received() == 101; }))
        << pair.subscriber().received() << " received";
    {
      std::lock_guard lock(collector.mutex);
      EXPECT_EQ(collector.orders.back(), "AAPL:100:1000:7");
      EXPECT_EQ(collector.books.front(), "AAPL:100x1 101x2 102x3 ");
    }
    EXPECT_EQ(pair.subscriber().connections(), 1u);
    EXPECT_EQ(pair.publisher().refusedClients(), 0u);
    EXPECT_NE(pair.publisher().describe().find("; TLS"), std::string::npos) << pair.publisher().describe();
  }
}

/// A TCP connection to the port of this host, which sends what it is given and nothing else
nntest::TestSocket rawConnect(uint16_t port) {
  nntest::TestSocket socket = nntest::TestSocket::tcp(port);
  EXPECT_TRUE(socket);
  return socket;
}

// A client that doesn't speak TLS: refused at once if it sends something else, after handshakeTimeout if it sends
// nothing. Until then, the messages wait for it within maxClientBuffer.
TEST(Net, TcpTlsSilentClient) {
  ConfigValue params = publisherParams("listen", "127.0.0.1:0", "libuv");
  params.set("tls", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}));
  params.set("handshakeTimeout", "300ms");
  params.set("maxClientBuffer", 2000);
  Sender sender(node("TcpPublisher", "out", nullptr, params));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");

  nntest::TestSocket talker = rawConnect(publisher.port());
  ASSERT_EQ(talker.send("GET / HTTP/1.1\r\n\r\n"), 18);
  ASSERT_TRUE(waitFor([&] { return publisher.refusedClients() == 1; }));
  talker.close();

  nntest::TestSocket silent = rawConnect(publisher.port());
  ASSERT_TRUE(waitFor([&] { return publisher.clients() == 1; }));
  ASSERT_TRUE(waitFor([&] { return publisher.refusedClients() == 2 && publisher.clients() == 0; }))
      << "no handshake in 300ms";
  silent.close();

  // The messages that wait for the handshake count in maxClientBuffer
  params.set("handshakeTimeout", "1m");
  Sender patient(node("TcpPublisher", "out", nullptr, params));
  auto &waiting = nodeOf<TcpPublisherNode>(patient.engine, "out");
  nntest::TestSocket quiet = rawConnect(waiting.port());
  ASSERT_TRUE(waitFor([&] { return waiting.clients() == 1; }));
  for (uint64_t i = 1; i <= 100; ++i) {
    patient.feed().order("AAPL", i);
  }
  EXPECT_TRUE(waitFor([&] { return waiting.slowClients() == 1 && waiting.clients() == 0; }));
  EXPECT_EQ(waiting.refusedClients(), 0u);
  quiet.close();
}

// Handshakes that fail: the subscriber never counts a connection, receives nothing, and tries again; the publisher
// counts the refusals
TEST(Net, TcpTlsRefused) {
  const ConfigValue server = tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}});
  const ConfigValue clientsOnly = tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}, {"clientCa", "client-ca.pem"}});
  struct Case {
    const char *name;
    ConfigValue publisher, subscriber;
    bool counted; // by the publisher's refusedClients()
  };
  const Case cases[] = {
      {"no client certificate", clientsOnly, tlsOf({{"ca", "cert.pem"}}), true},
      {"untrusted client certificate", clientsOnly,
       tlsOf({{"ca", "cert.pem"}, {"cert", "untrusted-cert.pem"}, {"key", "untrusted-key.pem"}}), true},
      {"expired client certificate", clientsOnly,
       tlsOf({{"ca", "cert.pem"}, {"cert", "expired-client-cert.pem"}, {"key", "expired-client-key.pem"}}), true},
      {"expired server certificate", tlsOf({{"cert", "expired-cert.pem"}, {"key", "expired-key.pem"}}),
       tlsOf({{"ca", "expired-cert.pem"}}), true},
      {"server certificate not valid yet", tlsOf({{"cert", "future-cert.pem"}, {"key", "future-key.pem"}}),
       tlsOf({{"ca", "future-cert.pem"}}), true},
      {"untrusted server certificate", server, tlsOf({{"ca", "client-ca.pem"}}), true},
      {"another server name", server, tlsOf({{"ca", "cert.pem"}, {"serverName", "other.example"}}), true},
      {"a publisher without TLS", ConfigValue(), tlsOf({{"ca", "cert.pem"}}), false},
  };
  for (const Case &test : cases) {
    SCOPED_TRACE(test.name);
    TlsPair pair(test.publisher, test.subscriber, "libuv");
    if (test.counted) {
      ASSERT_TRUE(waitFor([&] { return pair.publisher().refusedClients() >= 2; })) << "refused, and refused again";
    } else {
      std::this_thread::sleep_for(300ms);
    }
    pair.sender->feed().order("AAPL", 1);
    std::this_thread::sleep_for(100ms);
    EXPECT_FALSE(pair.subscriber().connected());
    EXPECT_EQ(pair.subscriber().connections(), 0u);
    EXPECT_EQ(pair.subscriber().received(), 0u);
  }
}

// sendBuffer and receiveBuffer reach the sockets: a connection accepted gets the buffers of its listener. Each
// socket is compared with the same one without them: Linux reports twice the size asked, macOS rounds a connected
// TCP socket's to a multiple of the segment
TEST(Net, SocketBuffers) {
  namespace netio = native::engine::netio;
  constexpr int Size = 50000; // within Linux's limits (net.core.wmem_max and rmem_max, 212992 by default)
  const sockaddr_storage local = netio::resolve("127.0.0.1:0");
  // A client and the connection it was accepted as
  const auto pair = [&](netio::Buffers listen, netio::Buffers connect) {
    netio::Socket listener = netio::tcpListen(local, listen);
    netio::Socket client = netio::tcpConnect(netio::withPort(local, netio::portOf(listener.localAddress())), connect);
    netio::Socket accepted;
    EXPECT_TRUE(waitFor([&] { return bool(accepted = netio::tcpAccept(listener)); }));
    return std::pair{netio::buffersOf(client), netio::buffersOf(accepted)};
  };
  const auto [plainClient, plainAccepted] = pair({}, {});
  const auto [client, accepted] = pair({Size, Size}, {0, Size});
  const auto changed = [&](int size, int plain) {
    return size >= Size && size != plain ? testing::AssertionSuccess()
                                         : testing::AssertionFailure() << size << ", " << plain << " without";
  };
  EXPECT_TRUE(changed(client.receive, plainClient.receive));
  EXPECT_EQ(client.send, plainClient.send);
  EXPECT_TRUE(changed(accepted.send, plainAccepted.send));
  EXPECT_TRUE(changed(accepted.receive, plainAccepted.receive));
  const sockaddr_storage destination = netio::resolve("127.0.0.1:9");
  EXPECT_TRUE(changed(netio::buffersOf(netio::udpSender(destination, "", 1, Size)).send,
                      netio::buffersOf(netio::udpSender(destination, "", 1)).send));
}

TEST(Wire, Frames) {
  std::string out;
  wire::appendHello(out, 42, "feed");
  wire::appendName(out, 3, "Orders", msgInfo<OrderMsg>());
  MainSymbol aapl = MainSymbol::of("AAPL");
  wire::appendSymbol(out, 7, SymInfo<MainSymbol>, &aapl, sizeof(aapl));
  OrderMsg order{};
  order.orderId = 9;
  wire::appendMessage(out, 1, 3, 7, &order, sizeof(order));
  wire::appendHeartbeat(out, 1);
  EXPECT_EQ(out.size() % 8, 0u);

  std::vector<uint64_t> aligned(out.size() / 8);
  std::memcpy(aligned.data(), out.data(), out.size());
  const std::span<const std::byte> data(reinterpret_cast<const std::byte *>(aligned.data()), out.size());
  size_t offset = 0;
  wire::Frame frame;
  std::string error;
  ASSERT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Ok);
  wire::HelloView hello;
  ASSERT_TRUE(wire::readHello(frame, hello, error)) << error;
  EXPECT_EQ(hello.session, 42u);
  EXPECT_EQ(hello.publisher, "feed");
  ASSERT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Ok);
  wire::NameView name;
  ASSERT_TRUE(wire::readName(frame, name, error)) << error;
  EXPECT_EQ(name.text, "Orders");
  EXPECT_EQ(name.type, "trading.Order");
  EXPECT_EQ(name.name.nameId, 3u);
  EXPECT_EQ(name.name.fixedSize, sizeof(OrderMsg));
  ASSERT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Ok);
  wire::SymbolView symbol;
  ASSERT_TRUE(wire::readSymbol(frame, symbol, error)) << error;
  EXPECT_EQ(symbol.symbol.index, 7u);
  EXPECT_EQ(reinterpret_cast<const MainSymbol *>(symbol.record)->nameView(), "AAPL");
  ASSERT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Ok);
  EXPECT_EQ(frame.header.sequence, 1u);
  wire::MessageView message;
  ASSERT_TRUE(wire::readMessage(frame, message, error)) << error;
  EXPECT_EQ(reinterpret_cast<const OrderMsg *>(message.record)->orderId, 9u);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(message.record) % 8, 0u) << "records stay aligned";
  ASSERT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Ok);
  EXPECT_EQ(frame.header.kind, wire::Kind::Heartbeat);
  EXPECT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Incomplete) << "the end";

  // A frame cut in two, then a wrong size
  size_t at = 0;
  EXPECT_EQ(wire::readFrame(data.first(20), at, frame, error), wire::ReadResult::Incomplete);
  EXPECT_EQ(at, 0u);
  aligned[0] = 12; // size 12
  EXPECT_EQ(wire::readFrame(data, at, frame, error), wire::ReadResult::Invalid);
  EXPECT_EQ(error, "a frame of 12 bytes: from 16 to 64 MiB, a multiple of 8");
}

// The Hello has the levels of the publisher's symbol type, after its name, aligned to 8
TEST(Wire, HelloLevels) {
  const std::vector<SymbolLevel> levels = symbolLevels(symInfo<NetOptionSym>());
  std::string out(4096, '\xff');
  out.clear(); // the capacity stays, full of 0xff
  wire::appendHello(out, 42, "abc", 7, levels, 2);
  ASSERT_EQ(out.size(), 16 + 24 + 8 + 3 * 16);
  for (size_t i = 16 + 24 + 3; i < 16 + 24 + 8; ++i) {
    EXPECT_EQ(out[i], '\0') << "padding before the levels, byte " << i;
  }
  std::vector<uint64_t> aligned(out.size() / 8);
  const auto read = [&](wire::HelloView &hello, std::string &error) {
    std::memcpy(aligned.data(), out.data(), out.size());
    const std::span<const std::byte> data(reinterpret_cast<const std::byte *>(aligned.data()), out.size());
    size_t offset = 0;
    wire::Frame frame;
    EXPECT_EQ(wire::readFrame(data, offset, frame, error), wire::ReadResult::Ok);
    return wire::readHello(frame, hello, error);
  };
  wire::HelloView hello;
  std::string error;
  ASSERT_TRUE(read(hello, error)) << error;
  EXPECT_EQ(hello.publisher, "abc");
  EXPECT_EQ(hello.recoveryPort, 7u);
  ASSERT_EQ(hello.levelCount, 3u);
  EXPECT_EQ(hello.identity, 2u);
  EXPECT_EQ(hello.level(0).type, NetOptionSym::SYM_ID);
  EXPECT_EQ(hello.level(1).type, NetStockSym::SYM_ID);
  EXPECT_EQ(hello.level(1).size, sizeof(NetStockSym));
  EXPECT_EQ(hello.level(2).type, MainSymbol::SYM_ID);

  // Not valid: the identity past the levels, too many levels, levels past the end of the frame
  const auto set = [&](size_t at, auto value) { std::memcpy(out.data() + 16 + at, &value, sizeof(value)); };
  set(offsetof(wire::Hello, identity), uint32_t(3));
  EXPECT_FALSE(read(hello, error));
  EXPECT_EQ(error, "Hello frame with 3 symbol levels, identity 3: at most 16, and the identity one of them");
  set(offsetof(wire::Hello, identity), uint32_t(0));
  set(offsetof(wire::Hello, levels), uint16_t(17));
  EXPECT_FALSE(read(hello, error));
  set(offsetof(wire::Hello, levels), uint16_t(4));
  EXPECT_FALSE(read(hello, error));
  EXPECT_EQ(error, "Hello frame of 96 bytes, it needs 112");

  // An older publisher: none
  out.clear();
  wire::appendHello(out, 42, "abc");
  ASSERT_TRUE(read(hello, error)) << error;
  EXPECT_EQ(hello.levelCount, 0u);
}

// The bytes a frame adds after its body, up to a multiple of 8, are zeros: also in a buffer that held other bytes
// (the string grows without filling them first)
TEST(Wire, PaddingIsZero) {
  std::string out(4096, '\xff');
  out.clear(); // the capacity stays, full of 0xff
  const size_t capacity = out.capacity();
  const std::vector<uint64_t> record(4, 0x0101010101010101);
  struct Expected {
    size_t at, size, padding; // of each frame
  };
  std::vector<Expected> frames;
  const auto add = [&](size_t padding, const std::function<void()> &append) {
    const size_t at = out.size();
    append();
    frames.push_back({at, out.size() - at, padding});
  };
  add(5, [&] { wire::appendHello(out, 42, "abc"); });                       // 24 + 3 bytes
  add(5, [&] { wire::appendName(out, 3, "Orders", msgInfo<OrderMsg>()); }); // 32 + 6 + 13
  add(3, [&] { wire::appendSymbol(out, 7, SymInfo<MainSymbol>, record.data(), 5); });
  add(3, [&] { wire::appendMessage(out, 1, 3, 7, record.data(), 13); });
  add(0, [&] { wire::appendHeartbeat(out, 1); });
  add(0, [&] { wire::appendSnapshot(out); });
  std::string whole;
  wire::appendMessage(whole, 2, 3, 7, record.data(), 32); // 64 bytes, in Parts of 16
  add(0, [&] {
    wire::appendPart(out, 1, std::span(reinterpret_cast<const std::byte *>(whole.data()), whole.size()), 0, 48);
  });
  ASSERT_EQ(out.capacity(), capacity) << "the same buffer";
  for (const Expected &frame : frames) {
    SCOPED_TRACE(frame.at);
    EXPECT_EQ(frame.size % 8, 0u);
    wire::Header header;
    std::memcpy(&header, out.data() + frame.at, sizeof(header));
    EXPECT_EQ(header.size, frame.size);
    for (size_t i = frame.size - frame.padding; i < frame.size; ++i) {
      EXPECT_EQ(out[frame.at + i], '\0') << "byte " << i << " of " << frame.size;
    }
  }
}

// Appending grows the buffer by doubling it, as resize() does: not by the size of each frame
TEST(Wire, GrowsGeometrically) {
  std::string out;
  const std::vector<uint64_t> record(4, 0);
  size_t capacity = out.capacity(), grown = 0;
  for (uint64_t i = 0; i < 100000; ++i) { // 6.4 MB
    wire::appendMessage(out, i + 1, 0, 0, record.data(), 32);
    if (out.capacity() != capacity) {
      capacity = out.capacity();
      ++grown;
    }
  }
  EXPECT_LT(grown, 40u);
}

// A frame larger than a datagram, in Parts of at most 200 bytes: each piece aligned, together the frame
TEST(Wire, Parts) {
  std::vector<uint64_t> record(125, 0x0102030405060708);
  std::string whole;
  wire::appendMessage(whole, 5, 0, 7, record.data(), 1000); // 1032 bytes
  ASSERT_EQ(whole.size(), 1032u);
  const std::span<const std::byte> frameBytes(reinterpret_cast<const std::byte *>(whole.data()), whole.size());
  std::string out;
  uint32_t offset = 0;
  size_t parts = 0;
  while (offset < whole.size()) {
    const size_t before = out.size();
    offset += wire::appendPart(out, 9, frameBytes, offset, 200);
    EXPECT_LE(out.size() - before, 200u);
    ++parts;
  }
  EXPECT_EQ(parts, 7u); // 168 bytes in each: (200 - 32) rounded down to 8

  std::vector<uint64_t> aligned(out.size() / 8);
  std::memcpy(aligned.data(), out.data(), out.size());
  const std::span<const std::byte> data(reinterpret_cast<const std::byte *>(aligned.data()), out.size());
  std::string together, error;
  size_t at = 0;
  wire::Frame frame;
  while (wire::readFrame(data, at, frame, error) == wire::ReadResult::Ok) {
    ASSERT_EQ(frame.header.kind, wire::Kind::Part);
    wire::PartView part;
    ASSERT_TRUE(wire::readPart(frame, part, error)) << error;
    EXPECT_EQ(part.part.id, 9u);
    EXPECT_EQ(part.part.total, 1032u);
    EXPECT_EQ(part.part.offset, together.size());
    together.append(reinterpret_cast<const char *>(part.bytes.data()), part.bytes.size());
  }
  EXPECT_EQ(together, whole);

  // A Part that doesn't fit in its frame
  const auto partOf = [](uint32_t total, uint32_t offset, size_t bytes) {
    std::vector<uint64_t> frame((16 + 16 + bytes) / 8);
    const wire::Header header{uint32_t(frame.size() * 8), wire::Kind::Part, 0, 0};
    const wire::Part part{1, total, offset};
    std::memcpy(frame.data(), &header, sizeof(header));
    std::memcpy(frame.data() + 2, &part, sizeof(part));
    return frame;
  };
  for (const auto &[total, partOffset, bytes, message] :
       std::vector<std::tuple<uint32_t, uint32_t, size_t, std::string>>{
           {1028, 0, 8, "Part frame of a frame of 1028 bytes at 0"},
           {1032, 1032, 8, "Part frame of a frame of 1032 bytes at 1032"},
           {1032, 4, 8, "Part frame of a frame of 1032 bytes at 4"},
           {8, 0, 8, "Part frame of a frame of 8 bytes at 0"},
           {1032, 0, 0, "Part frame without bytes"}}) {
    const std::vector<uint64_t> bad = partOf(total, partOffset, bytes);
    const std::span<const std::byte> badBytes(reinterpret_cast<const std::byte *>(bad.data()), bad.size() * 8);
    size_t start = 0;
    ASSERT_EQ(wire::readFrame(badBytes, start, frame, error), wire::ReadResult::Ok);
    wire::PartView part;
    EXPECT_FALSE(wire::readPart(frame, part, error));
    EXPECT_EQ(error.substr(0, message.size()), message);
  }
}

TEST_P(NetModes, Tcp) {
  ConfigValue out = publisherParams("listen", "127.0.0.1:0", GetParam());
  out.set("sendBuffer", 1 << 20);
  Sender sender(node("TcpPublisher", "out", nullptr, std::move(out)));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  ASSERT_NE(publisher.port(), 0);
  ConfigValue in = subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), GetParam());
  in.set("receiveBuffer", 1 << 20);
  Receiver receiver(node("TcpSubscriber", "in", "net", std::move(in)));
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver.engine, "in");
  ASSERT_TRUE(waitFor([&] { return subscriber.connected() && publisher.clients() == 1; }));

  for (uint64_t i = 1; i <= 100; ++i) {
    sender.feed().order(i % 2 == 0 ? "AAPL" : "MSFT", i);
  }
  sender.feed().book("AAPL", 3);
  CollectorNode &collector = receiver.collector();
  ASSERT_TRUE(waitFor([&] { return collector.orderCount() == 100 && subscriber.received() == 101; }))
      << subscriber.received() << " received, " << subscriber.dropped() << " dropped";
  {
    std::lock_guard lock(collector.mutex);
    EXPECT_EQ(collector.orders.front(), "MSFT:1:10:7") << "symbols by name, version 1 read as version 2";
    EXPECT_EQ(collector.orders.back(), "AAPL:100:1000:7");
    ASSERT_EQ(collector.books.size(), 1u);
    EXPECT_EQ(collector.books.front(), "AAPL:100x1 101x2 102x3 ");
  }
  EXPECT_EQ(collector.table().find(MainSymbol::of("AAPL")), 2u) << "after OTHER and MSFT in this process";
  EXPECT_EQ(subscriber.dropped(), 0u);
  EXPECT_EQ(subscriber.gaps(), 0u);
  EXPECT_EQ(publisher.sent(), 101u);
  EXPECT_EQ(subscriber.connections(), 1u);
}

// latency in the params: the publisher measures from the publish to the send, the subscriber from the read to the end
// of the handlers; the LatencyMonitor of each engine logs or publishes them
TEST_P(NetModes, Latency) {
  for (const char *transport : {"Tcp", "Udp"}) {
    SCOPED_TRACE(transport);
    const bool tcp = std::string_view(transport) == "Tcp";
    const auto fast = [](Engine &engine) {
      LatencyConfig config;
      config.interval = 20ms;
      engine.setLatencyConfig(config);
    };
    ConfigValue subscriberLatency = ConfigValue::map();
    subscriberLatency.set("log", true);
    std::unique_ptr<Receiver> receiver;
    std::unique_ptr<Sender> sender;
    ConfigValue publisherLatency = ConfigValue::map();
    publisherLatency.set("publish", true);
    publisherLatency.set("log", true);
    if (tcp) {
      ConfigValue params = publisherParams("listen", "127.0.0.1:0", GetParam());
      params.set("latency", publisherLatency);
      sender = std::make_unique<Sender>(node("TcpPublisher", "out", nullptr, params), [&](Engine &engine) {
        fast(engine);
        engine.addNode(node("LatencyCollectorNode", "stats"));
      });
      const uint16_t port = nodeOf<TcpPublisherNode>(sender->engine, "out").port();
      ConfigValue subscriber = subscriberParams("connect", "127.0.0.1:" + std::to_string(port), GetParam());
      subscriber.set("latency", true);
      receiver = std::make_unique<Receiver>(node("TcpSubscriber", "in", "net", subscriber), fast);
      ASSERT_TRUE(waitFor([&] { return nodeOf<TcpSubscriberNode>(receiver->engine, "in").connected(); }));
    } else {
      ConfigValue subscriber = subscriberParams("address", "127.0.0.1:0", GetParam());
      subscriber.set("latency", subscriberLatency);
      receiver = std::make_unique<Receiver>(node("UdpSubscriber", "in", "net", subscriber), fast);
      const uint16_t port = nodeOf<UdpSubscriberNode>(receiver->engine, "in").port();
      ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(port), GetParam());
      params.set("latency", publisherLatency);
      sender = std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, params), [&](Engine &engine) {
        fast(engine);
        engine.addNode(node("LatencyCollectorNode", "stats"));
      });
    }
    for (uint64_t i = 1; i <= 100; ++i) {
      sender->feed().order(i % 2 == 0 ? "AAPL" : "MSFT", i);
      if (i % 10 == 0) {
        std::this_thread::sleep_for(1ms); // the receive buffer of the system
      }
    }
    ASSERT_TRUE(waitFor([&] { return receiver->collector().orderCount() == 100; }));

    // The publisher: every message sent is measured, then published by the monitor
    ASSERT_EQ(sender->engine.latencies().size(), 1u);
    const LatencyEntry &send = sender->engine.latencies().front();
    EXPECT_EQ(send.node, "out");
    EXPECT_EQ(send.stage, "send");
    EXPECT_TRUE(send.options.log && send.options.publish);
    auto &stats = nodeOf<LatencyCollectorNode>(sender->engine, "stats");
    ASSERT_TRUE(waitFor([&] { return stats.count() == 100; })) << stats.count();
    EXPECT_EQ(send.reporter->collected(), 100u);
    auto &monitor = nodeOf<LatencyMonitorNode>(sender->engine, "latency");
    EXPECT_EQ(monitor.thread(), "latency");
    // The monitor counts after it logs and publishes
    EXPECT_TRUE(waitFor([&] { return monitor.logged() >= 1 && monitor.published() == monitor.logged(); }));
    {
      std::lock_guard lock(stats.mutex);
      for (const LatencyMsg &msg : stats.messages) {
        EXPECT_STREQ(msg.node, "out");
        EXPECT_STREQ(msg.stage, "send");
        EXPECT_GT(msg.min, 0ns);
        EXPECT_LE(msg.min, msg.p1);
        EXPECT_LE(msg.p1, msg.p50);
        EXPECT_LE(msg.p50, msg.p999);
        EXPECT_LE(msg.p999, msg.max);
        EXPECT_LT(msg.max, 5s);
        EXPECT_GT(msg.interval, 0ns);
        EXPECT_GT(msg.time.time_since_epoch(), 0ns);
      }
    }

    // The subscriber: every live message is measured and logged, nothing is published
    ASSERT_EQ(receiver->engine.latencies().size(), 1u);
    const LatencyEntry &publish = receiver->engine.latencies().front();
    EXPECT_EQ(publish.node, "in");
    EXPECT_EQ(publish.stage, "publish");
    EXPECT_TRUE(publish.options.log && !publish.options.publish);
    auto &received = nodeOf<LatencyMonitorNode>(receiver->engine, "latency");
    ASSERT_TRUE(waitFor([&] { return publish.reporter->collected() == 100; })) << publish.reporter->collected();
    EXPECT_TRUE(waitFor([&] { return received.logged() >= 1; }));
    EXPECT_EQ(received.published(), 0u);
    EXPECT_EQ(receiver->engine.findDispatcher("Latency"), nullptr);
    receiver.reset();
    sender.reset();
  }
}

TEST_P(NetModes, TcpReconnects) {
  ConfigValue params = publisherParams("listen", "127.0.0.1:0", GetParam());
  auto first = std::make_unique<Sender>(node("TcpPublisher", "out", nullptr, params));
  const uint16_t port = nodeOf<TcpPublisherNode>(first->engine, "out").port();
  ConfigValue subscriber = subscriberParams("connect", "127.0.0.1:" + std::to_string(port), GetParam());
  subscriber.set("reconnect", "50ms");
  Receiver receiver(node("TcpSubscriber", "in", "net", std::move(subscriber)));
  auto &in = nodeOf<TcpSubscriberNode>(receiver.engine, "in");
  ASSERT_TRUE(waitFor([&] { return in.connected() && nodeOf<TcpPublisherNode>(first->engine, "out").clients() == 1; }));
  first->feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));

  first.reset(); // the publisher stops
  ASSERT_TRUE(waitFor([&] { return !in.connected(); }));
  params.set("listen", "127.0.0.1:" + std::to_string(port));
  Sender second(node("TcpPublisher", "out", nullptr, params));
  ASSERT_TRUE(waitFor([&] { return in.connected() && nodeOf<TcpPublisherNode>(second.engine, "out").clients() == 1; }));
  second.feed().order("MSFT", 2);
  ASSERT_TRUE(waitFor([&] { return in.received() == 2; }));
  EXPECT_EQ(in.connections(), 2u);
  EXPECT_EQ(in.gaps(), 0u) << "a new session starts its sequence again";
}

TEST_P(NetModes, Udp) {
  Receiver receiver(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", GetParam())));
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  ASSERT_NE(subscriber.port(), 0);
  ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(subscriber.port()), GetParam());
  params.set("maxDatagram", 200);
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  for (uint64_t i = 1; i <= 100; ++i) {
    sender.feed().order(i % 2 == 0 ? "AAPL" : "MSFT", i);
    if (i % 10 == 0) {
      std::this_thread::sleep_for(1ms); // the receive buffer of the system
    }
  }
  sender.feed().book("MSFT", 2);
  CollectorNode &collector = receiver.collector();
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 101; }))
      << subscriber.received() << " received, " << subscriber.dropped() << " dropped, " << subscriber.gaps() << " gaps";
  std::lock_guard lock(collector.mutex);
  EXPECT_EQ(collector.orders[1], "AAPL:2:20:7");
  EXPECT_EQ(collector.books.front(), "MSFT:100x1 101x2 ");
  EXPECT_EQ(subscriber.gaps(), 0u);
  EXPECT_EQ(subscriber.invalidDatagrams(), 0u);
}

// Datagrams of 32 KB: macOS refuses one above 9216 bytes unless sendBuffer is larger
TEST_P(NetModes, UdpLargeDatagrams) {
  ConfigValue in = subscriberParams("address", "127.0.0.1:0", GetParam());
  ConfigValue messages = in["messages"];
  ConfigValue &bigBook = in.set("messages", std::move(messages)).set("BigBook", ConfigValue::map());
  bigBook.set("type", "md.Book");
  ConfigValue &capacities = bigBook.set("capacities", ConfigValue::list());
  capacities.push(int64_t(8192));
  capacities.push(int64_t(2));
  Receiver receiver(node("UdpSubscriber", "in", "net", std::move(in)));
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(subscriber.port()), GetParam());
  params.set("messages", strings({"Orders", "BigBook"}));
  params.set("maxDatagram", 60000);
  params.set("sendBuffer", 256 << 10);
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  constexpr uint64_t Count = 20;
  for (uint64_t i = 1; i <= Count; ++i) {
    sender.feed().bigBook("AAPL", 2000); // 32 KB
    std::this_thread::sleep_for(1ms);    // one at a time: the receive buffer of the system
  }
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == Count; }))
      << subscriber.received() << " received, " << subscriber.gaps() << " gaps, " << publisher.lostDatagrams()
      << " datagrams lost: " << std::strerror(publisher.sendError());
  EXPECT_EQ(publisher.lostDatagrams(), 0u);
  EXPECT_EQ(publisher.sendError(), 0);
  EXPECT_EQ(subscriber.dropped(), 0u);
  EXPECT_EQ(subscriber.invalidDatagrams(), 0u);
}

// A datagram the system refuses for another reason than a full buffer: lost, and the publisher says why
TEST(Net, UdpDatagramTooLarge) {
#ifndef __APPLE__
  GTEST_SKIP() << "only macOS refuses a datagram of 32 KB, with its default sendBuffer";
#endif
  namespace netio = native::engine::netio;
  const netio::Socket receiver = netio::udpReceiver(netio::resolve("127.0.0.1:0"), "", 0);
  ConfigValue params =
      publisherParams("address", "127.0.0.1:" + std::to_string(netio::portOf(receiver.localAddress())), nullptr);
  params.set("messages", strings({"Orders", "BigBook"}));
  params.set("maxDatagram", 65507); // a frame up to it goes whole
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  sender.feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == 1; }));
  EXPECT_EQ(publisher.lostDatagrams(), 0u);
  EXPECT_EQ(publisher.sendError(), 0);
  sender.feed().bigBook("AAPL", 2000); // 32 KB: above macOS's 9216 bytes
  ASSERT_TRUE(waitFor([&] { return publisher.lostDatagrams() == 1; }));
  EXPECT_EQ(publisher.sendError(), EMSGSIZE);
  sender.feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == 3; }));
  EXPECT_EQ(publisher.lostDatagrams(), 1u) << "the next ones are sent";
}

// A loss the publisher knows about sends the heartbeat at the next tick: the subscriber counts the gap at once, not
// a heartbeat interval later
TEST(Net, LossShownAtOnce) {
#ifndef __APPLE__
  GTEST_SKIP() << "only macOS refuses a datagram of 32 KB, a loss that is sure to be the last message";
#endif
  ConfigValue in = subscriberParams("address", "127.0.0.1:0", "libuv");
  ConfigValue messages = in["messages"];
  ConfigValue &bigBook = in.set("messages", std::move(messages)).set("BigBook", ConfigValue::map());
  bigBook.set("type", "md.Book");
  ConfigValue &capacities = bigBook.set("capacities", ConfigValue::list());
  capacities.push(int64_t(2000));
  capacities.push(int64_t(2));
  Receiver receiver(node("UdpSubscriber", "in", "net", std::move(in)));
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(subscriber.port()), "libuv");
  params.set("messages", strings({"Orders", "BigBook"}));
  params.set("maxDatagram", 65507); // a frame up to it goes whole
  params.set("heartbeat", "10s");
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  sender.feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 1; }));
  sender.feed().bigBook("AAPL", 2000); // 32 KB: above macOS's 9216 bytes
  ASSERT_TRUE(waitFor([&] { return publisher.lostDatagrams() == 1; }));
  EXPECT_TRUE(waitFor([&] { return subscriber.gaps() == 1; }, 1000ms)) << "the heartbeat waits out its 10 s";
  EXPECT_EQ(subscriber.received(), 1u);
}

// QUIC: a subscriber too far behind loses the publisher's backlog, its last messages included. The heartbeat goes at
// the next tick, so the subscriber counts the gap when it reads again. The orders after an overflow may show the gap
// first: the test counts the heartbeats
TEST(Net, QuicLossShownAtOnce) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "no QUIC";
  }
  QuicPair quic(tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), "libuv",
                [](ConfigValue &out, ConfigValue &) { out.set("heartbeat", "10s"); });
  ASSERT_TRUE(quic.connected());
  UdpPublisherNode &publisher = quic.publisher();
  UdpSubscriberNode &in = quic.subscriber();
  CollectorNode &collector = quic.receiver->collector();
  quic.sender->feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));
  const uint64_t heartbeats = in.heartbeats();
  collector.hold = true;
  quic.sender->feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return collector.holding.load(); }));
  // More than the backlog of 1 MiB, while the subscriber doesn't read
  uint64_t id = 2;
  ASSERT_TRUE(waitFor([&] {
    for (int i = 0; i < 1000; ++i) {
      quic.sender->feed().order("AAPL", ++id);
    }
    return publisher.lostDatagrams() != 0;
  }));
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == id; }));
  collector.hold = false;
  EXPECT_TRUE(waitFor([&] { return in.heartbeats() > heartbeats; }, 2000ms)) << "the heartbeat waits out its 10 s";
  EXPECT_TRUE(waitFor([&] { return in.gaps() != 0; }));
  EXPECT_LT(in.received(), id);
}

// A frame larger than maxDatagram goes in Parts, each in a datagram: no IP fragments, and no size limit but the
// subscriber's capacities
TEST(Net, UdpLargeMessagesInParts) {
  ConfigValue in = subscriberParams("address", "127.0.0.1:0", "libuv");
  in.set("receiveBuffer", 4 << 20);
  ConfigValue messages = in["messages"];
  ConfigValue &bigBook = in.set("messages", std::move(messages)).set("BigBook", ConfigValue::map());
  bigBook.set("type", "md.Book");
  ConfigValue &capacities = bigBook.set("capacities", ConfigValue::list());
  capacities.push(int64_t(8192));
  capacities.push(int64_t(2));
  Receiver receiver(node("UdpSubscriber", "in", "net", std::move(in)),
                    [](Engine &engine) { engine.addNode(node("BigBookNode", "big", "net")); });
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  auto &big = nodeOf<BigBookNode>(receiver.engine, "big");
  ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(subscriber.port()), "libuv");
  params.set("messages", strings({"Orders", "BigBook"}));
  params.set("sendBuffer", 4 << 20);
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  sender.feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 1; }));
  sender.feed().bigBook("AAPL", 200);  // 3.2 KB: 3 Parts of 1400 bytes
  sender.feed().bigBook("MSFT", 8192); // 128 KB, above the largest UDP datagram: about 95
  sender.feed().bigBook("AAPL", 1);    // fits in a datagram
  sender.feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 5; }))
      << subscriber.received() << " received, " << subscriber.gaps() << " gaps, " << publisher.lostDatagrams()
      << " datagrams lost";
  EXPECT_EQ(big.received(), (std::vector<uint32_t>{200, 8192, 1}));
  EXPECT_EQ(big.wrong.load(), 0u);
  EXPECT_EQ(publisher.lostDatagrams(), 0u);
  EXPECT_EQ(publisher.sendError(), 0);
  EXPECT_EQ(subscriber.gaps(), 0u);
  EXPECT_EQ(subscriber.invalidDatagrams(), 0u);
}

// A subscriber that falls behind gets the latest value of each symbol instead of every message, then every message
// again
TEST_P(NetModes, TcpConflates) {
  ConfigValue params = publisherParams("listen", "127.0.0.1:0", GetParam());
  params.set("conflate", true);
  params.set("conflateAfter", 65536);
  params.set("heartbeat", "10ms"); // a heartbeat while it conflates would show the skipped messages as lost
  Sender sender(node("TcpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  Receiver receiver(node("TcpSubscriber", "in", "net",
                         subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), GetParam())));
  auto &in = nodeOf<TcpSubscriberNode>(receiver.engine, "in");
  CollectorNode &collector = receiver.collector();
  ASSERT_TRUE(waitFor([&] { return in.connected() && publisher.clients() == 1; }));

  collector.hold = true;
  sender.feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return collector.holding.load(); }));
  const char *symbols[] = {"AAPL", "MSFT", "IBM"};
  uint64_t id = 1;
  ASSERT_TRUE(waitFor(
      [&] {
        for (int i = 0; i < 1000; ++i) {
          ++id;
          sender.feed().order(symbols[id % 3], id);
        }
        return publisher.conflations() == 1;
      },
      20000ms));
  for (int i = 0; i < 1000; ++i) { // only the latest of these go
    ++id;
    sender.feed().order(symbols[id % 3], id);
  }
  std::this_thread::sleep_for(100ms); // heartbeats are due
  collector.hold = false;
  ASSERT_TRUE(waitFor([&] {
    return collector.lastOf("AAPL") >= id - 2 && collector.lastOf("MSFT") >= id - 2 &&
           collector.lastOf("IBM") >= id - 2;
  })) << in.received()
      << " received, " << in.conflated() << " conflated";
  EXPECT_GT(in.conflated(), 0u);
  EXPECT_LE(in.conflated(), 3u) << "one per symbol";
  EXPECT_LT(in.received(), id);
  EXPECT_EQ(in.gaps(), 0u);
  EXPECT_EQ(in.dropped(), 0u);
  EXPECT_EQ(publisher.clients(), 1u);

  // Then every message again
  const uint64_t received = in.received();
  sender.feed().order("AAPL", ++id);
  sender.feed().order("AAPL", ++id);
  ASSERT_TRUE(waitFor([&] { return in.received() == received + 2; }));
  EXPECT_EQ(collector.lastOf("AAPL"), id);
  EXPECT_EQ(in.gaps(), 0u);
}

// A UDP subscriber that lost messages gets the latest value of each symbol from the publisher's recovery port
TEST_P(NetModes, UdpRecovers) {
  ConfigValue subscriber = subscriberParams("address", "127.0.0.1:0", GetParam());
  subscriber.set("recover", true);
  subscriber.set("receiveBuffer", 4096); // a small buffer: the system drops what the stopped subscriber doesn't read
  Receiver receiver(node("UdpSubscriber", "in", "net", std::move(subscriber)));
  auto &in = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(in.port()), GetParam());
  params.set("recovery", "127.0.0.1:0");
  params.set("heartbeat", "20ms");
  params.set("maxDatagram", 200);
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  ASSERT_NE(publisher.recoveryPort(), 0);
  CollectorNode &collector = receiver.collector();
  sender.feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));

  collector.hold = true;
  sender.feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return collector.holding.load(); }));
  const char *symbols[] = {"AAPL", "MSFT", "IBM"};
  uint64_t id = 2;
  for (int i = 0; i < 3000; ++i) {
    ++id;
    sender.feed().order(symbols[id % 3], id);
  }
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == id; }));
  collector.hold = false;
  ASSERT_TRUE(waitFor([&] {
    return in.recoveries() >= 1 && collector.lastOf("AAPL") >= id - 2 && collector.lastOf("MSFT") >= id - 2 &&
           collector.lastOf("IBM") >= id - 2;
  })) << in.received()
      << " received, " << in.gaps() << " gaps, " << in.conflated() << " conflated";
  EXPECT_GT(in.gaps(), 0u);
  EXPECT_GE(publisher.recoveries(), 1u); // conflated() may be 0: the live messages can bring the latest values first
  {
    // No older value of a symbol after a newer one
    std::lock_guard lock(collector.mutex);
    std::map<std::string, uint64_t> seen;
    for (const std::string &order : collector.orders) {
      const std::string symbol = order.substr(0, order.find(':'));
      const uint64_t orderId = std::stoull(order.substr(symbol.size() + 1));
      EXPECT_GT(orderId, seen[symbol]) << order;
      seen[symbol] = orderId;
    }
  }
}

/// The orders the collector received of a symbol, in their order: their ids
std::vector<uint64_t> idsOf(CollectorNode &collector, const std::string &symbol) {
  std::lock_guard lock(collector.mutex);
  std::vector<uint64_t> ids;
  for (const std::string &order : collector.orders) {
    if (order.starts_with(symbol + ":")) {
      ids.push_back(std::stoull(order.substr(symbol.size() + 1)));
    }
  }
  return ids;
}

/// A TcpSubscriber with snapshot connects after the publisher sent messages: the latest value of each symbol, once,
/// then the messages; again at its next connection
void tcpSnapshot(const char *io, bool tls) {
  ConfigValue out = publisherParams("listen", "127.0.0.1:0", io);
  out.set("snapshot", true);
  if (tls) {
    out.set("tls", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}));
  }
  Sender sender(node("TcpPublisher", "out", nullptr, std::move(out)));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  sender.feed().order("AAPL", 1); // nobody receives them: they are kept
  sender.feed().order("MSFT", 2);
  sender.feed().order("AAPL", 3);
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == 3; }));
  ConfigValue in = subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), io);
  in.set("snapshot", true);
  if (tls) {
    in.set("tls", tlsOf({{"ca", "cert.pem"}}));
  }
  for (int connection = 1; connection <= 2; ++connection) {
    Receiver receiver(node("TcpSubscriber", "in", "net", in));
    auto &subscriber = nodeOf<TcpSubscriberNode>(receiver.engine, "in");
    CollectorNode &collector = receiver.collector();
    ASSERT_TRUE(waitFor([&] { return subscriber.snapshots() == 1 && collector.lastOf("MSFT") == 2; }))
        << subscriber.snapshots() << " snapshots, " << subscriber.received() << " received";
    EXPECT_EQ(idsOf(collector, "AAPL"), std::vector<uint64_t>{2 + uint64_t(connection)}) << "only the latest";
    EXPECT_EQ(subscriber.conflated(), 2u);
    EXPECT_EQ(publisher.snapshots(), uint64_t(connection));
    sender.feed().order("AAPL", 3 + uint64_t(connection)); // then every message
    ASSERT_TRUE(waitFor([&] { return collector.lastOf("AAPL") == 3 + uint64_t(connection); }));
    EXPECT_EQ(subscriber.gaps(), 0u);
    if (connection == 2) {
      EXPECT_EQ(idsOf(collector, "AAPL"), (std::vector<uint64_t>{4, 5})) << "the latest at this connection, then 5";
    }
  }
}

TEST_P(NetModes, TcpSnapshot) { tcpSnapshot(GetParam(), false); }
TEST(Net, TcpTlsSnapshot) { tcpSnapshot("libuv", true); }

// A TcpPublisher that doesn't keep the latest values sends none: the subscriber gets the messages from then on
TEST(Net, TcpSnapshotWithoutLatestValues) {
  Sender sender(node("TcpPublisher", "out", nullptr, publisherParams("listen", "127.0.0.1:0", "libuv")));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  sender.feed().order("AAPL", 1);
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == 1; }));
  ConfigValue in = subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), "libuv");
  in.set("snapshot", true);
  Receiver receiver(node("TcpSubscriber", "in", "net", in));
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver.engine, "in");
  ASSERT_TRUE(waitFor([&] { return subscriber.connected() && publisher.clients() == 1; }));
  sender.feed().order("AAPL", 2);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 1; }));
  EXPECT_EQ(receiver.collector().lastOf("AAPL"), 2u);
  EXPECT_EQ(subscriber.snapshots(), 0u);
  EXPECT_EQ(publisher.snapshots(), 0u);
  EXPECT_EQ(publisher.clients(), 1u) << "the request is not an error";
}

// A UdpSubscriber with snapshot (and without recover) that finds a publisher gets the latest values from its recovery
// port; it asks again when the publisher starts again
TEST_P(NetModes, UdpSnapshot) {
  uint16_t port;
  {
    Receiver first(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", GetParam())));
    port = nodeOf<UdpSubscriberNode>(first.engine, "in").port();
  }
  ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(port), GetParam());
  out.set("recovery", "127.0.0.1:0");
  out.set("announce", "20ms");
  auto sender = std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, out));
  sender->feed().order("AAPL", 1); // nobody receives them
  sender->feed().order("MSFT", 2);
  sender->feed().order("AAPL", 3);
  ASSERT_TRUE(waitFor([&] { return nodeOf<UdpPublisherNode>(sender->engine, "out").sent() == 3; }));
  ConfigValue in = subscriberParams("address", "127.0.0.1:" + std::to_string(port), GetParam());
  in.set("snapshot", true);
  Receiver receiver(node("UdpSubscriber", "in", "net", in));
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  CollectorNode &collector = receiver.collector();
  ASSERT_TRUE(waitFor([&] { return subscriber.snapshots() == 1 && collector.lastOf("MSFT") == 2; }))
      << subscriber.snapshots() << " snapshots, " << subscriber.received() << " received";
  EXPECT_EQ(idsOf(collector, "AAPL"), std::vector<uint64_t>{3});
  EXPECT_EQ(subscriber.recoveries(), 0u) << "no gap";
  EXPECT_EQ(nodeOf<UdpPublisherNode>(sender->engine, "out").recoveries(), 1u);

  sender.reset(); // a new session: its latest values
  sender = std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, out));
  sender->feed().order("IBM", 7);
  ASSERT_TRUE(waitFor([&] { return subscriber.snapshots() == 2 && collector.lastOf("IBM") == 7; }))
      << subscriber.snapshots() << " snapshots, " << subscriber.received() << " received";
  EXPECT_EQ(idsOf(collector, "IBM"), std::vector<uint64_t>{7}) << "once: by the snapshot or the messages";
}

// Without the publisher's recovery, the subscriber says so and goes on with the messages
TEST(Net, UdpSnapshotWithoutRecovery) {
  Receiver probe(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")));
  const uint16_t port = nodeOf<UdpSubscriberNode>(probe.engine, "in").port();
  probe.engine.stop();
  ConfigValue in = subscriberParams("address", "127.0.0.1:" + std::to_string(port), "libuv");
  in.set("snapshot", true);
  Receiver receiver(node("UdpSubscriber", "in", "net", in));
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(port), "libuv");
  out.set("announce", "20ms");
  Sender sender(node("UdpPublisher", "out", nullptr, out));
  ASSERT_TRUE(waitFor([&] {
    sender.feed().order("AAPL", 1);
    std::this_thread::sleep_for(5ms);
    return subscriber.received() >= 1;
  }));
  EXPECT_EQ(subscriber.snapshots(), 0u);
}

// A snapshot larger than a part (64 KiB): the parts go as the subscriber takes them, live messages between them; each
// symbol ends at its latest value and never goes back
TEST(Net, TcpSnapshotInParts) {
  constexpr uint64_t Symbols = 3000; // about 500 KB of latest values with their symbols: 8 parts
  ConfigValue out = publisherParams("listen", "127.0.0.1:0", "libuv");
  out.set("snapshot", true);
  Sender sender(node("TcpPublisher", "out", nullptr, std::move(out)), {}, 4096);
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  const auto name = [](uint64_t i) { return "S" + std::to_string(i); };
  for (uint64_t i = 0; i < Symbols; ++i) {
    sender.feed().order(name(i).c_str(), i + 1);
  }
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == Symbols; }));
  ConfigValue in = subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), "libuv");
  in.set("snapshot", true);
  Receiver receiver(node("TcpSubscriber", "in", "net", in), {}, 4096);
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver.engine, "in");
  for (uint64_t i = 0; i < 100; ++i) { // while the parts go
    sender.feed().order(name(i).c_str(), Symbols + 1 + i);
  }
  CollectorNode &collector = receiver.collector();
  const auto latest = [&](uint64_t i) { return i < 100 ? Symbols + 1 + i : i + 1; };
  ASSERT_TRUE(waitFor([&] {
    if (subscriber.snapshots() != 1) {
      return false;
    }
    for (uint64_t i = 0; i < Symbols; ++i) {
      if (collector.lastOf(name(i)) != latest(i)) {
        return false;
      }
    }
    return true;
  })) << subscriber.snapshots()
      << " snapshots, " << subscriber.received() << " received";
  EXPECT_EQ(publisher.snapshots(), 1u);
  EXPECT_EQ(subscriber.gaps(), 0u);
  std::lock_guard lock(collector.mutex);
  std::map<std::string, uint64_t> seen;
  for (const std::string &order : collector.orders) {
    const std::string symbol = order.substr(0, order.find(':'));
    const uint64_t id = std::stoull(order.substr(symbol.size() + 1));
    EXPECT_GT(id, seen[symbol]) << order;
    seen[symbol] = id;
  }
  EXPECT_EQ(seen.size(), Symbols);
}

// The latest values of a recovery go in parts, the publisher's messages going on meanwhile: they end with the sequence
// of their start. A message after it that the subscriber lost is then a gap beyond the snapshot, recovered again.
TEST(Net, UdpRecoveryUpToItsStart) {
  constexpr uint64_t Symbols = 40000; // about 7 MB: more than the socket buffers hold, so it waits for the reader
  ConfigValue out = publisherParams("address", "127.0.0.1:9", "libuv"); // nobody receives the datagrams
  out.set("recovery", "127.0.0.1:0");
  out.set("capacity", 65536);
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(out)), {}, 65536);
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  for (uint64_t i = 0; i < Symbols; ++i) {
    sender.feed().order(("S" + std::to_string(i)).c_str(), i + 1);
  }
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == Symbols; }, 20000ms));

  nntest::TestSocket socket = nntest::TestSocket::tcp(publisher.recoveryPort(), 4096);
  ASSERT_TRUE(socket);
  std::string data(64, '\0');
  ssize_t count = socket.receive(data.data(), data.size(), true); // the Hello: the snapshot started
  ASSERT_EQ(count, ssize_t(data.size()));
  for (uint64_t i = 0; i < 10; ++i) { // while it waits for the reader
    sender.feed().order("S0", Symbols + 1 + i);
  }
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == Symbols + 10; }));
  char buffer[65536];
  while ((count = socket.receive(buffer, sizeof(buffer))) > 0) { // up to the end: the publisher closes it
    data.append(buffer, size_t(count));
  }
  socket.close();

  std::vector<uint64_t> aligned(data.size() / 8 + 1);
  std::memcpy(aligned.data(), data.data(), data.size());
  const std::span<const std::byte> frames(reinterpret_cast<const std::byte *>(aligned.data()), data.size());
  size_t offset = 0;
  uint64_t latest = 0, upTo = 0;
  wire::Frame frame;
  std::string error;
  while (wire::readFrame(frames, offset, frame, error) == wire::ReadResult::Ok) {
    if (frame.header.kind == wire::Kind::Message && (frame.header.flags & wire::Conflated) != 0) {
      ++latest;
    } else if (frame.header.kind == wire::Kind::Heartbeat && (frame.header.flags & wire::Conflated) != 0) {
      wire::Heartbeat heartbeat;
      ASSERT_TRUE(wire::readHeartbeat(frame, heartbeat, error));
      upTo = heartbeat.lastSequence;
    }
  }
  EXPECT_EQ(offset, data.size()) << error;
  EXPECT_EQ(latest, Symbols) << "one value per symbol";
  EXPECT_EQ(upTo, Symbols) << "the sequence when it started, not " << Symbols + 10;
  EXPECT_TRUE(waitFor([&] { return publisher.recoveries() == 1; }));
}

// A UdpSubscriber with quic and snapshot gets the latest values on a stream when it connects
TEST_P(NetModes, QuicSnapshot) {
  if (!native::engine::netio::Quic::available()) {
    GTEST_SKIP() << "built without HTTP/3";
  }
  ConfigValue out = publisherParams("address", "127.0.0.1:0", GetParam());
  out.set("quic", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}));
  out.set("recovery", true);
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(out)));
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  sender.feed().order("AAPL", 1);
  sender.feed().order("MSFT", 2);
  sender.feed().order("AAPL", 3);
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == 3; }));
  ConfigValue in = subscriberParams("address", "127.0.0.1:" + std::to_string(publisher.port()), GetParam());
  in.set("quic", tlsOf({{"ca", "cert.pem"}}));
  in.set("snapshot", true);
  Receiver receiver(node("UdpSubscriber", "in", "net", std::move(in)));
  auto &subscriber = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  CollectorNode &collector = receiver.collector();
  ASSERT_TRUE(waitFor([&] { return subscriber.snapshots() == 1 && collector.lastOf("MSFT") == 2; }))
      << subscriber.snapshots() << " snapshots, " << subscriber.received() << " received";
  EXPECT_EQ(idsOf(collector, "AAPL"), std::vector<uint64_t>{3});
  EXPECT_EQ(subscriber.recoveries(), 0u);
  sender.feed().order("AAPL", 4);
  ASSERT_TRUE(waitFor([&] { return collector.lastOf("AAPL") == 4; }));
}

INSTANTIATE_TEST_SUITE_P(All,
                         NetModes,
                         testing::Values("libuv", "busy"),
                         [](const testing::TestParamInfo<const char *> &info) { return std::string(info.param); });

// Datagrams written here, to see what the subscriber does with lost and late ones
TEST(Net, UdpGaps) {
  Receiver receiver(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")));
  auto &in = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  const nntest::TestSocket udp = nntest::TestSocket::udp();
  const uint16_t to = in.port();
  const auto send = [&](const std::string &datagram) { udp.sendTo(datagram, to); };
  OrderMsg order{};
  std::string datagram;
  wire::appendHello(datagram, 7, "test");
  wire::appendName(datagram, 0, "Orders", msgInfo<OrderMsg>());
  wire::appendMessage(datagram, 1, 0, wire::NoSymbol, &order, sizeof(order));
  send(datagram);
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));
  for (uint64_t sequence : {2, 5, 4, 6}) { // 3 and 4 lost, then 4 too late
    datagram.clear();
    wire::appendMessage(datagram, sequence, 0, wire::NoSymbol, &order, sizeof(order));
    send(datagram);
  }
  ASSERT_TRUE(waitFor([&] { return in.received() == 4; }));
  ASSERT_TRUE(waitFor([&] { return in.dropped() == 1; }));
  EXPECT_EQ(in.gaps(), 2u);
  datagram.clear();
  wire::appendHeartbeat(datagram, 9); // 7, 8 and 9 lost
  send(datagram);
  ASSERT_TRUE(waitFor([&] { return in.gaps() == 5; }));
  datagram.clear();
  wire::appendMessage(datagram, 10, 1, wire::NoSymbol, &order, sizeof(order)); // name 1 was never announced
  send(datagram);
  ASSERT_TRUE(waitFor([&] { return in.dropped() == 2; }));
  send("not frames");
  ASSERT_TRUE(waitFor([&] { return in.invalidDatagrams() == 1; }));
}

// Parts, sent by hand to a subscriber: a frame comes when all its pieces came in order; a piece lost or out of order
// loses it, and the next message shows the gap
TEST(Net, UdpParts) {
  Receiver receiver(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")));
  auto &in = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  CollectorNode &collector = receiver.collector();
  const nntest::TestSocket udp = nntest::TestSocket::udp();
  const uint16_t to = in.port();
  const auto send = [&](const std::string &datagram) { udp.sendTo(datagram, to); };
  uint64_t id = 0;
  // The Parts of a frame of 48 to 72 bytes in pieces of 16 bytes, one datagram each
  const auto parts = [&](const std::string &whole) {
    ++id;
    std::vector<std::string> pieces;
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte *>(whole.data()), whole.size());
    for (uint32_t offset = 0; offset < whole.size();) {
      pieces.emplace_back();
      offset += wire::appendPart(pieces.back(), id, bytes, offset, 48);
    }
    return pieces;
  };
  const auto message = [](uint64_t sequence) {
    OrderMsg order{};
    order.orderId = sequence;
    std::string frame;
    wire::appendMessage(frame, sequence, 0, wire::NoSymbol, &order, sizeof(order));
    return frame;
  };
  std::string hello;
  wire::appendHello(hello, 7, "test");
  send(hello);
  std::string name; // the Name too may come in Parts
  wire::appendName(name, 0, "Orders", msgInfo<OrderMsg>());
  for (const std::string &piece : parts(name)) {
    send(piece);
  }
  for (const std::string &piece : parts(message(1))) {
    send(piece);
  }
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));
  std::vector<std::string> second = parts(message(2));
  ASSERT_GE(second.size(), 3u);
  send(second[0]); // the second piece lost
  send(second[2]);
  send(second[1]); // too late
  std::vector<std::string> third = parts(message(3));
  send(third[1]); // out of order
  send(third[0]);
  for (size_t i = 2; i < third.size(); ++i) {
    send(third[i]);
  }
  for (const std::string &piece : parts(message(4))) {
    send(piece);
  }
  ASSERT_TRUE(waitFor([&] { return in.received() == 2; }));
  EXPECT_EQ(in.gaps(), 2u) << "2 and 3";
  send(second[0]); // a piece of a frame before: starts it again, alone
  for (const std::string &piece : parts(message(5))) {
    send(piece);
  }
  ASSERT_TRUE(waitFor([&] { return in.received() == 3; }));
  {
    std::lock_guard lock(collector.mutex);
    EXPECT_EQ(collector.orders, (std::vector<std::string>{"-:1:0:7", "-:4:0:7", "-:5:0:7"}));
  }
  EXPECT_EQ(in.gaps(), 2u);
  EXPECT_EQ(in.invalidDatagrams(), 0u);

  // Pieces of one frame with two sizes; Parts that make a Part
  std::vector<std::string> sixth = parts(message(6));
  send(sixth[0]);
  std::string other = sixth[1];
  wire::Part part;
  std::memcpy(&part, other.data() + sizeof(wire::Header), sizeof(part));
  part.total += 8;
  std::memcpy(other.data() + sizeof(wire::Header), &part, sizeof(part));
  send(other);
  ASSERT_TRUE(waitFor([&] { return in.invalidDatagrams() == 1; }));
  std::string nested;
  wire::appendPart(nested, 99, std::span(reinterpret_cast<const std::byte *>(sixth[0].data()), sixth[0].size()), 0,
                   4096);
  for (const std::string &piece : parts(nested)) {
    send(piece);
  }
  ASSERT_TRUE(waitFor([&] { return in.invalidDatagrams() == 2; }));
}

/// A publisher and a subscriber whose symbol tables have these types, connected
struct SymbolLink {
  SymbolLink(bool tcp, const char *publisherType, const char *subscriberType) {
    if (tcp) {
      ConfigValue out = publisherParams("listen", "127.0.0.1:0", "libuv");
      out.set("symbols", publisherType);
      sender =
          std::make_unique<Sender>(node("TcpPublisher", "out", nullptr, std::move(out)), nullptr, 16, publisherType);
      auto &publisher = nodeOf<TcpPublisherNode>(sender->engine, "out");
      ConfigValue in = subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), "libuv");
      in.set("symbols", subscriberType);
      receiver =
          std::make_unique<Receiver>(node("TcpSubscriber", "in", "net", std::move(in)), nullptr, 16, subscriberType);
      auto &subscriber = nodeOf<TcpSubscriberNode>(receiver->engine, "in");
      connected = waitFor([&] { return subscriber.connected() && publisher.clients() == 1; });
      received = [&subscriber] { return subscriber.received(); };
    } else {
      ConfigValue in = subscriberParams("address", "127.0.0.1:0", "libuv");
      in.set("symbols", subscriberType);
      receiver =
          std::make_unique<Receiver>(node("UdpSubscriber", "in", "net", std::move(in)), nullptr, 16, subscriberType);
      auto &subscriber = nodeOf<UdpSubscriberNode>(receiver->engine, "in");
      ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(subscriber.port()), "libuv");
      out.set("symbols", publisherType);
      out.set("announce", "1h"); // the frames before the messages, not an announcement
      sender =
          std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, std::move(out)), nullptr, 16, publisherType);
      connected = true;
      received = [&subscriber] { return subscriber.received(); };
    }
  }
  ~SymbolLink() {
    receiver.reset();
    sender.reset();
  }

  std::unique_ptr<Sender> sender;
  std::unique_ptr<Receiver> receiver;
  std::function<uint64_t()> received;
  bool connected = false;
};

// The feed adds AAPL by name, a node fills its stock fields later: the next message carries them, and the subscriber
// fills them in its table
TEST(Net, SymbolFilledLater) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    SymbolLink link(tcp, "net.Stock", "net.Stock");
    ASSERT_TRUE(link.connected);
    SymbolTable<NetStockSym> theirs = link.sender->engine.getSymbolTable<NetStockSym>();
    SymbolTable<NetStockSym> ours = link.receiver->engine.getSymbolTable<NetStockSym>();
    const MainSymbol aapl = MainSymbol::of("AAPL");

    link.sender->feed().order("AAPL", 1); // the feed adds AAPL by name
    ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
    const SymbolId id = ours.find(NetStockSym{.h = aapl});
    ASSERT_NE(id, UndefinedSymbol);
    EXPECT_FALSE(ours.filled(id)) << "sent partly filled";
    EXPECT_EQ(ours.read(id).currency, 0u) << "read(): at() would race with the fill of the next message";

    theirs.getIndex(NetStockSym{.h = aapl, .currency = 840, .lotSize = 100}); // fills the stock fields there
    link.sender->feed().order("AAPL", 2);
    ASSERT_TRUE(waitFor([&] { return link.received() == 2; }));
    EXPECT_TRUE(ours.filled(id)) << "sent again with the fill, before the message";
    EXPECT_EQ(ours.at(id).currency, 840u);
    EXPECT_EQ(ours.at(id).lotSize, 100u);
    EXPECT_EQ(link.receiver->collector().lastOf("AAPL"), 2u);

    // A symbol filled here first keeps its fields: filled once
    ours.getIndex(NetStockSym{.h = MainSymbol::of("MSFT"), .currency = 1, .lotSize = 1});
    theirs.getIndex(NetStockSym{.h = MainSymbol::of("MSFT"), .currency = 978, .lotSize = 10});
    link.sender->feed().order("MSFT", 3);
    ASSERT_TRUE(waitFor([&] { return link.received() == 3; }));
    const SymbolId msft = ours.find(NetStockSym{.h = MainSymbol::of("MSFT")});
    EXPECT_EQ(ours.at(msft).currency, 1u);
  }
}

// A subscriber whose table is a parent of the publisher's reads the start of its symbols (the levels of the Hello);
// one whose table is derived from it fills the levels the publisher has, and the others stay to fill
TEST(Net, SymbolsOfAnotherLevel) {
  for (const bool tcp : {true, false}) {
    for (const bool detailedPublisher : {true, false}) {
      SCOPED_TRACE(std::string(tcp ? "TCP" : "UDP") +
                   (detailedPublisher ? ", options to stocks" : ", stocks to options"));
      SymbolLink link(tcp, detailedPublisher ? "net.Option" : "net.Stock",
                      detailedPublisher ? "net.Stock" : "net.Option");
      ASSERT_TRUE(link.connected);
      const NetStockSym stock{.h = MainSymbol::of("AAPL"), .currency = 840, .lotSize = 100};
      if (detailedPublisher) {
        link.sender->engine.getSymbolTable<NetOptionSym>().getIndex(NetOptionSym{.h = stock, .strike = 150});
      } else {
        link.sender->engine.getSymbolTable<NetStockSym>().getIndex(stock);
      }
      link.sender->feed().order("AAPL", 1);
      ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
      EXPECT_EQ(link.receiver->collector().lastOf("AAPL"), 1u) << "the message has the symbol";
      SymbolTable<NetStockSym> stocks = link.receiver->engine.getSymbolTable<NetStockSym>();
      const SymbolId id = stocks.find(NetStockSym{.h = stock.h});
      ASSERT_NE(id, UndefinedSymbol);
      EXPECT_TRUE(stocks.filled(id));
      EXPECT_EQ(stocks.at(id).currency, 840u);
      EXPECT_EQ(stocks.at(id).lotSize, 100u);
      if (!detailedPublisher) {
        SymbolTable<NetOptionSym> options = link.receiver->engine.getSymbolTable<NetOptionSym>();
        EXPECT_FALSE(options.filled(id)) << "the publisher has no strike";
        EXPECT_EQ(options.at(id).strike, 0);
        options.getIndex(NetOptionSym{.h = stock, .strike = 155}); // a node here fills it
        EXPECT_EQ(options.at(id).strike, 155);
      }
    }
  }
}

// Each announcement sends every Symbol frame again: an index the subscriber knows is the same symbol for the whole
// session, and costs no lookup in its table. A publisher never gives an index another symbol: written here to see it.
TEST(Net, UdpSymbolsAnnouncedAgain) {
  Receiver receiver(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")));
  auto &in = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  const nntest::TestSocket udp = nntest::TestSocket::udp();
  const uint16_t to = in.port();
  const MainSymbol aapl = MainSymbol::of("AAPL"), msft = MainSymbol::of("MSFT");
  uint64_t sequence = 0;
  const auto send = [&](uint64_t session, const MainSymbol &symbol) {
    std::string datagram;
    wire::appendHello(datagram, session, "test");
    wire::appendName(datagram, 0, "Orders", msgInfo<OrderMsg>());
    wire::appendSymbol(datagram, 0, SymInfo<MainSymbol>, &symbol, sizeof(symbol));
    OrderMsg order{};
    order.orderId = ++sequence;
    wire::appendMessage(datagram, sequence, 0, 0, &order, sizeof(order));
    udp.sendTo(datagram, to);
  };
  CollectorNode &collector = receiver.collector();
  send(7, aapl);
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));
  EXPECT_EQ(collector.lastOf("AAPL"), 1u);
  send(7, msft); // index 0 again, in the same session: still AAPL
  ASSERT_TRUE(waitFor([&] { return in.received() == 2; }));
  EXPECT_EQ(collector.lastOf("AAPL"), 2u);
  EXPECT_EQ(collector.lastOf("MSFT"), 0u);
  sequence = 0;
  send(8, msft); // a new session: its indexes are found again
  ASSERT_TRUE(waitFor([&] { return in.received() == 3; }));
  EXPECT_EQ(collector.lastOf("MSFT"), 1u);
}

// unknownSymbols: ignore. A symbol that our table doesn't have is looked up again at each announcement: once a node
// adds it here, its messages pass.
TEST(Net, UdpUnknownSymbolAnnouncedAgain) {
  ConfigValue params = subscriberParams("address", "127.0.0.1:0", "libuv");
  params.set("unknownSymbols", "ignore");
  Receiver receiver(node("UdpSubscriber", "in", "net", std::move(params)));
  auto &in = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  const nntest::TestSocket udp = nntest::TestSocket::udp();
  const MainSymbol msft = MainSymbol::of("MSFT");
  uint64_t sequence = 0;
  const auto send = [&] {
    std::string datagram;
    wire::appendHello(datagram, 7, "test");
    wire::appendName(datagram, 0, "Orders", msgInfo<OrderMsg>());
    wire::appendSymbol(datagram, 0, SymInfo<MainSymbol>, &msft, sizeof(msft));
    OrderMsg order{};
    order.orderId = ++sequence;
    wire::appendMessage(datagram, sequence, 0, 0, &order, sizeof(order));
    udp.sendTo(datagram, in.port());
  };
  send();
  ASSERT_TRUE(waitFor([&] { return in.unknownSymbols() == 1; }));
  EXPECT_EQ(receiver.engine.getSymbolTable<MainSymbol>().find(msft), UndefinedSymbol) << "not added";
  receiver.engine.getSymbolTable<MainSymbol>().getIndex(msft);
  send();
  ASSERT_TRUE(waitFor([&] { return in.received() == 1; }));
  EXPECT_EQ(receiver.collector().lastOf("MSFT"), 2u);
  EXPECT_EQ(in.unknownSymbols(), 1u);
}

// The heartbeat gives the subscribers the number of the last message: they count the last ones lost. The
// announcements don't, and don't delay it: neither more frequent ones nor slices, which go after the tick. The
// publisher sends any message (larger ones in Parts), so the subscriber counts the heartbeats.
TEST(Net, HeartbeatWhileAnnouncing) {
  struct Case {
    const char *name;
    bool quic;
    const char *announce;
    uint64_t symbols;
  };
  const Case cases[] = {{"UDP, an announcement every 300ms", false, "300ms", 16},
                        {"UDP, announcements in slices", false, "1s", 6000},
                        {"QUIC, an announcement every 300ms", true, "300ms", 16}};
  for (const Case &test : cases) {
    SCOPED_TRACE(test.name);
    if (test.quic && !native::engine::netio::Quic::available()) {
      continue;
    }
    const auto configure = [&](ConfigValue &out) {
      out.set("messages", strings({"Orders", "BigBook"}));
      out.set("announce", test.announce);
      out.set("capacity", 16384);
    };
    std::unique_ptr<QuicPair> quic;
    std::unique_ptr<Receiver> receiver;
    std::unique_ptr<Sender> sender;
    if (test.quic) {
      quic = std::make_unique<QuicPair>(
          tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}), tlsOf({{"ca", "cert.pem"}}), "libuv",
          [&](ConfigValue &out, ConfigValue &) { configure(out); }, test.symbols);
      ASSERT_TRUE(quic->connected());
    } else {
      receiver = std::make_unique<Receiver>(
          node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")), nullptr,
          test.symbols + 1);
      ConfigValue out = publisherParams(
          "address", "127.0.0.1:" + std::to_string(nodeOf<UdpSubscriberNode>(receiver->engine, "in").port()), "libuv");
      configure(out);
      sender = std::make_unique<Sender>(node("UdpPublisher", "out", nullptr, std::move(out)), nullptr, test.symbols);
    }
    Sender &from = test.quic ? *quic->sender : *sender;
    auto &publisher = nodeOf<UdpPublisherNode>(from.engine, "out");
    auto &in = nodeOf<UdpSubscriberNode>(test.quic ? quic->receiver->engine : receiver->engine, "in");
    for (uint64_t i = 0; i < test.symbols; ++i) {
      from.feed().order(("S" + std::to_string(i)).c_str(), i + 1);
    }
    ASSERT_TRUE(waitFor([&] { return publisher.sent() == test.symbols; }, 20000ms));
    // One that comes: the subscriber knows the sequence up to here
    const uint64_t received = in.received();
    uint64_t id = test.symbols;
    ASSERT_TRUE(waitFor([&] {
      from.feed().order("S0", ++id);
      return in.received() > received;
    }));
    // Nothing more to send: a heartbeat every second, which the announcements don't delay
    const uint64_t heartbeats = in.heartbeats();
    EXPECT_TRUE(waitFor([&] { return in.heartbeats() >= heartbeats + 2; }, 3000ms)) << in.heartbeats() - heartbeats;
  }
}

// An announcement goes in slices over half the interval, each with the Hello: the live messages go between them, and
// a subscriber that starts meanwhile has its symbols at the end of the announcement
TEST(Net, UdpAnnouncementInSlices) {
  constexpr uint64_t Symbols = 6000; // about 6 slices
  nntest::TestSocket socket = nntest::TestSocket::udpBound(4 << 20);
  ASSERT_TRUE(socket);
  ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(socket.port()), "libuv");
  out.set("capacity", 16384);
  out.set("announce", "1s");
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(out)), {}, Symbols);
  auto &publisher = nodeOf<UdpPublisherNode>(sender.engine, "out");
  for (uint64_t i = 0; i < Symbols; ++i) {
    sender.feed().order(("S" + std::to_string(i)).c_str(), i + 1);
  }
  ASSERT_TRUE(waitFor([&] { return publisher.sent() == Symbols; }, 20000ms));

  // The Symbol frames and Hellos of 3 seconds, with the time they came
  struct Seen {
    std::chrono::steady_clock::time_point at;
    bool hello;
    uint64_t symbol;
  };
  std::vector<Seen> seen;
  std::vector<uint64_t> aligned(8192);
  const auto end = std::chrono::steady_clock::now() + 3s;
  while (std::chrono::steady_clock::now() < end) {
    if (!socket.readable(50)) {
      continue;
    }
    const ssize_t count = socket.receive(aligned.data(), aligned.size() * 8);
    if (count <= 0) {
      continue;
    }
    const auto at = std::chrono::steady_clock::now();
    const std::span<const std::byte> frames(reinterpret_cast<const std::byte *>(aligned.data()), size_t(count));
    size_t offset = 0;
    wire::Frame frame;
    std::string error;
    while (wire::readFrame(frames, offset, frame, error) == wire::ReadResult::Ok) {
      if (frame.header.kind == wire::Kind::Hello) {
        seen.push_back({at, true, 0});
      } else if (frame.header.kind == wire::Kind::Symbol) {
        wire::SymbolView symbol;
        ASSERT_TRUE(wire::readSymbol(frame, symbol, error)) << error;
        seen.push_back({at, false, symbol.symbol.index});
      }
    }
  }
  socket.close();
  // The announcements: their frames are apart by more than 350ms (the slices go over the first 500ms of each second)
  std::vector<std::vector<Seen>> announcements(1);
  for (size_t i = 0; i < seen.size(); ++i) {
    if (i > 0 && seen[i].at - seen[i - 1].at > 350ms) {
      announcements.emplace_back();
    }
    announcements.back().push_back(seen[i]);
  }
  ASSERT_GE(announcements.size(), 3u) << seen.size(); // the first and the last may be cut
  const std::vector<Seen> &whole = announcements[1];
  std::vector<int> count(Symbols);
  size_t hellos = 0;
  for (const Seen &frame : whole) {
    if (frame.hello) {
      ++hellos;
    } else {
      ASSERT_LT(frame.symbol, Symbols);
      ++count[frame.symbol];
    }
  }
  EXPECT_EQ(std::ranges::count(count, 1), ptrdiff_t(Symbols)); // each symbol once
  EXPECT_GE(hellos, 5u);                                       // a Hello per slice
  const auto span = whole.back().at - whole.front().at;
  EXPECT_GE(span, 200ms) << std::chrono::duration_cast<std::chrono::milliseconds>(span).count() << "ms";
  EXPECT_LT(span, 900ms) << std::chrono::duration_cast<std::chrono::milliseconds>(span).count() << "ms";
  EXPECT_EQ(publisher.lostDatagrams(), 0u);
}

TEST(Net, UdpMulticast) {
  ConfigValue params = subscriberParams("address", "239.255.42.42:0", "libuv");
  params.set("interface", "127.0.0.1");
  std::unique_ptr<Receiver> receiver;
  const std::string error =
      errorOf([&] { receiver = std::make_unique<Receiver>(node("UdpSubscriber", "in", "net", params)); });
  if (receiver == nullptr) {
    GTEST_SKIP() << "no multicast on this host: " << error;
  }
  auto &in = nodeOf<UdpSubscriberNode>(receiver->engine, "in");
  ConfigValue out = publisherParams("address", "239.255.42.42:" + std::to_string(in.port()), "libuv");
  out.set("interface", "127.0.0.1");
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(out)));
  sender.feed().order("AAPL", 1);
  if (!waitFor([&] { return in.received() == 1; }, 2000ms)) {
    GTEST_SKIP() << "multicast doesn't loop back on this host";
  }
  EXPECT_EQ(in.gaps(), 0u);
}

TEST(Net, ConfigErrors) {
  Engine engine(registry(true));
  engine.addSymbolTable("main", 4);
  const auto error = [&](ConfigValue entry) { return errorOf([&] { engine.addNode(std::move(entry)); }); };
  const auto has = [](const std::string &text, std::string_view part) {
    return text.find(part) != std::string::npos ? testing::AssertionSuccess() : testing::AssertionFailure() << text;
  };
  EXPECT_TRUE(has(error(node("TcpSubscriber", "in", nullptr, subscriberParams("connect", "127.0.0.1:9", nullptr))),
                  "a TcpSubscriber publishes from a thread of its own: give the node a thread"));
  EXPECT_TRUE(has(error(node("TcpSubscriber", "in", "net", subscriberParams("connect", "127.0.0.1:9", "busy"))),
                  "io is an option of the node's thread: threads: [{name: net, io: ...}]"));
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", nullptr, publisherParams("listen", "127.0.0.1:0", nullptr))),
                  "a TcpPublisher sends from a thread of its own"));
  ConfigValue unknown = publisherParams("listen", "127.0.0.1:0", nullptr);
  unknown.set("port", 9);
  EXPECT_TRUE(
      has(error(node("TcpPublisher", "out", nullptr, unknown)), "unknown key port in the params of a TcpPublisher"));
  EXPECT_TRUE(has(error(node("UdpPublisher", "out", nullptr, publisherParams("listen", "x", nullptr))),
                  "unknown key listen in the params of a UdpPublisher"));
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", publisherParams("listen", "nowhere", nullptr))),
                  "address nowhere: host:port"));

  // latency: true, or {log, publish}
  ConfigValue latency = publisherParams("listen", "127.0.0.1:0", nullptr);
  latency.set("latency", ConfigValue::map());
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", latency)), "latency: log, publish or both"));
  latency.set("latency", ConfigValue::map()).set("print", true);
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", latency)), "unknown key print in latency: log, publish"));
  latency.set("latency", "yes");
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", latency)), "expected a boolean"));
  // A constructor that fails after its latency removes it
  latency.set("latency", true);
  latency.set("listen", "nowhere");
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", latency)), "address nowhere: host:port"));
  EXPECT_TRUE(engine.latencies().empty());

  // snapshot: a boolean
  ConfigValue snapshot = subscriberParams("connect", "127.0.0.1:9", nullptr);
  snapshot.set("snapshot", "yes");
  EXPECT_TRUE(has(error(node("TcpSubscriber", "in", "net", snapshot)), "expected a boolean"));
  snapshot = publisherParams("listen", "127.0.0.1:0", nullptr);
  snapshot.set("snapshot", 1);
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", snapshot)), "expected a boolean"));

  // tls
  ConfigValue tls = publisherParams("listen", "127.0.0.1:0", nullptr);
  tls.set("tls", tlsOf({{"cert", "cert.pem"}}));
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", tls)), "tls needs cert and key"));
  tls.set("tls", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}, {"ca", "cert.pem"}}));
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", tls)), "unknown key ca in tls: cert, key, clientCa"));
  tls.set("tls", tlsOf({{"cert", "missing.pem"}, {"key", "key.pem"}}));
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", tls)), "missing.pem"));
  tls.set("tls", true);
  EXPECT_TRUE(has(error(node("TcpPublisher", "out", "io", tls)), "tls of a publisher: {cert, key, clientCa}"));
  ConfigValue subscriberTls = subscriberParams("connect", "127.0.0.1:9", nullptr);
  subscriberTls.set("tls", "yes");
  EXPECT_TRUE(has(error(node("TcpSubscriber", "in", "net", subscriberTls)), "tls of a subscriber: true, or {ca,"));
  subscriberTls.set("tls", tlsOf({{"cert", "client-cert.pem"}}));
  EXPECT_TRUE(has(error(node("TcpSubscriber", "in", "net", subscriberTls)), "tls needs both cert and key"));
  subscriberTls.set("tls", tlsOf({{"ca", "missing.pem"}}));
  EXPECT_TRUE(has(error(node("TcpSubscriber", "in", "net", subscriberTls)), "missing.pem"));

  ConfigValue tiny = publisherParams("address", "127.0.0.1:9", nullptr);
  tiny.set("maxDatagram", 63);
  EXPECT_TRUE(has(error(node("UdpPublisher", "out", "io", tiny)), "maxDatagram of 63 bytes: at least 64"));

  // quic
  ConfigValue quic = publisherParams("address", "239.1.1.1:9000", nullptr);
  quic.set("quic", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}));
  if (native::engine::netio::Quic::available()) {
    EXPECT_TRUE(has(error(node("UdpPublisher", "out", "io", quic)), "quic: address is where the publisher listens"));
    quic.set("address", "127.0.0.1:0");
    quic.set("ttl", 2);
    EXPECT_TRUE(has(error(node("UdpPublisher", "out", "io", quic)), "ttl is for multicast, not quic"));
    ConfigValue sized = publisherParams("address", "127.0.0.1:0", nullptr);
    sized.set("quic", tlsOf({{"cert", "cert.pem"}, {"key", "key.pem"}}));
    sized.set("maxDatagram", 9000);
    EXPECT_TRUE(has(error(node("UdpPublisher", "out", "io", sized)),
                    "maxDatagram is not for quic: the connection sets the size of its datagrams"));
    quic.set("quic", tlsOf({{"cert", "cert.pem"}}));
    EXPECT_TRUE(has(error(node("UdpPublisher", "out", "io", quic)), "quic needs cert and key"));
    ConfigValue subscriberQuic = subscriberParams("address", "127.0.0.1:9", nullptr);
    subscriberQuic.set("quic", "yes");
    EXPECT_TRUE(has(error(node("UdpSubscriber", "in", "net", subscriberQuic)), "quic of a subscriber: true, or {ca,"));
    subscriberQuic.set("quic", tlsOf({{"ca", "cert.pem"}, {"capath", "x"}}));
    EXPECT_TRUE(has(error(node("UdpSubscriber", "in", "net", subscriberQuic)),
                    "unknown key capath in quic: ca, cert, key, serverName"));
  } else {
    EXPECT_TRUE(has(error(node("UdpPublisher", "out", "io", quic)), "quic needs a build with -DNNATIVE_HTTP3=ON"));
  }

  // The capacities of a vector message are needed
  ConfigValue params = subscriberParams("connect", "127.0.0.1:9", nullptr);
  params.set("messages", ConfigValue::map()).set("Book", "md.Book");
  engine.addNode(node("TcpSubscriber", "in", "net", params));
  EXPECT_TRUE(has(errorOf([&] { engine.start(); }), "message Book of type md.Book has 2 arrays: give 2 capacities"));
}

// A subscriber that never reads is dropped when maxClientBuffer bytes wait for it; the others go on
TEST(Net, TcpSlowClient) {
  ConfigValue params = publisherParams("listen", "127.0.0.1:0", "libuv");
  params.set("maxClientBuffer", 4096);
  Sender sender(node("TcpPublisher", "out", nullptr, std::move(params)));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  nntest::TestSocket socket = nntest::TestSocket::tcp(publisher.port(), 4096);
  ASSERT_TRUE(socket);
  ASSERT_TRUE(waitFor([&] { return publisher.clients() == 1; }));
  ASSERT_TRUE(waitFor([&] {
    for (int i = 0; i < 100; ++i) {
      sender.feed().book("AAPL", 4);
    }
    return publisher.slowClients() == 1;
  }));
  EXPECT_EQ(publisher.clients(), 0u);
  socket.close();
}

// A UDP subscriber that starts late gets the names and symbols from the next announcement, and no gap
TEST(Net, UdpLateSubscriber) {
  uint16_t port;
  {
    Receiver first(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")));
    port = nodeOf<UdpSubscriberNode>(first.engine, "in").port();
  }
  ConfigValue params = publisherParams("address", "127.0.0.1:" + std::to_string(port), "libuv");
  params.set("announce", "20ms");
  Sender sender(node("UdpPublisher", "out", nullptr, std::move(params)));
  sender.feed().order("AAPL", 1); // nobody receives it
  sender.feed().order("MSFT", 2);
  ASSERT_TRUE(waitFor([&] { return nodeOf<UdpPublisherNode>(sender.engine, "out").sent() == 2; }));
  Receiver late(
      node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:" + std::to_string(port), "libuv")));
  auto &in = nodeOf<UdpSubscriberNode>(late.engine, "in");
  ASSERT_TRUE(waitFor([&] {
    sender.feed().order("AAPL", 3);
    std::this_thread::sleep_for(5ms);
    return in.received() >= 2;
  }));
  EXPECT_EQ(in.gaps(), 0u) << "it starts at the first message it can read";
  std::lock_guard lock(late.collector().mutex);
  EXPECT_EQ(late.collector().orders.front(), "AAPL:3:30:7");
}
