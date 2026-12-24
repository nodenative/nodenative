#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConflatedDisruptorNode.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/LvcNode.hpp>
#include <native/engine/ThrottleDisruptorNode.hpp>

#include <atomic>
#include <functional>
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
      : ListenerNode(engine, config), _orders(registerMsg<OrderMsg, MainSymbol>("Orders")) {}
  void init() override {
    _orders = registerMsg<OrderMsg, MainSymbol>("Orders"); // a second time: announced once only
    for (size_t i = 0; i < params()["init"].size(); ++i) {
      _more.push_back(registerMsg<BoolMsg, NoSymbol>(params()["init"][i].asString()));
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
    _orders = registerMsg<OrderMsg, MainSymbol>("Orders");
    _book =
        registerMsg<BookMsg, MainSymbol>(params()["book"].isNull() ? "BookUS" : params()["book"].asString(), {4, 8});
    _status = registerMsg<BoolMsg, NoSymbol>("Status");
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
      _bus.subscribeMsg<OrderMsg, MainSymbol, &StrategyNode::onOrder>(p["orders"].asString());
    }
    if (p.has("book")) {
      _bus.subscribeMsg<BookMsg, MainSymbol, &StrategyNode::onBook>(p["book"].asString());
    }
    if (p.has("status")) {
      // The wrong type. NoSymbol fits, so the type check reports it
      _bus.subscribeMsg<OrderMsg, NoSymbol, &StrategyNode::onOrder>(p["status"].asString());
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

ConfigValue
strategy(const char *name, const char *thread, const char *disruptor, const char *orders, const char *book = nullptr) {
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

// Reads Orders and BookUS from the LVC that keeps them
class ReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    for (size_t i = 0; i < params()["read"].size(); ++i) {
      readers.push_back(engine().addLvcSubscriber<MainSymbol>(this, params()["read"][i].asString()));
    }
  }
  std::vector<LvcSubscriber> readers;
};

ConfigValue reader(const char *name, std::initializer_list<const char *> messages, const char *thread = nullptr) {
  ConfigValue params = ConfigValue::map();
  params.set("read", strings(messages));
  return node("ReaderNode", name, thread, std::move(params));
}

ConfigValue
lvc(const char *name, std::initializer_list<const char *> messages, const char *symbols = "main", int64_t copies = 0) {
  ConfigValue params = ConfigValue::map();
  params.set("symbols", symbols).setLocation("test.yaml:symbols");
  params.set("messages", strings(messages));
  if (copies != 0) {
    params.set("copies", copies).setLocation("test.yaml:copies");
  }
  return node("LVC", name, nullptr, std::move(params));
}

// Publishes Quotes, which have a time, and Orders, which don't
class QuoteFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _quotes = registerMsg<QuoteMsg, MainSymbol>("Quotes");
    _orders = registerMsg<OrderMsg, MainSymbol>("Orders");
  }
  void quote(SymbolId symbol, int64_t ms, int64_t price) {
    QuoteMsg msg{};
    msg.time = NanoTimestamp(std::chrono::milliseconds(ms));
    msg.price = price;
    EXPECT_EQ(_quotes.publish(symbol, msg), PublishResult::Ok);
  }

private:
  Publisher _quotes, _orders;
};

// Takes Quotes from a Disruptor
class QuoteReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, params()["disruptor"].asString());
    _bus.subscribeMsg<QuoteMsg, MainSymbol, &QuoteReaderNode::onQuote>("Quotes");
  }
  void onQuote(SymbolId symbol, const QuoteMsg &msg) {
    received.emplace_back(symbol, msg.price);
    if (then) {
      then(symbol, msg.price);
    }
  }
  DisruptorSubscriber _bus;
  std::vector<std::pair<SymbolId, int64_t>> received;
  std::function<void(SymbolId, int64_t)> then; // after each Quote
};

ConfigValue
throttle(const char *name, std::vector<std::pair<const char *, const char *>> messages, const char *symbols = "main") {
  ConfigValue params = ConfigValue::map();
  params.set("capacity", 16);
  params.set("symbols", symbols).setLocation("test.yaml:symbols");
  ConfigValue &map = params.set("messages", ConfigValue::map());
  map.setLocation("test.yaml:messages");
  for (auto [message, interval] : messages) {
    map.set(message, interval).setLocation(std::string("test.yaml:") + message);
  }
  return node("ThrottleDisruptor", name, nullptr, std::move(params));
}

ConfigValue quoteReader(const char *name, const char *disruptor) {
  ConfigValue params = ConfigValue::map();
  params.set("disruptor", disruptor);
  return node("QuoteReaderNode", name, "r", std::move(params));
}

ConfigValue conflated(const char *name, std::initializer_list<const char *> messages, int64_t copies = 0) {
  ConfigValue params = ConfigValue::map();
  params.set("symbols", "main").setLocation("test.yaml:symbols");
  params.set("messages", strings(messages));
  if (copies != 0) {
    params.set("copies", copies).setLocation("test.yaml:copies");
  }
  return node("ConflatedDisruptor", name, nullptr, std::move(params));
}

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<BookMsg>();
    r.addMessage<BoolMsg>();
    r.addMessage<QuoteMsg>();
    r.addNode("ListenerNode", nodeFactory<ListenerNode>());
    r.addNode("EarlyNode", nodeFactory<EarlyNode>());
    r.addNode("FeedNode", nodeFactory<FeedNode>());
    r.addNode("StrategyNode", nodeFactory<StrategyNode>());
    r.addNode("ReaderNode", nodeFactory<ReaderNode>());
    r.addNode("QuoteFeedNode", nodeFactory<QuoteFeedNode>());
    r.addNode("QuoteReaderNode", nodeFactory<QuoteReaderNode>());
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
  engine.addSymbolTable("main", 16); // the IDs the nodes publish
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
  engine.addSymbolTable("main", 16);                                        // the IDs the nodes publish
  engine.addNode(strategy("strategy", "strat", "bus", "Orders", "BookUS")); // before the Disruptor: subscribes in init
  engine.addNode(node("FeedNode", "feed", "feed"));
  engine.addNode(disruptor("bus", {"Orders", "/Book.*/"}));
  engine.start();

  auto &bus = nodeOf<DisruptorNode>(engine, "bus");
  EXPECT_EQ(bus.messages(), (std::vector<std::string>{"Orders", "BookUS"})) << "not Status";
  EXPECT_EQ(bus.describe(), "disruptor bus: messages Orders, BookUS; publishers feed; subscribers strategy");
  EXPECT_EQ(bus.ring().usesSpsc(), bool(NNATIVE_DISRUPTOR_SPSC)) << "one publishing thread, one subscriber";
  EXPECT_EQ(bus.ring().slotSize(),
            sizeof(SymbolId) + requiredSize(msgInfo<BookMsg>(), std::array<uint32_t, 2>{4, 8}.data()))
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
  engine.addSymbolTable("main", 16); // the IDs the nodes publish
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
    engine.addSymbolTable("main", 16); // the IDs the nodes publish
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
            "test.yaml:slots: unknown key slots in the params of a Disruptor: capacity, messages, "
            "fullDisruptorReport, fullDisruptorInterval, shm");
}

TEST(EngineDisruptor, AfterStart) {
  Engine engine(registry());
  engine.addSymbolTable("main", 16); // the IDs the nodes publish
  engine.addNode(node("FeedNode", "feed"));
  engine.addNode(disruptor("bus", {"Orders"}));
  engine.addNode(strategy("strategy", nullptr, "bus", "Orders"));
  engine.start();
  auto &strat = nodeOf<StrategyNode>(engine, "strategy");
  EXPECT_EQ(errorOf([&] { engine.addDisruptorSubscriber(&strat, "bus"); }),
            "node strategy adds a subscriber of disruptor bus after the start: only in its constructor or init()");
  EXPECT_EQ(errorOf([&] { strat._bus.subscribeMsg<OrderMsg, MainSymbol, &StrategyNode::onOrder>("Orders"); }),
            "node strategy subscribes to Orders of disruptor bus after the start: only in its constructor or init()");
}

// Publishers on 2 threads, subscribers on 2 others: every subscriber gets every message of its names, each
// publisher's in order.
TEST(EngineDisruptor, Threads) {
  Engine engine(registry());
  engine.addSymbolTable("main", 16); // the IDs the nodes publish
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

TEST(EngineLvc, Values) {
  Engine engine(registry());
  engine.addSymbolTable("main", 8);
  engine.addNode(reader("reader", {"Orders", "BookUS"}, "r")); // before the LVC: reads from init()
  engine.addNode(node("FeedNode", "feed", "feed"));
  engine.addNode(lvc("prices", {"Orders", "/Book.*/"}));
  engine.start();
  auto &prices = nodeOf<LvcNode>(engine, "prices");
  EXPECT_EQ(prices.messages(), (std::vector<std::string>{"Orders", "BookUS"}));
  EXPECT_EQ(prices.describe(), "lvc prices (symbols main, 8 cells, 2 copies): Orders published by feed, read by "
                               "reader; BookUS published by feed, read by reader");
  EXPECT_FALSE(prices.cache("Orders")->locksCells()) << "one publishing thread";
  EXPECT_EQ(prices.cache("Status"), nullptr);

  auto &feed = nodeOf<FeedNode>(engine, "feed");
  const LvcSubscriber &orders = nodeOf<ReaderNode>(engine, "reader").readers[0];
  const LvcSubscriber &books = nodeOf<ReaderNode>(engine, "reader").readers[1];
  OrderMsg order{};
  LvcSubscriber::ReadStatus status = LvcSubscriber::ReadStatus::Ok;
  EXPECT_EQ(orders.get(3, order, &status), 0u);
  EXPECT_EQ(status, LvcReadStatus::Unset) << "nothing published";

  feed.order(3, 31);
  feed.order(3, 45);
  feed.order(4, 4);
  EXPECT_EQ(orders.get(3, order, &status), 2u) << "the second message of symbol 3";
  EXPECT_EQ(status, LvcReadStatus::Ok);
  EXPECT_EQ(order.orderId, 45u);
  EXPECT_EQ(order.price, 450);
  EXPECT_EQ(orders.version(4), 1u);
  EXPECT_EQ(orders.version(5), 0u);

  feed.order(8, 8); // outside the table of 8 symbols: dropped
  EXPECT_EQ(orders.get(8, order, &status), 0u);
  EXPECT_EQ(status, LvcReadStatus::Unset);
  EXPECT_EQ(orders.get(UndefinedSymbol, order), 0u);

  // A vector message: read() into a buffer of valueSize() bytes, its arrays compacted
  EXPECT_EQ(books.valueSize(), requiredSize(msgInfo<BookMsg>(), std::array<uint32_t, 2>{4, 8}.data()));
  feed.book(2, 3);
  std::vector<uint64_t> buffer(books.valueSize() / 8);
  EXPECT_EQ(books.read(2, buffer.data(), books.valueSize(), &status), 1u);
  const auto &book = *reinterpret_cast<const BookMsg *>(buffer.data());
  EXPECT_EQ(book.instrumentId, 2u);
  ASSERT_EQ(book.levels().size(), 3u);
  EXPECT_EQ(book.levels()[2].price, 102);
  EXPECT_EQ(book.dims[0].capacity, 3u);
  EXPECT_EQ(book.trades()[0].side, 7u);

  BoolMsg wrong{};
  EXPECT_EQ(errorOf([&] { orders.get(3, wrong); }), "node reader reads Orders as bool, the message has another type");
  engine.stop();
}

// LvcCycleCache: the first read of a symbol in a cycle copies its message if it changed, the next ones return it
TEST(EngineLvc, Cycles) {
  Engine engine(registry());
  engine.addSymbolTable("main", 8);
  engine.addNode(reader("reader", {"Orders", "BookUS"}, "r"));
  engine.addNode(node("FeedNode", "feed", "feed"));
  engine.addNode(lvc("prices", {"Orders", "/Book.*/"}));
  EXPECT_EQ(errorOf([] { LvcCycleCache().begin(); }),
            "node ? reads  from a last value cache that didn't start, or was removed");
  engine.start();
  auto &feed = nodeOf<FeedNode>(engine, "feed");
  auto &node = nodeOf<ReaderNode>(engine, "reader");
  LvcCycleCache orders(std::move(node.readers[0]));
  LvcReadStatus status = LvcReadStatus::Ok;
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderMsg>(3, &status).orderId, 0u);
    EXPECT_EQ(status, LvcReadStatus::Unset) << "nothing published";
    EXPECT_FALSE(cycle.changed(3));
    EXPECT_EQ(errorOf([&] { orders.begin(); }), "node reader begins a cycle of Orders while another one is open");
  }
  feed.order(3, 31);
  {
    auto cycle = orders.begin();
    const OrderMsg &order = cycle.get<OrderMsg>(3, &status);
    EXPECT_EQ(status, LvcReadStatus::Ok);
    EXPECT_EQ(order.orderId, 31u);
    EXPECT_EQ(order.price, 310);
    EXPECT_TRUE(cycle.changed(3));
    feed.order(3, 45);
    EXPECT_EQ(cycle.get<OrderMsg>(3).orderId, 31u) << "the same message in the whole cycle";
    EXPECT_EQ(cycle.version(3), 1u);
  }
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderMsg>(3).orderId, 45u);
    EXPECT_EQ(cycle.version(3), 2u);
    EXPECT_TRUE(cycle.changed(3));
  }
  const uint64_t copies = orders.copies();
  const uint64_t unchanged = orders.unchanged();
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderMsg>(3).orderId, 45u);
    EXPECT_FALSE(cycle.changed(3));
    EXPECT_EQ(cycle.get<OrderMsg>(8, &status).orderId, 0u) << "outside the table";
    EXPECT_EQ(status, LvcReadStatus::Unset);
    EXPECT_EQ(cycle.get(UndefinedSymbol).version, 0u);
    BoolMsg wrong{};
    EXPECT_EQ(errorOf([&] { wrong = cycle.get<BoolMsg>(3); }),
              "node reader reads Orders as bool, the message has another type");
  }
  EXPECT_EQ(orders.copies(), copies) << "unchanged: not copied again";
  EXPECT_EQ(orders.unchanged(), unchanged + 1);

  // A vector message: its record, the arrays compacted
  LvcCycleCache books;
  books = LvcCycleCache(std::move(node.readers[1])); // as in a node's init()
  feed.book(2, 3);
  {
    auto cycle = books.begin();
    const LvcCycleCache::View view = cycle.get(2);
    EXPECT_EQ(view.version, 1u);
    const auto &book = *reinterpret_cast<const BookMsg *>(view.data);
    ASSERT_EQ(book.levels().size(), 3u);
    EXPECT_EQ(book.levels()[2].price, 102);
  }
  engine.stop();
}

TEST(EngineLvc, Errors) {
  const auto startError = [](auto &&addNodes) {
    Engine engine(registry());
    engine.addSymbolTable("main", 8);
    return errorOf([&] {
      addNodes(engine);
      engine.start();
    });
  };
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(lvc("prices", {"Quotes"}));
              e.addNode(reader("reader", {"Quotes"}));
            }),
            "node prices, preStartReceive: lvc prices keeps no message: no message name with a publisher matches "
            "Quotes");
  EXPECT_EQ(
      startError([](Engine &e) {
        e.addNode(node("FeedNode", "feed"));
        e.addNode(lvc("prices", {"Orders"}));
      }),
      "node prices, preStartReceive: lvc prices has no subscriber: nodes get one with Engine::addLvcSubscriber(), "
      "other processes with shm: true");
  EXPECT_EQ(
      startError([](Engine &e) {
        e.addNode(node("FeedNode", "feed"));
        e.addNode(lvc("prices", {"/Order.*/"}));
        e.addNode(reader("reader", {"Orders", "OrdersEU"}));
      }),
      "node prices, preStartReceive: node reader reads OrdersEU from lvc prices, which has no publisher of it: it "
      "keeps Orders");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(lvc("prices", {"Orders"}));
              e.addNode(reader("reader", {"BookUS"}));
            }),
            "node reader, init: node reader reads BookUS, which no LVC node keeps: ask in init() if the LVC node comes "
            "later in the config");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("FeedNode", "feed"));
              e.addNode(lvc("prices", {"Orders"}));
              e.addNode(lvc("all", {"/.*/"}));
              e.addNode(reader("reader", {"Orders"}));
            }),
            "node reader, init: node reader reads Orders, which the LVC nodes prices and all both keep");
  EXPECT_EQ(startError([](Engine &e) { e.addNode(lvc("prices", {"Orders"}, "stock")); }),
            "test.yaml:symbols: unknown symbol type stock");
  EXPECT_EQ(startError([](Engine &e) { e.addNode(lvc("prices", {"Orders"}, "main", 5)); }).substr(0, 17),
            "test.yaml:copies:");
  {
    Engine engine(registry());
    EXPECT_EQ(errorOf([&] { engine.addNode(lvc("prices", {"Orders"})); }).rfind("test.yaml:symbols: ", 0), 0u)
        << "the table of main is not activated";
    EXPECT_EQ(errorOf([&] { engine.addNode(node("LVC", "prices")); }),
              "test.yaml:prices: an LVC needs params: symbols and messages");
  }
}

// Publishers on 2 threads write the same cells (they lock them), readers on 2 others never see a torn message.
TEST(EngineLvc, Threads) {
  for (int64_t copies : {1, 4}) {
    Engine engine(registry());
    engine.addSymbolTable("main", 4);
    engine.addNode(node("FeedNode", "feedA", "a"));
    ConfigValue params = ConfigValue::map();
    params.set("book", "BookEU");
    engine.addNode(node("FeedNode", "feedB", "b", std::move(params)));
    engine.addNode(lvc("prices", {"Orders"}, "main", copies));
    engine.addNode(reader("r1", {"Orders"}, "c"));
    engine.addNode(reader("r2", {"Orders"}, "d"));
    engine.start();
    EXPECT_TRUE(nodeOf<LvcNode>(engine, "prices").cache("Orders")->locksCells()) << "two publishing threads";

    const uint64_t count = 20000;
    std::atomic<int> writing{2};
    std::latch go(4);
    std::vector<std::thread> threads;
    for (const char *feed : {"feedA", "feedB"}) {
      threads.emplace_back([&, feed] {
        auto &f = nodeOf<FeedNode>(engine, feed);
        go.arrive_and_wait();
        for (uint64_t i = 0; i < count; ++i) {
          f.order(i % 4, i * 4 + i % 4); // symbol = orderId % 4
        }
        --writing;
      });
    }
    std::vector<uint64_t> torn(2, 0), reads(2, 0);
    for (int r = 0; r < 2; ++r) {
      threads.emplace_back([&, r] {
        const LvcSubscriber &orders = nodeOf<ReaderNode>(engine, r == 0 ? "r1" : "r2").readers[0];
        go.arrive_and_wait();
        do {
          for (SymbolId symbol = 0; symbol < 4; ++symbol) {
            OrderMsg order{};
            LvcReadStatus status;
            if (orders.get(symbol, order, &status) == 0) {
              continue;
            }
            ++reads[r];
            torn[r] += order.price != int64_t(order.orderId) * 10 || order.qty != order.orderId % 100 ||
                       order.orderId % 4 != symbol;
          }
        } while (writing > 0);
      });
    }
    for (auto &t : threads) {
      t.join();
    }
    EXPECT_EQ(torn[0] + torn[1], 0u);
    const LvcSubscriber &orders = nodeOf<ReaderNode>(engine, "r1").readers[0];
    for (SymbolId symbol = 0; symbol < 4; ++symbol) {
      EXPECT_EQ(orders.version(symbol), 2 * count / 4) << "every message counts";
    }
    engine.stop();
  }
}

// At most one Quote per 100ms of its time field for each symbol; the others are dropped before the ring.
TEST(EngineThrottle, Interval) {
  Engine engine(registry());
  engine.addSymbolTable("main", 4);
  engine.addNode(node("QuoteFeedNode", "feed", "feed"));
  engine.addNode(throttle("throttled", {{"/Quote.*/", "100ms"}}));
  engine.addNode(quoteReader("reader", "throttled"));
  engine.start();
  auto &throttled = nodeOf<ThrottleDisruptorNode>(engine, "throttled");
  EXPECT_EQ(throttled.messages(), std::vector<std::string>{"Quotes"}) << "Orders doesn't match";
  EXPECT_EQ(throttled.interval("Quotes"), std::chrono::milliseconds(100));
  EXPECT_EQ(throttled.interval("Orders"), std::nullopt);
  EXPECT_EQ(throttled.symbols(), 4u);

  auto &feed = nodeOf<QuoteFeedNode>(engine, "feed");
  feed.quote(1, 1000, 1);                // passes: the first of symbol 1
  feed.quote(1, 1050, 2);                // 50ms after: dropped
  feed.quote(2, 1060, 3);                // the first of symbol 2
  feed.quote(1, 1099, 4);                // dropped
  feed.quote(1, 1100, 5);                // 100ms after the last that passed
  feed.quote(1, 1150, 6);                // dropped
  feed.quote(1, 1000, 7);                // earlier than the last: dropped
  feed.quote(2, 1160, 8);                // 100ms after symbol 2's
  feed.quote(9, 1000, 9);                // symbols outside the table share one slot
  feed.quote(UndefinedSymbol, 1010, 10); // dropped: same slot as symbol 9
  auto &reader = nodeOf<QuoteReaderNode>(engine, "reader");
  reader._bus.poll();
  EXPECT_EQ(reader.received, (std::vector<std::pair<SymbolId, int64_t>>{{1, 1}, {2, 3}, {1, 5}, {2, 8}, {9, 9}}));
  EXPECT_EQ(throttled.dropped("Quotes"), 5u);
  engine.stop();
}

TEST(EngineThrottle, Errors) {
  const auto error = [](auto &&addNodes) {
    Engine engine(registry());
    engine.addSymbolTable("main", 4);
    return errorOf([&] {
      addNodes(engine);
      engine.start();
    });
  };
  EXPECT_EQ(error([](Engine &e) {
              e.addNode(throttle("throttled", {{"Quotes", "1s"}, {"Orders", "1s"}}));
              e.addNode(node("QuoteFeedNode", "feed"));
            }),
            "node feed, init: node throttled, onRegisterMsg Orders: message Orders of type trading.Order version 1 (24 "
            "bytes) has no field `NanoTimestamp time`: throttle disruptor throttled needs it to measure the interval")
      << "a message without time can't be throttled";
  EXPECT_EQ(error([](Engine &e) { e.addNode(throttle("throttled", {{"Quotes", "100"}})); }),
            "test.yaml:Quotes: duration 100: no unit: ns, us, ms, s, m, h, d, w, M, Y");
  EXPECT_EQ(error([](Engine &e) { e.addNode(throttle("throttled", {{"Quotes", "-1s"}})); }),
            "test.yaml:Quotes: the interval of Quotes must be positive");
  EXPECT_EQ(error([](Engine &e) { e.addNode(throttle("throttled", {{"Quotes", "1s"}}, "stock")); }),
            "test.yaml:symbols: unknown symbol type stock");
  EXPECT_EQ(error([](Engine &e) { e.addNode(throttle("throttled", {})); }),
            "test.yaml:messages: messages: a map of message names or /regular expressions/ to intervals, e.g. Quotes: "
            "100ms");
}

TEST(EngineDisruptor, Batches) {
  Engine engine(registry());
  engine.addSymbolTable("main", 16); // the IDs the nodes publish
  engine.addNode(node("FeedNode", "feed", "feed"));
  engine.addNode(disruptor("bus", {"Orders"}, 8));
  engine.addNode(strategy("strategy", "s", "bus", "Orders"));
  engine.start();
  auto &feed = nodeOf<FeedNode>(engine, "feed");
  auto &strat = nodeOf<StrategyNode>(engine, "strategy");
  for (uint64_t i = 0; i < 5; ++i) {
    feed.order(i % 7, i);
  }
  EXPECT_EQ(strat._bus.poll(2), 2u) << "a batch of 2";
  EXPECT_EQ(strat._bus.poll(0), 3u) << "0: all pending";
  EXPECT_EQ(strat._bus.poll(), 0u);
  EXPECT_EQ(strat.orders, (std::vector<uint64_t>{0, 1, 2, 3, 4}));
}

// A publisher that finds the ring full waits; with fullDisruptorReport it counts it and logs once per interval.
TEST(EngineDisruptor, FullReport) {
  struct Counts {
    uint64_t full, reports;
  };
  const auto run = [](const char *report, int subscribers) {
    Engine engine(registry());
    engine.addSymbolTable("main", 16); // the IDs the nodes publish
    engine.addNode(node("FeedNode", "feed", "feed"));
    ConfigValue params = ConfigValue::map();
    params.set("capacity", 2);
    params.set("messages", strings({"Orders"}));
    if (report != nullptr) {
      params.set("fullDisruptorReport", true);
      params.set("fullDisruptorInterval", report);
    }
    engine.addNode(node("Disruptor", "bus", nullptr, std::move(params)));
    for (int i = 0; i < subscribers; ++i) {
      engine.addNode(strategy(i == 0 ? "a" : "b", nullptr, "bus", "Orders"));
    }
    engine.start();
    auto &bus = nodeOf<DisruptorNode>(engine, "bus");
    EXPECT_EQ(bus.fullReport().enabled, report != nullptr);
    auto &feed = nodeOf<FeedNode>(engine, "feed");
    std::atomic<bool> done{false};
    std::thread publisher([&] {
      for (uint64_t i = 0; i < 20; ++i) {
        feed.order(i % 7, i);
      }
      done = true;
    });
    if (report != nullptr) {
      while (bus.fullReports() == 0) { // logged before it waits: else this never ends
        std::this_thread::yield();
      }
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto readAll = [&] {
      for (int i = 0; i < subscribers; ++i) {
        nodeOf<StrategyNode>(engine, i == 0 ? "a" : "b")._bus.poll();
      }
    };
    while (!done) {
      readAll();
    }
    publisher.join();
    readAll();
    for (int i = 0; i < subscribers; ++i) {
      EXPECT_EQ(nodeOf<StrategyNode>(engine, i == 0 ? "a" : "b").orders.size(), 20u) << "nothing lost";
    }
    engine.stop();
    return Counts{bus.fullCount(), bus.fullReports()};
  };
  for (int subscribers : {1, 2}) { // 1 subscriber: an SpscRing when built with NNATIVE_DISRUPTOR_SPSC
    SCOPED_TRACE(std::to_string(subscribers) + " subscribers");
    const Counts off = run(nullptr, subscribers);
    EXPECT_EQ(off.full, 0u) << "not counted without the report";
    EXPECT_EQ(off.reports, 0u);
    const Counts rare = run("10m", subscribers);
    EXPECT_GE(rare.full, 1u);
    EXPECT_EQ(rare.reports, 1u) << "once per 10 minutes";
    const Counts always = run("0s", subscribers);
    EXPECT_GE(always.full, 1u);
    EXPECT_EQ(always.reports, always.full) << "an interval of 0: every time";
  }
}

// A subscriber gets the latest Quote of each symbol, in the order the symbols got a message it didn't read yet.
TEST(EngineConflated, Latest) {
  Engine engine(registry());
  engine.addSymbolTable("main", 4);
  engine.addNode(node("QuoteFeedNode", "feed", "feed"));
  engine.addNode(conflated("prices", {"Quotes", "Orders"}));
  engine.addNode(quoteReader("reader", "prices"));
  engine.addNode(quoteReader("sleeper", "prices")); // never reads
  engine.start();
  auto &prices = nodeOf<ConflatedDisruptorNode>(engine, "prices");
  EXPECT_EQ(
      prices.describe(),
      "conflated disruptor prices (main, 4 symbols, 2 copies): messages Quotes, Orders; subscribers reader, sleeper");
  auto &feed = nodeOf<QuoteFeedNode>(engine, "feed");
  auto &reader = nodeOf<QuoteReaderNode>(engine, "reader");
  using Received = std::vector<std::pair<SymbolId, int64_t>>;

  feed.quote(1, 0, 10);
  feed.quote(1, 0, 11);
  feed.quote(2, 0, 20);
  feed.quote(1, 0, 12); // replaces 11: symbol 1 is still waiting
  EXPECT_FALSE(reader._bus.empty());
  EXPECT_EQ(reader._bus.poll(), 2u);
  EXPECT_EQ(reader.received, (Received{{1, 12}, {2, 20}})) << "12, published last, comes before 20";
  EXPECT_TRUE(reader._bus.empty());

  reader.received.clear();
  feed.quote(2, 0, 21);
  feed.quote(9, 0, 90);               // outside the table of 4 symbols: one shared key
  feed.quote(UndefinedSymbol, 0, 91); // replaces the message of symbol 9
  feed.quote(3, 0, 30);
  EXPECT_EQ(reader._bus.poll(1), 1u) << "a batch of 1";
  EXPECT_EQ(reader._bus.poll(0), 2u) << "0: all pending";
  EXPECT_EQ(reader.received, (Received{{2, 21}, {UndefinedSymbol, 91}, {3, 30}}));

  // The sleeper never read: its queue holds each key once, so the publisher never waits
  for (int64_t i = 0; i < 10000; ++i) {
    feed.quote(SymbolId(i % 4), 0, 1000 + i);
  }
  auto &sleeper = nodeOf<QuoteReaderNode>(engine, "sleeper");
  EXPECT_EQ(sleeper._bus.poll(), 5u) << "symbols 0 to 3, and the shared key";
  reader.received.clear();
  reader._bus.poll();
  EXPECT_EQ(reader.received, (Received{{0, 10996}, {1, 10997}, {2, 10998}, {3, 10999}}))
      << "in the order the symbols got their first unread message";

  sleeper._bus.reset(); // its queue isn't fed anymore
  reader.received.clear();
  feed.quote(1, 0, 13);
  EXPECT_EQ(reader._bus.poll(), 1u);
  EXPECT_EQ(reader.received, (Received{{1, 13}}));
  engine.stop();
}

// A handler that publishes into the node it reads, on its thread, never fills the queue of keys: a key leaves the queue
// before its flag is cleared, so the queue holds each key once at most. Before, the slots that a poll() had read stayed
// taken until it returned: the keys queued again filled the ring, and the publisher waited for itself.
TEST(EngineConflated, HandlerPublishes) {
  Engine engine(registry());
  engine.addSymbolTable("main", 4); // 5 keys (4 symbols and the shared one) in a ring of 8
  engine.addNode(node("QuoteFeedNode", "feed", "feed"));
  engine.addNode(conflated("prices", {"Quotes"}));
  engine.addNode(quoteReader("reader", "prices"));
  engine.start();
  auto &feed = nodeOf<QuoteFeedNode>(engine, "feed");
  auto &reader = nodeOf<QuoteReaderNode>(engine, "reader");
  reader.then = [&](SymbolId symbol, int64_t price) {
    if (price < 100) {
      feed.quote(symbol, 0, price + 1);
    }
  };
  for (SymbolId symbol = 0; symbol < 4; ++symbol) {
    feed.quote(symbol, 0, 0);
  }
  uint32_t polls = 0;
  for (; polls < 1000 && !reader._bus.empty(); ++polls) {
    ASSERT_NO_THROW(reader._bus.poll());
  }
  EXPECT_TRUE(reader._bus.empty()) << polls << " polls";
  EXPECT_EQ(reader.received.size(), 4u * 101) << "every price: each was read before the next one replaced it";
  EXPECT_EQ(reader.received.back().second, 100);
  engine.stop();
}

TEST(EngineConflated, StartErrors) {
  const auto startError = [](auto &&addNodes) {
    Engine engine(registry());
    engine.addSymbolTable("main", 4);
    addNodes(engine);
    return errorOf([&] { engine.start(); });
  };
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("QuoteFeedNode", "feed"));
              e.addNode(conflated("prices", {"Trades"}));
              e.addNode(quoteReader("reader", "prices"));
            }),
            "node prices, preStartReceive: conflated disruptor prices carries no message: no message name with a "
            "publisher matches Trades");
  EXPECT_EQ(startError([](Engine &e) {
              e.addNode(node("QuoteFeedNode", "feed"));
              e.addNode(conflated("prices", {"Quotes"}));
            }),
            "node prices, preStartReceive: conflated disruptor prices has no subscriber: nodes get one with "
            "Engine::addDisruptorSubscriber()");
}

TEST(EngineConflated, Errors) {
  Engine engine(registry());
  EXPECT_EQ(errorOf([&] { engine.addNode(node("ConflatedDisruptor", "prices")); }),
            "test.yaml:prices: a ConflatedDisruptor needs params: symbols and messages");
  EXPECT_EQ(errorOf([&] { engine.addNode(conflated("prices", {"Quotes"})); }).rfind("test.yaml:symbols: ", 0), 0u)
      << "the table of main is not activated";
  engine.addSymbolTable("main", 4);
  EXPECT_EQ(errorOf([&] { engine.addNode(conflated("prices", {"Quotes"}, 5)); }).rfind("test.yaml:copies: ", 0), 0u);
}

// The publisher raises the price of each symbol; the reader on another thread never sees one go down, and ends with
// the last of each.
TEST(EngineConflated, Threads) {
  for (int64_t copies : {1, 2}) {
    Engine engine(registry());
    engine.addSymbolTable("main", 8);
    engine.addNode(node("QuoteFeedNode", "feed", "feed"));
    engine.addNode(conflated("prices", {"Quotes"}, copies));
    engine.addNode(quoteReader("reader", "prices"));
    engine.start();
    auto &feed = nodeOf<QuoteFeedNode>(engine, "feed");
    auto &reader = nodeOf<QuoteReaderNode>(engine, "reader");
    const int64_t count = 50000;
    std::atomic<bool> done{false};
    std::thread publisher([&] {
      for (int64_t i = 0; i < count; ++i) {
        feed.quote(SymbolId(i % 8), 0, i);
      }
      done = true;
    });
    int64_t last[8];
    std::fill(std::begin(last), std::end(last), -1);
    uint64_t backwards = 0;
    const auto check = [&] {
      for (auto [symbol, price] : reader.received) {
        backwards += price <= last[symbol]; // or a message handled twice
        last[symbol] = price;
      }
      reader.received.clear();
    };
    while (!done) {
      reader._bus.poll();
      check();
    }
    publisher.join();
    reader._bus.poll();
    check();
    EXPECT_EQ(backwards, 0u);
    for (int64_t symbol = 0; symbol < 8; ++symbol) {
      EXPECT_EQ(last[symbol], count - 8 + symbol) << "the last price of each symbol arrives";
    }
    engine.stop();
  }
}

namespace {

// Reads Orders in version 2 from the Disruptor (or ConflatedDisruptor) of its param "disruptor", and from the LVC
class OrdersV2ReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, params()["disruptor"].asString());
    _bus.subscribeMsg<OrderV2Msg, MainSymbol, &OrdersV2ReaderNode::onOrder>("Orders");
    if (params().has("lvc")) {
      lvc = engine().addLvcSubscriber<MainSymbol>(this, "Orders");
    }
  }
  void onOrder(SymbolId, const OrderV2Msg &msg) { received.emplace_back(msg.orderId, msg.flags); }
  DisruptorSubscriber _bus;
  LvcSubscriber lvc;
  std::vector<std::pair<uint64_t, uint32_t>> received; // orderId, flags
};

ConfigValue v2Reader(const char *name, const char *disruptor, bool lvc = false) {
  ConfigValue params = ConfigValue::map();
  params.set("disruptor", disruptor);
  if (lvc) {
    params.set("lvc", true);
  }
  return node("OrdersV2ReaderNode", name, nullptr, std::move(params));
}

Registry &versionsRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<OrderV2Msg>();
    r.addMessage<BookMsg>();
    r.addMessage<BoolMsg>();
    r.addNode("FeedNode", nodeFactory<FeedNode>());
    r.addNode("OrdersV2ReaderNode", nodeFactory<OrdersV2ReaderNode>());
    return r;
  }();
  return registry;
}

} // namespace

// The carriers keep Orders in the version of the name, the newest the process knows: the slots of a ring and the cells
// of an LVC have its size. A version 1 publisher's messages are converted into it, with upgrade(), before the copy.
TEST(EngineVersions, CarriersUpgrade) {
  Engine engine(versionsRegistry());
  engine.addSymbolTable("main", 16);
  engine.addNode(node("FeedNode", "feed", "feed")); // OrderMsg, version 1
  engine.addNode(disruptor("bus", {"Orders"}));
  engine.addNode(conflated("latest", {"Orders"}));
  engine.addNode(lvc("cache", {"Orders"}));
  engine.addNode(v2Reader("busReader", "bus", true));
  engine.addNode(v2Reader("latestReader", "latest"));
  engine.start();
  EXPECT_EQ(engine.getDispatcher<OrderMsg>("Orders").info().version, 2u);
  nodeOf<FeedNode>(engine, "feed").order(3, 5);
  using Received = std::vector<std::pair<uint64_t, uint32_t>>;
  auto &busReader = nodeOf<OrdersV2ReaderNode>(engine, "busReader");
  EXPECT_EQ(busReader._bus.poll(), 1u);
  EXPECT_EQ(busReader.received, (Received{{5, 7}})) << "Disruptor";
  auto &latestReader = nodeOf<OrdersV2ReaderNode>(engine, "latestReader");
  EXPECT_EQ(latestReader._bus.poll(), 1u);
  EXPECT_EQ(latestReader.received, (Received{{5, 7}})) << "ConflatedDisruptor";
  OrderV2Msg order{};
  EXPECT_EQ(busReader.lvc.get(3, order), 1u);
  EXPECT_EQ(order.orderId, 5u);
  EXPECT_EQ(order.flags, 7u) << "LVC";
  engine.stop();
}
