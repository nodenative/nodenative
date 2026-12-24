#include "../TestPlatform.hpp"
#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/ShmSubscriberNode.hpp>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>


using namespace native::engine;
using namespace test_msgs;
using namespace std::chrono_literals;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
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

class ShmDir {
public:
  ShmDir() : _dir("nnsub"), _path(_dir.path()) {}
  const std::string &path() const { return _path; }

private:
  nntest::TempDir _dir;
  std::string _path;
};

// Publishes Orders and BookUS (in the instance that has the ring)
class RingFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _orders = registerMsg<OrderMsg, MainSymbol>("Orders");
    _book = registerMsg<BookMsg, MainSymbol>("BookUS", {4, 2});
  }
  void order(SymbolId symbol, uint64_t id) {
    OrderMsg msg{};
    msg.orderId = id;
    msg.price = int64_t(id) * 10;
    msg.qty = 3;
    EXPECT_EQ(_orders.publish(symbol, msg), PublishResult::Ok);
  }
  void book(SymbolId symbol) {
    MsgBuffer<BookMsg> book(4, 2);
    book->seq = 9;
    *book->levels().push() = {100, 5, 0};
    *book->levels().push() = {99, 7, 0};
    EXPECT_EQ(_book.publish(symbol, *book), PublishResult::Ok);
  }

private:
  Publisher _orders, _book;
};

// What the subscribing instance receives, on the thread of the ShmSubscriber
class RingCollectorNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<OrderV2Msg, MainSymbol, &RingCollectorNode::onOrder>(*this, "Orders");
    engine().subscribeMsg<BookMsg, MainSymbol, &RingCollectorNode::onBook>(*this, "BookUS");
  }
  struct Received {
    SymbolId symbol;
    std::string text;
  };
  void onOrder(SymbolId symbol, const OrderV2Msg &msg) {
    std::lock_guard lock(mutex);
    received.push_back({symbol, "order " + std::to_string(msg.orderId) + " " + std::to_string(msg.price) + " " +
                                    std::to_string(msg.flags)});
  }
  void onBook(SymbolId symbol, const BookMsg &msg) {
    std::lock_guard lock(mutex);
    std::string text = "book " + std::to_string(msg.seq);
    for (const BookLevel &level : msg.levels()) {
      text += " " + std::to_string(level.price) + "x" + std::to_string(level.qty);
    }
    received.push_back({symbol, text});
  }
  size_t count() {
    std::lock_guard lock(mutex);
    return received.size();
  }
  Received at(size_t i) {
    std::lock_guard lock(mutex);
    return received.at(i);
  }

  std::mutex mutex;
  std::vector<Received> received;
};

/// A symbol type of two levels: the feed adds names, another node fills the rest
struct ShmStockSym {
  NN_SYM("shm.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

/// A third level, for instances whose tables are of different levels
struct ShmOptionSym {
  NN_SYM("shm.Option", 1)
  ShmStockSym h;
  int64_t strike;
};

/// Tells its symbols apart with more than the name
struct ShmTickerSym {
  NN_SYM("shm.Ticker", 1)
  MainSymbol h;
  uint32_t exchange;
  uint32_t _pad0;

  uint64_t hash() const { return h.hash() ^ exchange; }
  bool operator==(const ShmTickerSym &other) const { return h == other.h && exchange == other.exchange; }
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<ShmOptionSym>(); // and its parents
    r.addSymbol<ShmTickerSym>();
    r.addMessage<OrderMsg>();
    r.addMessage<OrderV2Msg>();
    r.addMessage<BookMsg>();
    r.addNode("RingFeedNode", nodeFactory<RingFeedNode>());
    r.addNode("RingCollectorNode", nodeFactory<RingCollectorNode>());
    return r;
  }();
  return registry;
}

/// The instance md: a feed and a Disruptor node in shared memory, or a ConflatedDisruptor node
std::unique_ptr<Engine> publisher(const std::string &dir,
                                  std::initializer_list<const char *> symbols,
                                  bool conflated = false,
                                  const std::string &symbolType = "main") {
  const std::string bus = conflated ? "{ name: bus, type: ConflatedDisruptor, params: { symbols: " + symbolType +
                                          ", messages: [Orders, BookUS], shm: true } }"
                                    : "{ name: bus, type: Disruptor, params: { capacity: 64, messages: [Orders, "
                                      "BookUS], shm: true } }";
  auto engine = std::make_unique<Engine>(registry());
  engine->setInstance("md");
  engine->configure(parseYaml(R"(
shm: { dir: )" + dir + R"( }
symbols: [{ type: )" + symbolType +
                                  R"(, capacity: 8 }]
messages: [{ name: Orders, type: trading.Order, version: 1 }]
nodes:
  - { name: feed, type: RingFeedNode }
  - )" + bus + R"(
)",
                              "md.yaml"));
  SymbolTable<MainSymbol> table = engine->getSymbolTable<MainSymbol>();
  for (const char *symbol : symbols) {
    table.getIndex(MainSymbol::of(symbol));
  }
  engine->start();
  return engine;
}

std::string
subscriberConfig(const std::string &dir, const std::string &more = "", const std::string &symbolType = "main") {
  return R"(
symbols: [{ type: )" +
         symbolType + R"(, capacity: 8 }]
nodes:
  - name: in
    type: ShmSubscriber
    thread: in
    params: { instance: md, disruptor: bus, symbols: )" +
         symbolType + ", dir: " + dir + more + R"( }
  - { name: collector, type: RingCollectorNode }
)";
}

std::string nameOf(Engine &engine, SymbolId id) {
  const MainSymbol *symbol = engine.getSymbolTable<MainSymbol>().get(id);
  return symbol != nullptr ? std::string(symbol->nameView()) : "#" + std::to_string(id);
}

} // namespace

TEST(ShmSubscriber, Publishes) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL", "MSFT"});
  Engine engine(registry());
  engine.configure(parseYaml(subscriberConfig(dir.path(), ", latency: true"), "test.yaml"));
  engine.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("IBM")); // local IDs differ from the remote ones
  engine.start();
  auto &in = *dynamic_cast<ShmSubscriberNode *>(engine.findNode("in"));
  auto &collector = *dynamic_cast<RingCollectorNode *>(engine.findNode("collector"));
  EXPECT_TRUE(in.attached());
  EXPECT_EQ(in.messages(), (std::vector<std::string>{"Orders", "BookUS"}));

  auto *feed = dynamic_cast<RingFeedNode *>(md->findNode("feed"));
  SymbolTable<MainSymbol> remote = md->getSymbolTable<MainSymbol>();
  feed->order(0, 7);                                             // AAPL
  feed->book(1);                                                 // MSFT
  const SymbolId tsla = remote.getIndex(MainSymbol::of("TSLA")); // a symbol the subscriber didn't see yet
  feed->order(tsla, 9);
  ASSERT_TRUE(waitFor([&] { return collector.count() == 3; })) << collector.count();
  EXPECT_EQ(nameOf(engine, collector.at(0).symbol), "AAPL");
  EXPECT_EQ(collector.at(0).symbol, 1u);
  EXPECT_EQ(collector.at(0).text, "order 7 70 7")
      << "version 1 read as version 2: the new field is 0, then set by upgrade()";
  EXPECT_EQ(nameOf(engine, collector.at(1).symbol), "MSFT");
  EXPECT_EQ(collector.at(1).text, "book 9 100x5 99x7");
  EXPECT_EQ(nameOf(engine, collector.at(2).symbol), "TSLA");
  EXPECT_EQ(in.received(), 3u);
  EXPECT_EQ(in.lost(), 0u);
  EXPECT_EQ(in.dropped(), 0u);

  // The instance restarts: new symbol IDs, a new ring
  md.reset();
  ASSERT_TRUE(waitFor([&] { return !in.attached(); }));
  md = publisher(dir.path(), {"MSFT", "AAPL"});
  ASSERT_TRUE(waitFor([&] { return in.attached(); }));
  EXPECT_EQ(in.attaches(), 2u);
  dynamic_cast<RingFeedNode *>(md->findNode("feed"))->order(1, 11); // AAPL is 1 there now
  ASSERT_TRUE(waitFor([&] { return collector.count() == 4; }));
  EXPECT_EQ(nameOf(engine, collector.at(3).symbol), "AAPL");
  EXPECT_EQ(collector.at(3).text, "order 11 110 7");
  // latency: each message published is measured
  ASSERT_EQ(engine.latencies().size(), 1u);
  EXPECT_EQ(engine.latencies().front().node, "in");
  EXPECT_EQ(engine.latencies().front().stage, "publish");
  engine.stop(); // the monitor collects at the stop: the thread of the node answers
  EXPECT_EQ(engine.latencies().front().reporter->collected(), 4u);
}

// md adds AAPL by name, a node there fills its stock fields later: the next message of AAPL finds them, and the
// subscriber fills them in its table
TEST(ShmSubscriber, SymbolFilledLater) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"}, false, "shm.Stock");
  Engine engine(registry());
  engine.configure(parseYaml(subscriberConfig(dir.path(), "", "shm.Stock"), "test.yaml"));
  engine.start();
  auto &collector = *dynamic_cast<RingCollectorNode *>(engine.findNode("collector"));
  auto *feed = dynamic_cast<RingFeedNode *>(md->findNode("feed"));
  SymbolTable<ShmStockSym> theirs = md->getSymbolTable<ShmStockSym>();
  SymbolTable<ShmStockSym> ours = engine.getSymbolTable<ShmStockSym>();

  feed->order(0, 7); // AAPL, added by name
  ASSERT_TRUE(waitFor([&] { return collector.count() == 1; }));
  const SymbolId id = collector.at(0).symbol;
  EXPECT_EQ(nameOf(engine, id), "AAPL");
  EXPECT_FALSE(ours.filled(id)) << "read partly filled";
  EXPECT_EQ(ours.read(id).currency, 0u) << "read(): at() would race with the fill of the next message";

  theirs.getIndex(ShmStockSym{.h = MainSymbol::of("AAPL"), .currency = 840, .lotSize = 100});
  feed->order(0, 8);
  ASSERT_TRUE(waitFor([&] { return collector.count() == 2; }));
  EXPECT_TRUE(ours.filled(id)) << "filled before the message was published: seen with it";
  EXPECT_EQ(ours.at(id).currency, 840u);
  EXPECT_EQ(ours.at(id).lotSize, 100u);
  EXPECT_EQ(collector.at(1).symbol, id);
}

// md's table and ours are of different levels of one hierarchy: ours reads the start of its symbols that both have
TEST(ShmSubscriber, SymbolsOfAnotherLevel) {
  for (const bool detailedInstance : {true, false}) {
    SCOPED_TRACE(detailedInstance ? "options to stocks" : "stocks to options");
    ShmDir dir;
    const std::string theirs = detailedInstance ? "shm.Option" : "shm.Stock";
    std::unique_ptr<Engine> md = publisher(dir.path(), {}, false, theirs);
    const ShmStockSym stock{.h = MainSymbol::of("AAPL"), .currency = 840, .lotSize = 100};
    const SymbolId aapl = detailedInstance
                              ? md->getSymbolTable<ShmOptionSym>().getIndex(ShmOptionSym{.h = stock, .strike = 150})
                              : md->getSymbolTable<ShmStockSym>().getIndex(stock);
    Engine engine(registry());
    engine.configure(parseYaml(
        subscriberConfig(dir.path(), ", remoteSymbols: " + theirs, detailedInstance ? "shm.Stock" : "shm.Option"),
        "test.yaml"));
    engine.start();
    auto &collector = *dynamic_cast<RingCollectorNode *>(engine.findNode("collector"));
    dynamic_cast<RingFeedNode *>(md->findNode("feed"))->order(aapl, 7);
    ASSERT_TRUE(waitFor([&] { return collector.count() == 1; }));
    const SymbolId id = collector.at(0).symbol;
    EXPECT_EQ(nameOf(engine, id), "AAPL");
    SymbolTable<ShmStockSym> stocks = engine.getSymbolTable<ShmStockSym>();
    EXPECT_TRUE(stocks.filled(id));
    EXPECT_EQ(stocks.at(id).currency, 840u);
    EXPECT_EQ(stocks.at(id).lotSize, 100u);
    if (!detailedInstance) {
      SymbolTable<ShmOptionSym> options = engine.getSymbolTable<ShmOptionSym>();
      EXPECT_FALSE(options.filled(id)) << "md has no strike";
      EXPECT_EQ(options.at(id).strike, 0);
    }
  }
}

// A ring of 64 slots and a fast publisher: each message is received, in order, or counted lost
TEST(ShmSubscriber, Laps) {
  constexpr uint64_t Messages = 20000;
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  Engine engine(registry());
  engine.configure(parseYaml(subscriberConfig(dir.path()), "test.yaml"));
  engine.start();
  auto &in = *dynamic_cast<ShmSubscriberNode *>(engine.findNode("in"));
  auto &collector = *dynamic_cast<RingCollectorNode *>(engine.findNode("collector"));
  auto *feed = dynamic_cast<RingFeedNode *>(md->findNode("feed"));
  for (uint64_t i = 1; i <= Messages; ++i) {
    feed->order(0, i);
  }
  ASSERT_TRUE(waitFor([&] { return in.received() + in.lost() == Messages; }))
      << in.received() << " received, " << in.lost() << " lost";
  engine.stop();
  uint64_t last = 0, backwards = 0;
  for (const RingCollectorNode::Received &received : collector.received) {
    const uint64_t id = std::stoull(received.text.substr(6));
    backwards += id <= last;
    last = id;
  }
  EXPECT_EQ(backwards, 0u);
  EXPECT_EQ(last, Messages) << "the last one is never lost";
  EXPECT_EQ(collector.received.size(), in.received());
}

// A ConflatedDisruptor: the latest message of each name and symbol, never lost, however fast the publisher
TEST(ShmSubscriber, Conflated) {
  constexpr uint64_t Messages = 20000;
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL", "MSFT"}, true);
  auto *feed = dynamic_cast<RingFeedNode *>(md->findNode("feed"));
  feed->order(0, 7);
  feed->order(0, 8); // replaces 7
  feed->book(1);
  Engine engine(registry());
  engine.configure(parseYaml(subscriberConfig(dir.path(), ", from: oldest"), "test.yaml"));
  engine.start();
  auto &in = *dynamic_cast<ShmSubscriberNode *>(engine.findNode("in"));
  auto &collector = *dynamic_cast<RingCollectorNode *>(engine.findNode("collector"));
  // from: oldest, a snapshot: the latest message of each cell, in the order of the cells
  ASSERT_TRUE(waitFor([&] { return collector.count() == 2; })) << collector.count();
  EXPECT_EQ(nameOf(engine, collector.at(0).symbol), "AAPL");
  EXPECT_EQ(collector.at(0).text, "order 8 80 7");
  EXPECT_EQ(nameOf(engine, collector.at(1).symbol), "MSFT");
  EXPECT_EQ(collector.at(1).text, "book 9 100x5 99x7");

  for (uint64_t i = 1; i <= Messages; ++i) {
    feed->order(0, 100 + i);
  }
  ASSERT_TRUE(waitFor([&] {
    return collector.count() > 2 &&
           collector.at(collector.count() - 1).text.starts_with("order " + std::to_string(100 + Messages) + " ");
  }));
  engine.stop();
  uint64_t last = 0, backwards = 0;
  for (size_t i = 2; i < collector.received.size(); ++i) {
    const uint64_t id = std::stoull(collector.received[i].text.substr(6));
    backwards += id <= last;
    last = id;
  }
  EXPECT_EQ(backwards, 0u);
  EXPECT_EQ(in.lost(), 0u) << "a conflated reader loses only older messages";
  EXPECT_EQ(in.received(), collector.received.size());
}

TEST(ShmSubscriber, Errors) {
  ShmDir dir;
  const auto startError = [&](const std::string &config, Registry &types = registry()) {
    return errorOf([&] {
      Engine engine(types);
      engine.configure(parseYaml(config, "test.yaml"));
      engine.start();
    });
  };
  EXPECT_NE(startError(subscriberConfig(dir.path())).find("instance md doesn't run: no shared memory of it in "),
            std::string::npos);
  EXPECT_NE(startError(subscriberConfig(dir.path(), ", wait: 50ms")).find(" after 50ms"), std::string::npos);
  const std::string thread = errorOf([&] {
    Engine engine(registry());
    engine.configure(
        parseYaml("nodes: [{ name: in, type: ShmSubscriber, params: { instance: md, disruptor: bus } }]", "test.yaml"));
  });
  EXPECT_NE(thread.find("a ShmSubscriber publishes from a thread of its own"), std::string::npos) << thread;

  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  std::string error = startError(subscriberConfig(dir.path(), ", messages: [Trades]"));
  EXPECT_NE(
      error.find("none of the messages of disruptor bus of instance md matches Trades: it carries Orders, BookUS"),
      std::string::npos)
      << error;
  error = startError(subscriberConfig(dir.path())
                         .replace(subscriberConfig(dir.path()).find("disruptor: bus"), 14, "disruptor: other"));
  EXPECT_NE(error.find("instance md has no Disruptor node other in shared memory"), std::string::npos) << error;
  Registry orders;
  orders.addMessage<OrderMsg>();
  orders.addNode("RingCollectorNode", nodeFactory<RingCollectorNode>());
  error = startError(subscriberConfig(dir.path(), ", messages: [BookUS]"), orders);
  EXPECT_NE(error.find("message BookUS of disruptor bus of instance md has type md.Book, which this process doesn't "
                       "register"),
            std::string::npos)
      << error;
  // A table that tells its symbols apart with more than md's: it would keep apart the symbols md merges
  error = startError(subscriberConfig(dir.path(), ", remoteSymbols: main", "shm.Ticker"));
  EXPECT_NE(error.find("symbol table main of instance md has type main, not shm.Ticker like the local table, nor a "
                       "level of its hierarchy with the same identity"),
            std::string::npos)
      << error;
}

// md ended without stopping its ring (kill -9) and runs again before the node looked: its old ring still says Running,
// and a process holds the lock, maybe with the same pid (the first process of a container is 1 at each start). Here
// the ring is replaced by a copy: the same content and pid, another file.
TEST(ShmSubscriber, InstanceRunsAgainAfterACrash) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  Engine engine(registry());
  engine.configure(parseYaml(subscriberConfig(dir.path()), "test.yaml"));
  engine.start();
  auto &in = *dynamic_cast<ShmSubscriberNode *>(engine.findNode("in"));
  ASSERT_EQ(in.attaches(), 1u);
  const std::string path = SharedMemory::folder(dir.path(), "md") + "/" + SharedMemory::fileName({"disruptor", "bus"});
  std::filesystem::copy_file(path, path + ".copy");
  std::filesystem::rename(path + ".copy", path);
  EXPECT_TRUE(waitFor([&] { return in.attaches() >= 2; }));
  engine.stop();
}
