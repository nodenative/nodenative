#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/DisruptorNode.hpp>

#include <atomic>
#include <latch>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace test_msgs;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

ConfigValue strings(std::initializer_list<const char *> items) {
  ConfigValue list = ConfigValue::list();
  for (const char *item : items) {
    list.push(item).setLocation(std::string("test.yaml:") + item);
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

ConfigValue disruptor(const char *name, std::initializer_list<const char *> messages, uint64_t capacity = 16) {
  ConfigValue params = ConfigValue::map();
  params.set("capacity", int64_t(capacity)).setLocation("test.yaml:capacity");
  params.set("messages", strings(messages)).setLocation("test.yaml:messages");
  return node("Disruptor", name, nullptr, std::move(params));
}

// Names the message names it hears of, in order
std::vector<std::string> heard;

class ListenerNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void onRegisterMsg(Dispatcher &dispatcher) override { heard.push_back(name() + ":" + dispatcher.name()); }
};

// Publishes Orders from its constructor, then in init() Orders again and the names of its params' "init" list
class EarlyNode : public ListenerNode {
public:
  EarlyNode(Engine &engine, const NodeConfig &config)
      : ListenerNode(engine, config), _orders(registerMsg<OrderMsg>("Orders")) {}
  void init() override {
    _orders = registerMsg<OrderMsg>("Orders"); // a second time: announced once only
    for (size_t i = 0; i < params()["init"].size(); ++i) {
      _more.push_back(registerMsg<BoolMsg>(params()["init"][i].asString()));
    }
  }
  Publisher _orders;
  std::vector<Publisher> _more;
};

// Publishes Orders, Book (2 levels, 3 trades) and Status; the test calls its methods after the start
class FeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _orders = registerMsg<OrderMsg>("Orders");
    _book = registerMsg<BookMsg>(params()["book"].isNull() ? "BookUS" : params()["book"].asString(), {4, 8});
    _status = registerMsg<BoolMsg>("Status");
  }
  void order(SymbolId symbol, uint64_t id) {
    OrderMsg msg{};
    msg.orderId = id;
    msg.price = int64_t(id) * 10;
    msg.qty = uint32_t(id % 100);
    EXPECT_EQ(_orders.publish(symbol, msg), PublishResult::Ok);
  }
  void book(SymbolId symbol, uint32_t levels) {
    MsgBuffer<BookMsg> book(4, 8);
    book->instrumentId = symbol;
    for (uint32_t i = 0; i < levels; ++i) {
      BookLevel *level = book->levels().push();
      level->price = 100 + i;
      level->qty = i;
    }
    book->trades().push()->side = 7;
    EXPECT_EQ(_book.publish(symbol, *book), PublishResult::Ok);
  }
  void status(bool value) {
    BoolMsg msg{};
    msg.value = value;
    EXPECT_EQ(_status.publish(0, msg), PublishResult::Ok);
  }

private:
  Publisher _orders, _book, _status;
};

// Subscribes in init() to the Disruptor of its params, to the names of its params' "orders" and "book"
class StrategyNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    const ConfigValue &p = params();
    _bus = engine().addDisruptorSubscriber(this, p["disruptor"].asString());
    if (p.has("orders")) {
      _bus.subscribeMsg<OrderMsg, &StrategyNode::onOrder>(p["orders"].asString());
    }
    if (p.has("book")) {
      _bus.subscribeMsg<BookMsg, &StrategyNode::onBook>(p["book"].asString());
    }
    if (p.has("status")) {
      _bus.subscribeMsg<OrderMsg, &StrategyNode::onOrder>(p["status"].asString()); // the wrong type
    }
    if (p.has("drop") && p["drop"].asBool()) {
      _bus.reset();
    }
  }
  void onOrder(SymbolId symbol, const OrderMsg &msg) {
    orders.push_back(msg.orderId);
    bad += msg.price != int64_t(msg.orderId) * 10 || msg.qty != msg.orderId % 100 || symbol != msg.orderId % 7;
  }
  void onBook(SymbolId symbol, const BookMsg &msg) {
    std::vector<int64_t> prices;
    for (const BookLevel &level : msg.levels()) {
      prices.push_back(level.price);
    }
    books.push_back(prices);
    bad += msg.instrumentId != symbol || msg.trades().size() != 1 || msg.trades()[0].side != 7 ||
           msg.dims[0].capacity != msg.dims[0].count; // compacted
  }

  DisruptorSubscriber _bus;
  std::vector<uint64_t> orders;
  std::vector<std::vector<int64_t>> books;
  uint64_t bad = 0;
};

ConfigValue strategy(const char *name, const char *thread, const char *disruptor, const char *orders,
                     const char *book = nullptr) {
  ConfigValue params = ConfigValue::map();
  params.set("disruptor", disruptor);
  if (orders != nullptr) {
    params.set("orders", orders);
  }
  if (book != nullptr) {
    params.set("book", book);
  }
  return node("StrategyNode", name, thread, std::move(params));
}

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<BookMsg>();
    r.addMessage<BoolMsg>();
    r.addNode("ListenerNode", nodeFactory<ListenerNode>());
    r.addNode("EarlyNode", nodeFactory<EarlyNode>());
    r.addNode("FeedNode", nodeFactory<FeedNode>());
    r.addNode("StrategyNode", nodeFactory<StrategyNode>());
    return r;
  }();
  return registry;
}

template <typename T> T &nodeOf(Engine &engine, const char *name) { return *dynamic_cast<T *>(engine.findNode(name)); }

} // namespace

TEST(MessageFilter, Matches) {
  MessageFilter filter({"Quotes", "/Book.*/", "/Trades(US|EU)/"});
  EXPECT_TRUE(filter.matches("Quotes"));
  EXPECT_FALSE(filter.matches("QuotesUS")) << "a name matches only itself";
  EXPECT_TRUE(filter.matches("Book"));
  EXPECT_TRUE(filter.matches("BookUS"));
  EXPECT_FALSE(filter.matches("MyBook")) << "the expression matches the whole name";
  EXPECT_TRUE(filter.matches("TradesEU"));
  EXPECT_FALSE(filter.matches("TradesJP"));
  EXPECT_EQ(filter.describe(), "Quotes, /Book.*/, /Trades(US|EU)/");
  EXPECT_TRUE(MessageFilter({"/"}).matches("/")) << "one slash is a name";
  EXPECT_THROW(MessageFilter({"/Book(/"}), std::invalid_argument);
  EXPECT_THROW(MessageFilter({""}), std::invalid_argument);
}

// Every node hears of each name once, at its first publisher; a node created later hears of the names before it.
TEST(EngineNode, OnRegisterMsg) {
  heard.clear();
  Engine engine(registry());
  engine.addNode(node("ListenerNode", "first"));
  ConfigValue params = ConfigValue::map();
  params.set("init", strings({"Status"}));
  engine.addNode(node("EarlyNode", "early", nullptr, std::move(params)));
  EXPECT_EQ(heard, (std::vector<std::string>{"first:Orders", "early:Orders"}))
      << "first hears it from the constructor of early, early itself right after";
  engine.addNode(node("ListenerNode", "late"));
  EXPECT_EQ(heard.back(), "late:Orders");
  heard.clear();
  engine.start();
  EXPECT_EQ(heard, (std::vector<std::string>{"first:Status", "early:Status", "late:Status"}))
      << "Status in init(); Orders has its publisher already";
}

TEST(EngineDisruptor, Messages) {
  Engine engine(registry());
  engine.addNode(strategy("strategy", "strat", "bus", "Orders", "BookUS")); // before the Disruptor: subscribes in init
  engine.addNode(node("FeedNode", "feed", "feed"));
  engine.addNode(disruptor("bus", {"Orders", "/Book.*/"}));
  engine.start();

  auto &bus = nodeOf<DisruptorNode>(engine, "bus");
  EXPECT_EQ(bus.messages(), (std::vector<std::string>{"Orders", "BookUS"})) << "not Status";
  EXPECT_EQ(bus.describe(), "disruptor bus: messages Orders, BookUS; publishers feed; subscribers strategy");
  EXPECT_TRUE(bus.ring().usesSpsc()) << "one publishing thread, one subscriber";
  EXPECT_EQ(bus.ring().slotSize(), sizeof(SymbolId) + requiredSize(msgInfo<BookMsg>(), std::array<uint32_t, 2>{4, 8}.data()))
      << "the largest message with the capacities of its arrays";

  auto &feed = nodeOf<FeedNode>(engine, "feed");
  auto &strat = nodeOf<StrategyNode>(engine, "strategy");
  feed.order(1, 1);
  feed.status(true);
  feed.book(3, 2);
  feed.order(2, 2);
  feed.book(4, 0);
  EXPECT_EQ(strat._bus.poll(), 4u);
  EXPECT_TRUE(strat._bus.empty());
  EXPECT_EQ(strat.orders, (std::vector<uint64_t>{1, 2}));
  EXPECT_EQ(strat.books, (std::vector<std::vector<int64_t>>{{100, 101}, {}}));
  EXPECT_EQ(strat.bad, 0u);
  engine.stop();
}

TEST(EngineDisruptor, SubscribersPickMessages) {
  Engine engine(registry());
  engine.addNode(node("FeedNode", "feed", "feed"));
  engine.addNode(disruptor("bus", {"Orders", "BookUS"}));
  engine.addNode(strategy("orders", "a", "bus", "Orders"));
  engine.addNode(strategy("books", "b", "bus", nullptr, "BookUS"));
  engine.start();
  auto &bus = nodeOf<DisruptorNode>(engine, "bus");
  EXPECT_FALSE(bus.ring().usesSpsc());
  EXPECT_FALSE(bus.ring().usesCas());
  auto &feed = nodeOf<FeedNode>(engine, "feed");
  feed.order(5, 5);
  feed.book(1, 3);
  auto &orders = nodeOf<StrategyNode>(engine, "orders");
  auto &books = nodeOf<StrategyNode>(engine, "books");
  EXPECT_EQ(orders._bus.poll(), 2u) << "takes both, handles one";
  EXPECT_EQ(books._bus.poll(), 2u);
  EXPECT_EQ(orders.orders, std::vector<uint64_t>{5});
  EXPECT_TRUE(orders.books.empty());
  EXPECT_TRUE(books.orders.empty());
  EXPECT_EQ(books.books.size(), 1u);

  // A subscriber removed after the start isn't waited for
  books._bus.reset();
  EXPECT_EQ(bus.describe(), "disruptor bus: messages Orders, BookUS; publishers feed; subscribers orders");
  for (uint64_t i = 0; i < 40; ++i) {
    feed.order(i % 7, i);
    EXPECT_EQ(orders._bus.poll(), 1u);
  }
  EXPECT_EQ(orders.bad + books.bad, 0u);
}

TEST(EngineDisruptor, StartErrors) {
  const auto startError = [](auto &&addNodes) {
    Engine engine(registry());
    addNodes(engine);
    return errorOf([&] { engine.start(); });
  };
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(disruptor("bus", {"Quotes", "/Trades.*/"}));
              e.addNode(strategy("strategy", nullptr, "bus", nullptr));
            }),
            "node bus, preStartReceive: disruptor bus carries no message: no message name with a publisher matches "
            "Quotes, /Trades.*/");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(disruptor("bus", {"Orders"}));
            }),
            "node bus, preStartReceive: disruptor bus has no subscriber: nodes get one with "
            "Engine::addDisruptorSubscriber()");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(disruptor("bus", {"Orders"}));
              ConfigValue params = ConfigValue::map();
              params.set("disruptor", "bus");
              params.set("drop", true);
              e.addNode(node("StrategyNode", "strategy", nullptr, std::move(params)));
            }),
            "node bus, preStartReceive: disruptor bus has no subscriber: nodes get one with "
            "Engine::addDisruptorSubscriber()")
      << "the only subscriber was removed";
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(disruptor("bus", {"Orders"}));
              e.addNode(strategy("strategy", nullptr, "bus", "Orders", "BookUS"));
            }),
            "node bus, preStartReceive: node strategy subscribes to BookUS, which disruptor bus doesn't carry: it "
            "carries Orders");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(disruptor("bus", {"Orders", "Status"}));
              ConfigValue params = ConfigValue::map();
              params.set("disruptor", "bus");
              params.set("status", "Status");
              e.addNode(node("StrategyNode", "strategy", nullptr, std::move(params)));
            }),
            "node bus, preStartReceive: node strategy subscribes to Status as trading.Order, but it is bool");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed", "a"));
              ConfigValue params = ConfigValue::map();
              params.set("book", "BookEU");
              e.addNode(node("FeedNode", "feed2", "b", std::move(params)));
              e.addNode(disruptor("bus", {"Orders"}));
              e.addNode(strategy("strategy", nullptr, "bus", "Orders"));
            }),
            "node bus, preStartReceive: message Orders is published on the threads a and b: disruptor bus takes a "
            "message name from one thread");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(strategy("strategy", nullptr, "feed", "Orders"));
            }),
            "node strategy, init: node strategy asks for disruptor feed, a node of type FeedNode");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(strategy("strategy", nullptr, "bus", "Orders"));
            }),
            "node strategy, init: node strategy asks for disruptor bus, which is no node: ask in init() if it comes "
            "later in the config");
}

TEST(EngineDisruptor, ConfigErrors) {
  Engine engine(registry());
  EXPECT_EQ(errorOf([&] { engine.addNode(node("Disruptor", "bus")); }),
            "test.yaml:bus: a Disruptor needs params: capacity and messages");
  ConfigValue params = ConfigValue::map();
  params.set("capacity", 16);
  params.set("messages", strings({"Orders", "/Book(/"}));
  const std::string regexError = errorOf([&] { engine.addNode(node("Disruptor", "bus", nullptr, params)); });
  EXPECT_EQ(regexError.rfind("test.yaml:/Book(/: wrong regular expression /Book(/: ", 0), 0u) << regexError;
  params.set("messages", strings({"Orders"}));
  params.set("capacity", 1).setLocation("test.yaml:capacity");
  EXPECT_EQ(errorOf([&] { engine.addNode(node("Disruptor", "bus", nullptr, params)); }),
            "test.yaml:capacity: capacity: at least 2 slots");
  params.set("capacity", 16);
  params.set("slots", 16).setLocation("test.yaml:slots");
  EXPECT_EQ(errorOf([&] { engine.addNode(node("Disruptor", "bus", nullptr, params)); }),
            "test.yaml:slots: unknown key slots in the params of a Disruptor: capacity, messages");
}

TEST(EngineDisruptor, AfterStart) {
  Engine engine(registry());
  engine.addNode(node("FeedNode", "feed"));
  engine.addNode(disruptor("bus", {"Orders"}));
  engine.addNode(strategy("strategy", nullptr, "bus", "Orders"));
  engine.start();
  auto &strat = nodeOf<StrategyNode>(engine, "strategy");
  EXPECT_EQ(errorOf([&] { engine.addDisruptorSubscriber(&strat, "bus"); }),
            "node strategy adds a subscriber of disruptor bus after the start: only in its constructor or init()");
  EXPECT_EQ(errorOf([&] { strat._bus.subscribeMsg<OrderMsg, &StrategyNode::onOrder>("Orders"); }),
            "node strategy subscribes to Orders of disruptor bus after the start: only in its constructor or init()");
}

// Publishers on 2 threads, subscribers on 2 others: every subscriber gets every message of its names, each
// publisher's in order.
TEST(EngineDisruptor, Threads) {
  Engine engine(registry());
  engine.addNode(node("FeedNode", "feedA", "a"));
  ConfigValue params = ConfigValue::map();
  params.set("book", "BookEU");
  engine.addNode(node("FeedNode", "feedB", "b", std::move(params)));
  engine.addNode(disruptor("bus", {"/Book.*/"}, 8));
  engine.addNode(strategy("us", "c", "bus", nullptr, "BookUS"));
  engine.addNode(strategy("both", "d", "bus", nullptr, "BookUS"));
  engine.start();
  auto &bus = nodeOf<DisruptorNode>(engine, "bus");
  EXPECT_TRUE(bus.ring().usesCas()) << "two publishing threads";

  const uint32_t count = 3000;
  auto &a = nodeOf<FeedNode>(engine, "feedA");
  auto &b = nodeOf<FeedNode>(engine, "feedB");
  auto &us = nodeOf<StrategyNode>(engine, "us");
  auto &both = nodeOf<StrategyNode>(engine, "both");
  std::latch go(4);
  std::vector<std::thread> threads;
  threads.emplace_back([&] {
    go.arrive_and_wait();
    for (uint32_t i = 0; i < count; ++i) {
      a.book(i, i % 4 + 1);
    }
  });
  threads.emplace_back([&] {
    go.arrive_and_wait();
    for (uint32_t i = 0; i < count; ++i) {
      b.book(i, 2);
    }
  });
  for (StrategyNode *s : {&us, &both}) {
    threads.emplace_back([&, s] {
      go.arrive_and_wait();
      uint32_t taken = 0;
      while (taken < 2 * count) {
        taken += s->_bus.poll();
      }
    });
  }
  for (auto &t : threads) {
    t.join();
  }
  for (StrategyNode *s : {&us, &both}) {
    ASSERT_EQ(s->books.size(), count);
    for (uint32_t i = 0; i < count; ++i) {
      ASSERT_EQ(s->books[i].size(), i % 4 + 1) << "BookUS in the order of feedA";
    }
    EXPECT_EQ(s->bad, 0u);
  }
  engine.stop();
}
