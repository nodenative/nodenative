// MsgPublisher<T, S>: publish() takes a T and S::Id, checked at compile time; handlers may take S::Id
#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/Node.hpp>

#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace native::engine;
using namespace test_msgs;

namespace msg_pub {

struct StockSym {
  NN_SYM("mp.Stock", 1)
  MainSymbol h;
  uint32_t lotSize;
  uint32_t _pad0;
  NN_FIELDS(StockSym, h, lotSize)
};

/// A sibling of StockSym
struct FutureSym {
  NN_SYM("mp.Future", 1)
  MainSymbol h;
  uint64_t expiry;
  NN_FIELDS(FutureSym, h, expiry)
};

} // namespace msg_pub

using namespace msg_pub;

namespace {

/// p.publish(a...) compiles
template <typename P, typename... A>
concept Publishes = requires(const P &p, A... a) { p.publish(a...); };

using Orders = MsgPublisher<OrderMsg, StockSym>;
static_assert(Publishes<Orders, StockSym::Id, OrderMsg>);
static_assert(!Publishes<Orders, SymbolId, OrderMsg>, "a SymbolId is made an ID of the table: StockSym::Id(id)");
static_assert(!Publishes<Orders, FutureSym::Id, OrderMsg>, "the ID of another table");
static_assert(!Publishes<Orders, MainSymbol::Id, OrderMsg>, "the ID of a level of the table: its type is S");
static_assert(!Publishes<Orders, StockSym::Id, BoolMsg>, "another message type");
static_assert(!Publishes<Orders, OrderMsg>, "no symbol");
static_assert(std::is_same_v<Orders::Id, StockSym::Id> && std::is_same_v<Orders::Msg, OrderMsg>);
static_assert(std::is_convertible_v<Orders, Publisher> && sizeof(Orders) == sizeof(Publisher), "a Publisher");
static_assert(Publishes<Publisher, SymbolId, BoolMsg>, "which takes any SymbolId and struct");

using Status = MsgPublisher<BoolMsg, NoSymbol>;
static_assert(Publishes<Status, BoolMsg> && Publishes<Status, SymbolId, BoolMsg> && Publishes<Status, int, BoolMsg>,
              "about no symbol: UndefinedSymbol, or any number");
static_assert(!Publishes<Status, StockSym::Id, BoolMsg> && !Publishes<Status, SymbolId, OrderMsg>);
static_assert(std::is_same_v<Status::Id, SymbolId>);

static_assert(std::is_same_v<decltype(std::declval<Dispatcher &>().publisher<OrderMsg, StockSym>()), Orders>);
static_assert(std::is_same_v<
              decltype(std::declval<Engine &>().registerMsg<OrderMsg, StockSym>(std::declval<const NodeBase &>(), "")),
              Orders>);

// The symbol a handler takes: a SymbolId if it can, as before (a generic lambda too), else S::Id
using ById = void (*)(StockSym::Id, const OrderMsg &);
using BySymbolId = void (*)(SymbolId, const OrderMsg &);
const auto generic = [](auto, const OrderMsg &) {};
static_assert(std::is_same_v<decltype(detail::symbolArg<StockSym, OrderMsg, ById>(0)), StockSym::Id>);
static_assert(std::is_same_v<decltype(detail::symbolArg<StockSym, OrderMsg, BySymbolId>(0)), SymbolId>);
static_assert(std::is_same_v<decltype(detail::symbolArg<StockSym, OrderMsg, decltype(generic) &>(0)), SymbolId>);
static_assert(std::is_same_v<decltype(detail::symbolArg<NoSymbol, OrderMsg, BySymbolId>(0)), SymbolId>);

struct Watch {
  void onOrder(StockSym::Id stock, const OrderMsg &order) { received.emplace_back(stock.id, order.orderId); }
  void onStatus(SymbolId symbol, const BoolMsg &) { status.push_back(symbol); }
  std::vector<std::pair<SymbolId, uint64_t>> received;
  std::vector<SymbolId> status;
};
static_assert(std::is_same_v<decltype(detail::symbolArg<StockSym, OrderMsg, decltype(&Watch::onOrder), Watch &>(0)),
                             StockSym::Id>);

using Received = std::vector<std::pair<SymbolId, uint64_t>>;

OrderMsg order(uint64_t id) {
  OrderMsg msg{};
  msg.orderId = id;
  return msg;
}

/// Publishes Orders about its stocks, and Status about none
class FeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _orders = registerMsg<OrderMsg, StockSym>("Orders");
    _status = registerMsg<BoolMsg, NoSymbol>("Status");
  }
  PublishResult send(const char *name, uint64_t id) {
    StockSym stock{};
    stock.h = MainSymbol::of(name);
    SymbolTable<StockSym> stocks = engine().getSymbolTable<StockSym>();
    return _orders.publish(StockSym::Id(stocks.getIndex(stock)), order(id));
  }
  PublishResult status() const { return _status.publish(BoolMsg{}); }

private:
  MsgPublisher<OrderMsg, StockSym> _orders;
  MsgPublisher<BoolMsg, NoSymbol> _status;
};

/// Subscribes with methods and a function that take the ID of the stock, and reads Orders from a Disruptor node
class WatchNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    subscribeMsg<OrderMsg, StockSym, &WatchNode::onOrder>("Orders");
    subscribeMsg<OrderMsg, StockSym>("Orders", _byFunction);
    subscribeMsg<BoolMsg, NoSymbol, &WatchNode::onStatus>("Status");
    _bus = engine().addDisruptorSubscriber(this, "bus");
    _bus.subscribeMsg<OrderMsg, StockSym, &WatchNode::onBus>("Orders");
    _bus.subscribeMsg<OrderMsg, StockSym>("Orders", _byFunction);
  }
  void onOrder(StockSym::Id stock, const OrderMsg &msg) { byMethod.emplace_back(stock.id, msg.orderId); }
  void onStatus(SymbolId symbol, const BoolMsg &) { status.push_back(symbol); }
  void onBus(StockSym::Id stock, const OrderMsg &msg) { byBus.emplace_back(stock.id, msg.orderId); }
  uint64_t poll() { return _bus.poll(); }

  Received byMethod, byBus;
  std::vector<SymbolId> status;
  std::vector<StockSym::Id> functionIds;

private:
  struct ByFunction {
    WatchNode *node;
    void operator()(StockSym::Id stock, const OrderMsg &) const { node->functionIds.push_back(stock); }
  };
  ByFunction _byFunction{this};
  DisruptorSubscriber _bus;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<StockSym>();
    r.addMessage<OrderMsg>();
    r.addMessage<BoolMsg>();
    r.addNode("FeedNode", nodeFactory<FeedNode>());
    r.addNode("WatchNode", nodeFactory<WatchNode>());
    return r;
  }();
  return registry;
}

} // namespace

TEST(MsgPublisher, Dispatcher) {
  Dispatcher orders("Orders", msgInfo<OrderMsg>());
  Watch watch;
  orders.subscribe<OrderMsg, StockSym, &Watch::onOrder>(watch);
  Received byId, bySymbolId;
  auto takesId = [&](StockSym::Id stock, const OrderMsg &msg) { byId.emplace_back(stock.id, msg.orderId); };
  auto takesSymbolId = [&](SymbolId symbol, const OrderMsg &msg) { bySymbolId.emplace_back(symbol, msg.orderId); };
  orders.subscribe<OrderMsg, StockSym>(takesId);
  orders.subscribe<OrderMsg, StockSym>(takesSymbolId);
  const Orders publisher = orders.publisher<OrderMsg, StockSym>();
  const Publisher untyped = publisher;
  EXPECT_EQ(publisher.publish(StockSym::Id(1), order(1)), PublishResult::NotStarted);
  orders.start();

  EXPECT_EQ(publisher.publish(StockSym::Id(3), order(1)), PublishResult::Ok);
  EXPECT_EQ(publisher.publish(StockSym::Id(), order(2)), PublishResult::Ok) << "UndefinedSymbol, the default";
  EXPECT_EQ(untyped.publish(SymbolId(5), order(3)), PublishResult::Ok) << "kept as a Publisher, any SymbolId";
  const Received expected{{3, 1}, {UndefinedSymbol, 2}, {5, 3}};
  EXPECT_EQ(watch.received, expected);
  EXPECT_EQ(byId, expected);
  EXPECT_EQ(bySymbolId, expected);
  EXPECT_EQ(Orders().publish(StockSym::Id(3), order(1)), PublishResult::NotStarted) << "made by no dispatcher";

  Dispatcher status("Status", msgInfo<BoolMsg>());
  status.subscribe<BoolMsg, NoSymbol, &Watch::onStatus>(watch);
  const Status statusPublisher = status.publisher<BoolMsg, NoSymbol>();
  status.start();
  EXPECT_EQ(statusPublisher.publish(BoolMsg{}), PublishResult::Ok);
  EXPECT_EQ(statusPublisher.publish(7, BoolMsg{}), PublishResult::Ok) << "any number";
  EXPECT_EQ(watch.status, (std::vector<SymbolId>{UndefinedSymbol, 7}));
}

TEST(MsgPublisher, Nodes) {
  Engine engine(registry());
  engine.configure(parseYaml(R"(
symbols: [{ type: mp.Stock, capacity: 8 }]
nodes:
  - { type: Disruptor, name: bus, params: { capacity: 64, messages: [Orders] } }
  - { type: FeedNode, name: feed }
  - { type: WatchNode, name: watch }
)",
                             "test.yaml"));
  engine.start();
  auto &feed = dynamic_cast<FeedNode &>(*engine.findNode("feed"));
  auto &watch = dynamic_cast<WatchNode &>(*engine.findNode("watch"));
  EXPECT_EQ(feed.send("AAPL", 1), PublishResult::Ok);
  EXPECT_EQ(feed.send("MSFT", 2), PublishResult::Ok);
  EXPECT_EQ(feed.send("AAPL", 3), PublishResult::Ok);
  EXPECT_EQ(feed.status(), PublishResult::Ok);
  EXPECT_EQ(watch.poll(), 3u);
  engine.stop();

  const Received expected{{0, 1}, {1, 2}, {0, 3}};
  EXPECT_EQ(watch.byMethod, expected);
  EXPECT_EQ(watch.byBus, expected) << "through the Disruptor";
  const std::vector<StockSym::Id> ids{StockSym::Id(0), StockSym::Id(1), StockSym::Id(0)};
  EXPECT_EQ(watch.functionIds.size(), 6u);
  EXPECT_EQ(std::vector<StockSym::Id>(watch.functionIds.begin(), watch.functionIds.begin() + 3), ids);
  EXPECT_EQ(std::vector<StockSym::Id>(watch.functionIds.begin() + 3, watch.functionIds.end()), ids) << "the bus";
  EXPECT_EQ(watch.status, (std::vector<SymbolId>{UndefinedSymbol}));
}
