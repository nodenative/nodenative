#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/Node.hpp>

#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace test_msgs;

namespace {

std::vector<std::string> phaseLog;

/// Logs its phases as "name:phase", and throws in the phase its params name in fail
class RecordingNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { log("init"); }
  void preStartReceive() override { log("preStartReceive"); }
  void startReceive() override { log("startReceive"); }
  void preStartPublish() override { log("preStartPublish"); }
  void startPublish() override { log("startPublish"); }
  void preStopPublish() override { log("preStopPublish"); }
  void stopPublish() override { log("stopPublish"); }
  void preStopReceive() override { log("preStopReceive"); }
  void stopReceive() override { log("stopReceive"); }

private:
  void log(const std::string &phase) {
    phaseLog.push_back(name() + ":" + phase);
    if (params().has("fail") && params()["fail"].asString() == phase) {
      throw std::runtime_error("boom");
    }
  }
};

class OtherNode : public RecordingNode {
public:
  using RecordingNode::RecordingNode;
};

/// Publishes its param value on TradingStatus when it starts publishing
class StatusNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _status = registerMsg<BoolMsg, NoSymbol>("TradingStatus"); }
  void startPublish() override {
    BoolMsg msg{};
    msg.value = params()["value"].asBool();
    _result = _status.publish(SymbolId(params()["symbol"].asUnsigned()), msg);
  }
  PublishResult _result = PublishResult::NotStarted;

private:
  Publisher _status;
};

/// Receives TradingStatus
class WatchNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { subscribeMsg<BoolMsg, NoSymbol, &WatchNode::onStatus>("TradingStatus"); }
  void onStatus(SymbolId symbol, const BoolMsg &msg) { received.emplace_back(symbol, msg.value != 0); }
  std::vector<std::pair<SymbolId, bool>> received;
};

/// Created by a factory, which gives it more than the config
class LimitNode : public NodeBase {
public:
  LimitNode(Engine &engine, const NodeConfig &config, int64_t limit) : NodeBase(engine, config), limit(limit) {}
  int64_t limit;
};

std::unique_ptr<NodeBase> createLimitNode(Engine &engine, const NodeConfig &config) {
  return std::make_unique<LimitNode>(engine, config, config.config["params"]["limit"].asInt() * 2);
}

std::unique_ptr<NodeBase> createNothing(Engine &, const NodeConfig &) { return nullptr; }

ConfigValue nodeEntry(const char *type, const char *name = nullptr, ConfigValue params = {}) {
  ConfigValue entry = ConfigValue::map();
  entry.setLocation(std::string("test.yaml:") + (name ? name : type));
  entry.set("type", type);
  if (name != nullptr) {
    entry.set("name", name).setLocation("test.yaml:name");
  }
  if (!params.isNull()) {
    entry.set("params", std::move(params));
  }
  return entry;
}

ConfigValue fail(const char *phase) {
  ConfigValue params = ConfigValue::map();
  params.set("fail", phase);
  return params;
}

Registry &testRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<BoolMsg>();
    r.addNode("RecordingNode", nodeFactory<RecordingNode>());
    r.addNode("OtherNode", nodeFactory<OtherNode>());
    r.addNode("StatusNode", nodeFactory<StatusNode>());
    r.addNode("WatchNode", nodeFactory<WatchNode>());
    r.addNode("LimitNode", &createLimitNode);
    r.addNode("Nothing", &createNothing);
    return r;
  }();
  return registry;
}

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

} // namespace

NN_REGISTER_NODE(RecordingNode)
NN_REGISTER_NODE(LimitNode, &createLimitNode)

TEST(EngineNode, Phases) {
  phaseLog.clear();
  Engine engine(testRegistry());
  engine.addNode(nodeEntry("RecordingNode", "a"));
  engine.addNode(nodeEntry("OtherNode"));
  engine.addNode(nodeEntry("RecordingNode", "c"));
  EXPECT_EQ(engine.nodeCount(), 3u);
  EXPECT_FALSE(engine.running());
  engine.start();
  EXPECT_TRUE(engine.running());
  const std::vector<std::string> started{
      "a:init",          "OtherNode:init",          "c:init",
      "a:preStartReceive", "OtherNode:preStartReceive", "c:preStartReceive",
      "a:startReceive",  "OtherNode:startReceive",  "c:startReceive",
      "a:preStartPublish", "OtherNode:preStartPublish", "c:preStartPublish",
      "a:startPublish",  "OtherNode:startPublish",  "c:startPublish"};
  EXPECT_EQ(phaseLog, started);

  phaseLog.clear();
  engine.stop();
  EXPECT_FALSE(engine.running());
  const std::vector<std::string> stopped{
      "c:preStopPublish", "OtherNode:preStopPublish", "a:preStopPublish",
      "c:stopPublish",    "OtherNode:stopPublish",    "a:stopPublish",
      "c:preStopReceive", "OtherNode:preStopReceive", "a:preStopReceive",
      "c:stopReceive",    "OtherNode:stopReceive",    "a:stopReceive"};
  EXPECT_EQ(phaseLog, stopped);

  phaseLog.clear();
  engine.stop();
  EXPECT_TRUE(phaseLog.empty()) << "stop() twice does nothing";
  EXPECT_EQ(errorOf([&] { engine.start(); }), "a stopped engine can't start again");
}

TEST(EngineNode, InstancesOfOneType) {
  Engine engine(testRegistry());
  ConfigValue small = ConfigValue::map();
  small.set("limit", 10);
  ConfigValue large = ConfigValue::map();
  large.set("limit", 500);
  ConfigValue entry = nodeEntry("LimitNode", "small", small);
  entry.set("thread", 1);
  NodeBase *first = engine.addNode(entry);
  NodeBase *second = engine.addNode(nodeEntry("LimitNode", "large", large));
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  EXPECT_EQ(engine.findNode("small"), first);
  EXPECT_EQ(engine.findNode("large"), second);
  EXPECT_EQ(engine.findNode("LimitNode"), nullptr);
  EXPECT_EQ(first->type(), "LimitNode");
  EXPECT_EQ(first->thread(), "1");
  EXPECT_EQ(second->thread(), "");
  EXPECT_EQ(first->params()["limit"].asInt(), 10);
  EXPECT_EQ(dynamic_cast<LimitNode &>(*first).limit, 20) << "made by its factory";
  EXPECT_EQ(dynamic_cast<LimitNode &>(*second).limit, 1000);
  EXPECT_EQ(&first->engine(), &engine);
}

TEST(EngineNode, Names) {
  Engine engine(testRegistry());
  NodeBase *node = engine.addNode(nodeEntry("RecordingNode"));
  ASSERT_NE(node, nullptr);
  EXPECT_EQ(node->name(), "RecordingNode") << "the type without a name";
  EXPECT_EQ(errorOf([&] { engine.addNode(nodeEntry("RecordingNode")); }),
            "test.yaml:RecordingNode: two nodes are named RecordingNode: give each node of this type a name");
  engine.addNode(nodeEntry("RecordingNode", "a"));
  EXPECT_EQ(errorOf([&] { engine.addNode(nodeEntry("OtherNode", "a")); }),
            "test.yaml:name: two nodes are named a: give each a different name");
  EXPECT_EQ(errorOf([&] { engine.addNode(nodeEntry("RecordingNode", "")); }),
            "test.yaml:name: a node name can't be empty");
  EXPECT_EQ(engine.nodeCount(), 2u);
}

TEST(EngineNode, ConfigErrors) {
  Engine engine(testRegistry());
  EXPECT_EQ(errorOf([&] { engine.addNode(nodeEntry("NoSuchNode")); }), "unknown node type NoSuchNode");
  ConfigValue noType = ConfigValue::map();
  noType.setLocation("test.yaml:3");
  noType.set("name", "x");
  EXPECT_EQ(errorOf([&] { engine.addNode(noType); }), "test.yaml:3: missing type");
  EXPECT_EQ(errorOf([&] { engine.addNode(ConfigValue("RecordingNode").setLocation("test.yaml:4")); }),
            "test.yaml:4: expected a node (a map), found a text");
  ConfigValue badThread = nodeEntry("RecordingNode");
  badThread.set("thread", true).setLocation("test.yaml:5");
  EXPECT_EQ(errorOf([&] { engine.addNode(badThread); }), "test.yaml:5: expected a text, found a boolean");
  EXPECT_EQ(errorOf([&] { engine.addNode(nodeEntry("Nothing")); }), "the factory of node type Nothing returned no node");
  EXPECT_EQ(engine.nodeCount(), 0u);
}

TEST(EngineNode, Disabled) {
  Engine engine(testRegistry());
  ConfigValue entry = nodeEntry("RecordingNode", "off");
  entry.set("enabled", false);
  EXPECT_EQ(engine.addNode(entry), nullptr);
  EXPECT_EQ(engine.findNode("off"), nullptr);
  ConfigValue unknown = nodeEntry("NoSuchNode");
  unknown.set("enabled", false);
  EXPECT_EQ(errorOf([&] { engine.addNode(unknown); }), "unknown node type NoSuchNode")
      << "the type is checked even when disabled";
  entry.set("enabled", true);
  EXPECT_NE(engine.addNode(entry), nullptr);
}

TEST(EngineNode, Messages) {
  Engine engine(testRegistry());
  engine.addMessage("TradingStatus", "bool");
  ConfigValue params = ConfigValue::map();
  params.set("value", true);
  params.set("symbol", 7);
  auto *status = dynamic_cast<StatusNode *>(engine.addNode(nodeEntry("StatusNode", "status", params)));
  auto *watch = dynamic_cast<WatchNode *>(engine.addNode(nodeEntry("WatchNode")));
  ASSERT_NE(status, nullptr);
  ASSERT_NE(watch, nullptr);
  engine.start();
  EXPECT_EQ(status->_result, PublishResult::Ok);
  EXPECT_EQ(watch->received, (std::vector<std::pair<SymbolId, bool>>{{7, true}}))
      << "the watcher was subscribed before the status node published, although it comes after it";
}

TEST(EngineNode, PublishersAndSubscribers) {
  Engine engine(testRegistry());
  engine.addMessage("TradingStatus", "bool");
  ConfigValue params = ConfigValue::map();
  params.set("value", false);
  params.set("symbol", 1);
  NodeBase *status = engine.addNode(nodeEntry("StatusNode", "status", params));
  NodeBase *watchA = engine.addNode(nodeEntry("WatchNode", "watchA"));
  NodeBase *watchB = engine.addNode(nodeEntry("WatchNode", "watchB"));
  engine.start();

  const Dispatcher &trading = engine.getDispatcher<BoolMsg>("TradingStatus");
  ASSERT_EQ(trading.publishers().size(), 1u);
  EXPECT_EQ(trading.publishers()[0].node, status);
  EXPECT_EQ(trading.publishers()[0].info->version, 1u);
  ASSERT_EQ(trading.subscribers().size(), 2u);
  EXPECT_EQ(trading.subscribers()[0].node, watchA);
  EXPECT_EQ(trading.subscribers()[1].node, watchB);
  EXPECT_EQ(engine.describeMessages(), "TradingStatus (bool v1): published by status; subscribed by watchA, watchB\n");

  Dispatcher outside("Orders", msgInfo<OrderV2Msg>());
  auto ignore = [](SymbolId, const OrderMsg &) {};
  outside.subscribe<OrderMsg, NoSymbol>(ignore);
  outside.publisher<OrderV2Msg, NoSymbol>();
  outside.publisher<OrderV2Msg, NoSymbol>();
  EXPECT_EQ(outside.publishers().size(), 1u) << "one version of one publisher is kept once";
  EXPECT_EQ(outside.describe(), "Orders (trading.Order v2): published by (no node); subscribed by (no node) v1");
}

TEST(EngineNode, NoPublisher) {
  phaseLog.clear();
  Engine engine(testRegistry());
  engine.addMessage("ConnectionStatus", "bool"); // in the config, but no node publishes it
  engine.addNode(nodeEntry("RecordingNode", "a"));
  engine.addNode(nodeEntry("WatchNode", "watch")); // subscribes TradingStatus
  try {
    engine.start();
    FAIL() << "no error";
  } catch (const std::invalid_argument &e) {
    EXPECT_STREQ(e.what(), "no publisher for these messages:\n"
                           "  ConnectionStatus (bool v1)\n"
                           "  TradingStatus (bool v1): subscribed by watch");
  }
  EXPECT_EQ(phaseLog, (std::vector<std::string>{"a:init"})) << "checked after init, before any node receives";
  EXPECT_FALSE(engine.running());
}

TEST(EngineNode, NodesAddMessages) {
  Engine engine(testRegistry());
  ConfigValue params = ConfigValue::map();
  params.set("value", true);
  params.set("symbol", 3);
  NodeBase *watch = engine.addNode(nodeEntry("WatchNode")); // subscribes before anyone publishes
  NodeBase *first = engine.addNode(nodeEntry("StatusNode", "first", params));
  NodeBase *second = engine.addNode(nodeEntry("StatusNode", "second", params));
  EXPECT_EQ(engine.findDispatcher("TradingStatus"), nullptr) << "created in init()";
  engine.start();

  const Dispatcher *trading = engine.findDispatcher("TradingStatus");
  ASSERT_NE(trading, nullptr) << "the first node creates it";
  EXPECT_EQ(trading->type(), "bool");
  ASSERT_EQ(trading->publishers().size(), 2u) << "the next ones share it";
  EXPECT_EQ(trading->publishers()[0].node, first);
  EXPECT_EQ(trading->publishers()[1].node, second);
  EXPECT_EQ(trading->subscribers()[0].node, watch);
  EXPECT_EQ(dynamic_cast<WatchNode &>(*watch).received.size(), 2u);
}

/// Publishes a book, with its capacities, as another type on TradingStatus when its params say so
class BookNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    if (params().has("wrongType")) {
      registerMsg<OrderMsg, NoSymbol>("TradingStatus");
    }
    _book = registerMsg<BookMsg, NoSymbol>("Book", {uint32_t(params()["levels"].asUnsigned()), 4});
  }
  Publisher _book;
};

TEST(EngineNode, MessageTypes) {
  Registry registry;
  registry.addNode("BookNode", nodeFactory<BookNode>());
  registry.addNode("WatchNode", nodeFactory<WatchNode>());
  {
    Engine engine(registry);
    ConfigValue small = ConfigValue::map();
    small.set("levels", 5);
    ConfigValue large = ConfigValue::map();
    large.set("levels", 50);
    engine.addNode(nodeEntry("BookNode", "small", small));
    engine.addNode(nodeEntry("BookNode", "large", large));
    engine.start();
    const Dispatcher &book = engine.getDispatcher<BookMsg>("Book");
    EXPECT_EQ(std::vector<uint32_t>(book.capacities().begin(), book.capacities().end()),
              (std::vector<uint32_t>{50, 4}))
        << "the largest the publishers need";
  }
  Engine engine(registry);
  ConfigValue wrong = ConfigValue::map();
  wrong.set("wrongType", true);
  wrong.set("levels", 1);
  engine.addNode(nodeEntry("WatchNode"));
  engine.addNode(nodeEntry("BookNode", "wrong", wrong));
  try {
    engine.start();
    FAIL() << "no error";
  } catch (const std::runtime_error &e) {
    EXPECT_STREQ(e.what(), "node wrong, init: message TradingStatus has type bool, not trading.Order");
    EXPECT_THROW(std::rethrow_if_nested(e), std::invalid_argument) << "the error of the node is nested";
  }
  EXPECT_FALSE(engine.running());
}

TEST(EngineNode, FailedStart) {
  phaseLog.clear();
  Engine engine(testRegistry());
  engine.addNode(nodeEntry("RecordingNode", "a"));
  engine.addNode(nodeEntry("RecordingNode", "b", fail("preStartPublish")));
  engine.addNode(nodeEntry("RecordingNode", "c"));
  EXPECT_EQ(errorOf([&] { engine.start(); }), "node b, preStartPublish: boom");
  EXPECT_FALSE(engine.running());
  const std::vector<std::string> log{
      "a:init",          "b:init",          "c:init",
      "a:preStartReceive", "b:preStartReceive", "c:preStartReceive",
      "a:startReceive",  "b:startReceive",  "c:startReceive",
      "a:preStartPublish", "b:preStartPublish", // fails
      "b:preStopPublish", "a:preStopPublish", // c didn't start publishing
      "b:stopPublish",    "a:stopPublish",
      "c:preStopReceive", "b:preStopReceive", "a:preStopReceive",
      "c:stopReceive",    "b:stopReceive",    "a:stopReceive"};
  EXPECT_EQ(phaseLog, log);

  phaseLog.clear();
  Engine initFails(testRegistry());
  initFails.addNode(nodeEntry("RecordingNode", "a"));
  initFails.addNode(nodeEntry("RecordingNode", "b", fail("init")));
  EXPECT_EQ(errorOf([&] { initFails.start(); }), "node b, init: boom");
  EXPECT_EQ(phaseLog, (std::vector<std::string>{"a:init", "b:init"})) << "no side started: no stop phase";
}

TEST(EngineNode, FailedStop) {
  phaseLog.clear();
  Engine engine(testRegistry());
  engine.addNode(nodeEntry("RecordingNode", "a", fail("stopPublish")));
  engine.addNode(nodeEntry("RecordingNode", "b", fail("stopReceive")));
  engine.start();
  phaseLog.clear();
  EXPECT_EQ(errorOf([&] { engine.stop(); }), "node a, stopPublish: boom") << "the first error";
  EXPECT_EQ(phaseLog.size(), 8u) << "every stop phase ran";
  EXPECT_FALSE(engine.running());
}

TEST(EngineNode, DestructorStops) {
  phaseLog.clear();
  {
    Engine engine(testRegistry());
    engine.addNode(nodeEntry("RecordingNode", "a", fail("stopReceive")));
    engine.start();
    phaseLog.clear();
  }
  EXPECT_EQ(phaseLog,
            (std::vector<std::string>{"a:preStopPublish", "a:stopPublish", "a:preStopReceive", "a:stopReceive"}));
}

// A node that can't go on fails the engine: the first error is kept, onFail() called once
TEST(EngineNode, Fail) {
  Engine engine(testRegistry());
  engine.addNode(nodeEntry("RecordingNode", "a"));
  engine.addNode(nodeEntry("RecordingNode", "b"));
  int calls = 0;
  engine.onFail([&] { ++calls; });
  engine.start();
  EXPECT_EQ(engine.failure(), "");
  EXPECT_EQ(errorOf([&] { engine.onFail([] {}); }), "Engine::onFail() after start()");
  std::thread other([&] { engine.fail(*engine.findNode("b"), "unknown symbol X"); });
  other.join();
  engine.fail(*engine.findNode("a"), "later");
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(engine.failure(), "node b: unknown symbol X");
  EXPECT_TRUE(engine.running()) << "its owner stops it";
  engine.stop();
}

TEST(EngineNode, AddAfterStart) {
  Engine engine(testRegistry());
  engine.start();
  EXPECT_EQ(errorOf([&] { engine.start(); }), "the engine is already started");
  EXPECT_EQ(errorOf([&] { engine.addNode(nodeEntry("RecordingNode")); }), "nodes are added before start()");
}

TEST(EngineNode, Registry) {
  EXPECT_EQ(Registry::instance().node("RecordingNode"), &createNode<RecordingNode>);
  EXPECT_EQ(Registry::instance().node("LimitNode"), &createLimitNode);
  EXPECT_EQ(Registry::instance().node("OtherNode"), nullptr);
  EXPECT_TRUE(Registry::instance().errors().empty());

  Registry clashing;
  clashing.addNode("LimitNode", &createLimitNode);
  clashing.addNode("LimitNode", &createLimitNode);
  EXPECT_TRUE(clashing.errors().empty()) << "the same factory twice is fine";
  clashing.addNode("LimitNode", &createNothing);
  clashing.addNode("Null", nullptr);
  EXPECT_EQ(clashing.errors(), (std::vector<std::string>{"node LimitNode is registered twice, with two factories",
                                                         "node Null has no factory"}));
  EXPECT_THROW(Engine{clashing}, std::invalid_argument);
}

namespace {

/// Subscribes Orders in version 2
class OrdersV2Node : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { subscribeMsg<OrderV2Msg, NoSymbol, &OrdersV2Node::onOrder>("Orders"); }
  void onOrder(SymbolId, const OrderV2Msg &) {}
};

/// Publishes Orders in version 1, from its constructor
class OrdersV1Node : public NodeBase {
public:
  OrdersV1Node(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _orders(registerMsg<OrderMsg, NoSymbol>("Orders")) {}

private:
  Publisher _orders;
};

/// Subscribes too late
class LateNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void startReceive() override { subscribeMsg<OrderMsg, NoSymbol, &LateNode::onOrder>("Orders"); }
  void onOrder(SymbolId, const OrderMsg &) {}
};

Registry &ordersRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<OrderV2Msg>();
    r.addNode("OrdersV2Node", nodeFactory<OrdersV2Node>());
    r.addNode("OrdersV1Node", nodeFactory<OrdersV1Node>());
    r.addNode("LateNode", nodeFactory<LateNode>());
    return r;
  }();
  return registry;
}

} // namespace

TEST(EngineNode, VersionOfTheConfig) {
  {
    Engine engine(ordersRegistry());
    engine.addMessage("Orders", "trading.Order", {}, 1);
    engine.addNode(nodeEntry("OrdersV1Node"));
    engine.addNode(nodeEntry("OrdersV2Node", "v2"));
    EXPECT_EQ(errorOf([&] { engine.start(); }),
              "node v2, init: node v2 uses trading.Order version 2 (32 bytes), newer than message Orders, "
              "trading.Order version 1 (24 bytes)");
  }
  Engine engine(ordersRegistry());
  engine.addMessage("Orders", "trading.Order"); // the newest
  EXPECT_EQ(engine.getDispatcher<OrderMsg>("Orders").info().version, 2u);
  EXPECT_EQ(errorOf([&] { engine.addMessage("Orders", "trading.Order", {}, 1); }),
            "message Orders is version 2, not 1");
  EXPECT_EQ(errorOf([&] { engine.addMessage("Other", "trading.Order", {}, 7); }),
            "message Other: type trading.Order has no version 7");
  engine.addNode(nodeEntry("OrdersV1Node"));
  engine.addNode(nodeEntry("OrdersV2Node", "v2"));
  EXPECT_EQ(errorOf([&] { engine.start(); }),
            "message Orders: subscriber v2 reads trading.Order version 2 (32 bytes), newer than publisher "
            "OrdersV1Node, trading.Order version 1 (24 bytes): nothing would set its new fields")
      << "a subscriber newer than a publisher of the process";
  EXPECT_EQ(engine.describeMessages(), "Orders (trading.Order v2): published by OrdersV1Node v1; subscribed by v2\n");
}

TEST(EngineNode, PublishersAndSubscribersOnlyBeforeTheStart) {
  Engine engine(ordersRegistry());
  engine.addNode(nodeEntry("OrdersV1Node")); // in its constructor
  engine.addNode(nodeEntry("LateNode", "late"));
  EXPECT_EQ(errorOf([&] { engine.start(); }),
            "node late, startReceive: node late adds a publisher or subscriber of Orders after the start: only in its "
            "constructor or init()");
  EXPECT_EQ(errorOf([&] { engine.addSymbolTable("main", 4); }), "symbol tables are added before start()");
}

namespace {

/// Publishes its role "book", subscribes its role "trades" (default name Trades)
class RoleNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _book = registerMsg<BoolMsg, NoSymbol>(publishName("book"));
    subscribeMsg<BoolMsg, NoSymbol, &RoleNode::onTrade>(subscribeName("trades", "Trades"));
  }
  void onTrade(SymbolId, const BoolMsg &) {}

private:
  Publisher _book;
};

/// Publishes Trades, the default name of the trades role
class TradesNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _trades = registerMsg<BoolMsg, NoSymbol>(publishName("trades", "Trades")); }

private:
  Publisher _trades;
};

Registry &rolesRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<BoolMsg>();
    r.addNode("RoleNode", nodeFactory<RoleNode>());
    r.addNode("TradesNode", nodeFactory<TradesNode>());
    r.addNode("WatchNode", nodeFactory<WatchNode>());
    return r;
  }();
  return registry;
}

ConfigValue roles(std::initializer_list<std::pair<const char *, const char *>> names) {
  ConfigValue map = ConfigValue::map();
  map.setLocation("test.yaml:roles");
  for (const auto &[role, name] : names) {
    map.set(role, name).setLocation(std::string("test.yaml:") + role);
  }
  return map;
}

} // namespace

TEST(EngineNode, Roles) {
  Engine engine(rolesRegistry());
  ConfigValue us = nodeEntry("RoleNode", "bookUS");
  us.set("publish", roles({{"book", "BookUS"}}));
  us.set("subscribe", roles({{"trades", "TradesUS"}}));
  ConfigValue eu = nodeEntry("RoleNode", "bookEU");
  eu.set("publish", roles({{"book", "BookEU"}})); // trades: the default name
  ConfigValue usTrades = nodeEntry("TradesNode", "tradesUS");
  usTrades.set("publish", roles({{"trades", "TradesUS"}}));
  engine.addNode(us);
  engine.addNode(eu);
  engine.addNode(usTrades);
  engine.addNode(nodeEntry("TradesNode", "trades")); // publishes the default name
  engine.start();
  EXPECT_EQ(engine.describeMessages(), "BookEU (bool v1): published by bookEU\n"
                                       "BookUS (bool v1): published by bookUS\n"
                                       "Trades (bool v1): published by trades; subscribed by bookEU\n"
                                       "TradesUS (bool v1): published by tradesUS; subscribed by bookUS\n");
}

TEST(EngineNode, RoleErrors) {
  {
    Engine engine(rolesRegistry());
    engine.addNode(nodeEntry("RoleNode", "book")); // no publish: book has no default
    EXPECT_EQ(errorOf([&] { engine.start(); }),
              "node book, init: test.yaml:book: node book has no message name for its publish role book: give it in "
              "publish: { book: <message name> }");
  }
  {
    Engine engine(rolesRegistry());
    ConfigValue entry = nodeEntry("RoleNode", "book");
    entry.set("publish", roles({{"book", "Book"}, {"boook", "Book2"}}));
    engine.addNode(entry);
    EXPECT_EQ(errorOf([&] { engine.start(); }),
              "node book, config: test.yaml:boook: node book of type RoleNode has no publish role boook");
  }
  {
    Engine engine(rolesRegistry());
    ConfigValue entry = nodeEntry("WatchNode", "watch");
    entry.set("subscribe", ConfigValue::list()).setLocation("test.yaml:list");
    engine.addNode(entry);
    EXPECT_EQ(errorOf([&] { engine.start(); }),
              "node watch, config: test.yaml:list: subscribe of node watch is a map from its roles to message names, "
              "found a list");
  }
}
