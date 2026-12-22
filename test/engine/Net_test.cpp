#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/LatencyMonitorNode.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/Registry.hpp>

#include "test_msgs.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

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
    _orders = registerMsg<OrderMsg>("Orders");
    _book = registerMsg<BookMsg>("Book", {4, 2});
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

private:
  Publisher _orders, _book;
};

/// Receives Orders (as version 2) and Book, on the thread of the network subscriber
class CollectorNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<OrderV2Msg, &CollectorNode::onOrder>(*this, "Orders");
    engine().subscribeMsg<BookMsg, &CollectorNode::onBook>(*this, "Book");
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

/// Keeps the LatencyMsg it gets, on the thread of the LatencyMonitor
class LatencyCollectorNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<LatencyMsg, &LatencyCollectorNode::onLatency>(*this, "Latency"); }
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

Registry &registry(bool withV2) {
  const auto make = [](bool v2) {
    Registry r;
    r.addMessage<OrderMsg>();
    if (v2) {
      r.addMessage<OrderV2Msg>();
    }
    r.addMessage<BookMsg>();
    r.addNode("NetFeedNode", nodeFactory<NetFeedNode>());
    r.addNode("CollectorNode", nodeFactory<CollectorNode>());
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
  explicit Sender(ConfigValue publisher, const std::function<void(Engine &)> &setup = {}) : engine(registry(false)) {
    engine.addSymbolTable("main", 16);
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
  explicit Receiver(ConfigValue subscriber, const std::function<void(Engine &)> &setup = {}) : engine(registry(true)) {
    engine.addSymbolTable("main", 16);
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

} // namespace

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

TEST_P(NetModes, Tcp) {
  Sender sender(node("TcpPublisher", "out", nullptr, publisherParams("listen", "127.0.0.1:0", GetParam())));
  auto &publisher = nodeOf<TcpPublisherNode>(sender.engine, "out");
  ASSERT_NE(publisher.port(), 0);
  Receiver receiver(node("TcpSubscriber", "in", "net",
                         subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), GetParam())));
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
    EXPECT_EQ(collector.orders.front(), "MSFT:1:10:0") << "symbols by name, version 1 read as version 2";
    EXPECT_EQ(collector.orders.back(), "AAPL:100:1000:0");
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
  EXPECT_EQ(collector.orders[1], "AAPL:2:20:0");
  EXPECT_EQ(collector.books.front(), "MSFT:100x1 101x2 ");
  EXPECT_EQ(subscriber.gaps(), 0u);
  EXPECT_EQ(subscriber.invalidDatagrams(), 0u);
}

// A subscriber that falls behind gets the latest value of each symbol instead of every message, then every message
// again
TEST_P(NetModes, TcpConflates) {
  ConfigValue params = publisherParams("listen", "127.0.0.1:0", GetParam());
  params.set("conflate", true);
  params.set("conflateAfter", 65536);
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

INSTANTIATE_TEST_SUITE_P(All,
                         NetModes,
                         testing::Values("libuv", "busy"),
                         [](const testing::TestParamInfo<const char *> &info) { return std::string(info.param); });

// Datagrams written here, to see what the subscriber does with lost and late ones
TEST(Net, UdpGaps) {
  Receiver receiver(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", "libuv")));
  auto &in = nodeOf<UdpSubscriberNode>(receiver.engine, "in");
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(in.port());
  to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const auto send = [&](const std::string &datagram) {
    sendto(fd, datagram.data(), datagram.size(), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
  };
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
  close(fd);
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
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  int small = 4096;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(publisher.port());
  to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(connect(fd, reinterpret_cast<const sockaddr *>(&to), sizeof(to)), 0);
  ASSERT_TRUE(waitFor([&] { return publisher.clients() == 1; }));
  ASSERT_TRUE(waitFor([&] {
    for (int i = 0; i < 100; ++i) {
      sender.feed().book("AAPL", 4);
    }
    return publisher.slowClients() == 1;
  }));
  EXPECT_EQ(publisher.clients(), 0u);
  close(fd);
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
  EXPECT_EQ(late.collector().orders.front(), "AAPL:3:30:0");
}
