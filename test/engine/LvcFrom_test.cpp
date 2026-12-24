#include "../TestPlatform.hpp"
#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/LvcNode.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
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
  ShmDir() : _dir("nnlvc"), _path(_dir.path()) {}
  const std::string &path() const { return _path; }

private:
  nntest::TempDir _dir;
  std::string _path;
};

// Publishes Orders and BookUS in the instance md
class PriceFeedNode : public NodeBase {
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
  void book(SymbolId symbol, uint32_t seq) {
    MsgBuffer<BookMsg> book(4, 2);
    book->seq = seq;
    *book->levels().push() = {100, 5, 0};
    *book->levels().push() = {99, 7, 0};
    EXPECT_EQ(_book.publish(symbol, *book), PublishResult::Ok);
  }

private:
  Publisher _orders, _book;
};

// Reads the LVC of this engine
class PriceReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    orders = engine().addLvcSubscriber<MainSymbol>(this, "Orders");
    books = engine().addLvcSubscriber<MainSymbol>(this, "BookUS");
  }
  LvcSubscriber orders, books;
};

/// Two levels: the tables of md and of the reader can be of either
struct LvcStockSym {
  NN_SYM("lvc.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};
struct LvcOptionSym {
  NN_SYM("lvc.Option", 1)
  LvcStockSym h;
  int64_t strike;
};
/// Tells its symbols apart with more than the name
struct LvcTickerSym {
  NN_SYM("lvc.Ticker", 1)
  MainSymbol h;
  uint32_t exchange;
  uint32_t _pad0;

  uint64_t hash() const { return h.hash() ^ exchange; }
  bool operator==(const LvcTickerSym &other) const { return h == other.h && exchange == other.exchange; }
};

// Publishes books under the name Orders, which md gives to orders
class BookOrdersNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _books = registerMsg<BookMsg, MainSymbol>("Orders", {4, 2}); }

private:
  Publisher _books;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<LvcOptionSym>(); // and its parents
    r.addSymbol<LvcTickerSym>();
    r.addMessage<OrderMsg>();
    r.addMessage<BookMsg>();
    r.addNode("PriceFeedNode", nodeFactory<PriceFeedNode>());
    r.addNode("PriceReaderNode", nodeFactory<PriceReaderNode>());
    return r;
  }();
  return registry;
}

/// A version 2 of md's books, which md doesn't know: upgrade() sets its new fields
struct BookUpMsg {
  NN_VMSG("md.Book", 2, (BookLevelV2, levels), (TradeItem, trades))
  uint64_t instrumentId;
  uint64_t seq;
  uint64_t upgradedFrom;

  void upgrade(uint32_t fromVersion) {
    upgradedFrom = fromVersion;
    for (BookLevelV2 &level : levels()) {
      level.orders = 1;
    }
  }
};

/// The registry of a reader that knows newer versions than md: OrderV2Msg and BookUpMsg
Registry &newerRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<OrderV2Msg>();
    r.addMessage<BookMsg>();
    r.addMessage<BookUpMsg>();
    r.addNode("PriceFeedNode", nodeFactory<PriceFeedNode>());
    r.addNode("PriceReaderNode", nodeFactory<PriceReaderNode>());
    return r;
  }();
  return registry;
}

/// The instance md: a feed and an LVC node in shared memory
std::unique_ptr<Engine> publisher(const std::string &dir,
                                  std::initializer_list<const char *> symbols,
                                  uint64_t capacity = 8,
                                  const std::string &symbolType = "main") {
  auto engine = std::make_unique<Engine>(registry());
  engine->setInstance("md");
  engine->configure(parseYaml(R"(
shm: { dir: )" + dir + R"( }
symbols: [{ type: )" + symbolType +
                                  ", capacity: " + std::to_string(capacity) +
                                  R"( }]
messages: [{ name: Orders, type: trading.Order, version: 1 }]
nodes:
  - { name: feed, type: PriceFeedNode }
  - { name: prices, type: LVC, params: { symbols: )" +
                                  symbolType + R"(, messages: [Orders, BookUS], shm: true } }
)",
                              "md.yaml"));
  SymbolTable<MainSymbol> table = engine->getSymbolTable<MainSymbol>();
  for (const char *symbol : symbols) {
    table.getIndex(MainSymbol::of(symbol));
  }
  engine->start();
  return engine;
}

std::string readerConfig(const std::string &dir,
                         const std::string &more = "",
                         uint64_t capacity = 8,
                         const std::string &symbolType = "main") {
  return R"(
symbols: [{ type: )" +
         symbolType + ", capacity: " + std::to_string(capacity) + R"( }]
nodes:
  - { name: reader, type: PriceReaderNode }
  - name: prices
    type: LVC
    params: { symbols: )" +
         symbolType + ", from: { instance: md, node: prices, dir: " + dir + more + R"( } }
)";
}

SymbolId idOf(Engine &engine, const char *name) {
  return engine.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of(name));
}

} // namespace

TEST(LvcFrom, Reads) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL", "MSFT"});
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const SymbolId ibm = idOf(engine, "IBM"); // local IDs differ from the remote ones
  const SymbolId aapl = idOf(engine, "AAPL");
  const SymbolId tsla = idOf(engine, "TSLA"); // not in md yet
  engine.start();
  auto &prices = *dynamic_cast<LvcNode *>(engine.findNode("prices"));
  auto &reader = *dynamic_cast<PriceReaderNode *>(engine.findNode("reader"));
  EXPECT_TRUE(prices.remote());
  EXPECT_TRUE(prices.attached());
  EXPECT_EQ(prices.messages(), (std::vector<std::string>{"Orders", "BookUS"}));
  EXPECT_EQ(prices.describe(),
            "lvc prices (symbols main, from lvc prices of instance md): Orders read by reader; BookUS read by reader");

  auto *feed = dynamic_cast<PriceFeedNode *>(md->findNode("feed"));
  SymbolTable<MainSymbol> remote = md->getSymbolTable<MainSymbol>();
  OrderMsg order{};
  LvcReadStatus status;
  EXPECT_EQ(reader.orders.get(aapl, order, &status), 0u);
  EXPECT_EQ(status, LvcReadStatus::Unset);
  feed->order(0, 7); // AAPL
  EXPECT_EQ(reader.orders.get(aapl, order, &status), 1u);
  EXPECT_EQ(status, LvcReadStatus::Ok);
  EXPECT_EQ(order.orderId, 7u);
  EXPECT_EQ(order.price, 70);
  feed->order(0, 8);
  EXPECT_EQ(reader.orders.version(aapl), 2u);
  EXPECT_EQ(reader.orders.get(aapl, order), 2u);
  EXPECT_EQ(order.orderId, 8u);
  EXPECT_EQ(reader.orders.get(ibm, order, &status), 0u) << "md doesn't have it";
  EXPECT_EQ(status, LvcReadStatus::Unset);
  EXPECT_EQ(reader.orders.get(tsla, order, &status), 0u);
  EXPECT_EQ(reader.orders.get(SymbolId(6), order, &status), 0u) << "not an ID of the local table yet";
  EXPECT_EQ(reader.orders.get(SymbolId(100), order, &status), 0u) << "above the capacity";

  // md adds TSLA: found at the next read
  feed->order(remote.getIndex(MainSymbol::of("TSLA")), 9);
  EXPECT_EQ(reader.orders.get(tsla, order, &status), 1u);
  EXPECT_EQ(order.orderId, 9u);
  // A symbol added here after the start
  const SymbolId msft = idOf(engine, "MSFT");
  feed->book(1, 4);
  std::vector<uint64_t> buffer((reader.books.valueSize() + 7) / 8);
  EXPECT_EQ(reader.books.read(msft, buffer.data(), reader.books.valueSize(), &status), 1u);
  EXPECT_EQ(status, LvcReadStatus::Ok);
  const auto &book = *reinterpret_cast<const BookMsg *>(buffer.data());
  EXPECT_EQ(book.seq, 4u);
  ASSERT_EQ(book.levels().size(), 2u);
  EXPECT_EQ(book.levels()[1].price, 99);
  // Its version: OrderV2Msg is newer than md's, and this process doesn't know it
  OrderV2Msg newer{};
  EXPECT_NE(errorOf([&] { reader.orders.get(aapl, newer); }).find("newer than the message name, version 1"),
            std::string::npos);

  // md stops: the last values are read until it runs again, with new IDs
  md.reset();
  ASSERT_TRUE(waitFor([&] { return !prices.attached(); }));
  EXPECT_EQ(reader.orders.get(aapl, order), 2u);
  EXPECT_EQ(order.orderId, 8u);
  md = publisher(dir.path(), {"MSFT", "AAPL"});
  ASSERT_TRUE(waitFor([&] { return prices.attached(); }));
  EXPECT_EQ(prices.attaches(), 2u);
  EXPECT_EQ(reader.orders.get(aapl, order, &status), 0u) << "its new cells";
  EXPECT_EQ(status, LvcReadStatus::Unset);
  dynamic_cast<PriceFeedNode *>(md->findNode("feed"))->order(1, 11); // AAPL is 1 there now
  EXPECT_EQ(reader.orders.get(aapl, order), 1u);
  EXPECT_EQ(order.orderId, 11u);
  EXPECT_EQ(reader.orders.get(tsla, order), 0u);
  engine.stop();
}

// md has Orders and BookUS in version 1, this process knows version 2 of both: the reads convert them, with upgrade()
TEST(LvcFrom, NewerVersionHere) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"MSFT", "AAPL"});
  Engine engine(newerRegistry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const SymbolId aapl = idOf(engine, "AAPL"); // 0 here, 1 there
  engine.start();
  auto &reader = *dynamic_cast<PriceReaderNode *>(engine.findNode("reader"));
  auto *feed = dynamic_cast<PriceFeedNode *>(md->findNode("feed"));
  feed->order(1, 7);
  feed->book(1, 4);

  OrderV2Msg order{};
  EXPECT_EQ(reader.orders.get(aapl, order), 1u);
  EXPECT_EQ(order.orderId, 7u);
  EXPECT_EQ(order.price, 70);
  EXPECT_EQ(order.flags, 7u) << "upgrade()";
  OrderMsg old{};
  EXPECT_EQ(reader.orders.get(aapl, old), 1u) << "version 1 reads the beginning of version 2";
  EXPECT_EQ(old.orderId, 7u);
  EXPECT_EQ(reader.orders.get(SymbolId(1), order), 0u) << "MSFT: nothing published";

  const uint32_t capacities[] = {4, 2};
  EXPECT_EQ(reader.books.valueSize(), requiredSize(msgInfo<BookUpMsg>(), capacities)) << "the size of version 2";
  std::vector<uint64_t> buffer((reader.books.valueSize() + 7) / 8);
  EXPECT_EQ(reader.books.read(aapl, buffer.data(), reader.books.valueSize()), 1u);
  const auto &book = *reinterpret_cast<const BookUpMsg *>(buffer.data());
  EXPECT_EQ(book.seq, 4u);
  EXPECT_EQ(book.upgradedFrom, 1u);
  ASSERT_EQ(book.levels().size(), 2u);
  EXPECT_EQ(book.levels()[1].price, 99);
  EXPECT_EQ(book.levels()[1].qty, 7u);
  EXPECT_EQ(book.levels()[1].orders, 1u) << "upgrade() of the elements";
  // A buffer for the record without its arrays gets that beginning
  std::vector<uint64_t> fixed((sizeof(BookUpMsg) + 7) / 8);
  EXPECT_EQ(reader.books.read(aapl, fixed.data(), uint32_t(sizeof(BookUpMsg))), 1u);
  EXPECT_EQ(reinterpret_cast<const BookUpMsg *>(fixed.data())->seq, 4u);
  EXPECT_EQ(reinterpret_cast<const BookUpMsg *>(fixed.data())->upgradedFrom, 1u);

  // In cycles
  LvcCycleCache orders(std::move(reader.orders));
  LvcCycleCache books(std::move(reader.books));
  for (int cycle = 0; cycle < 2; ++cycle) {
    auto ordersCycle = orders.begin();
    EXPECT_EQ(ordersCycle.get<OrderV2Msg>(aapl).flags, 7u);
    EXPECT_EQ(ordersCycle.get<OrderV2Msg>(aapl).orderId, 7u);
    auto booksCycle = books.begin();
    const LvcCycleCache::View view = booksCycle.get(aapl);
    EXPECT_EQ(view.version, 1u);
    const auto &cached = *static_cast<const BookUpMsg *>(view.data);
    ASSERT_EQ(cached.levels().size(), 2u);
    EXPECT_EQ(cached.levels()[0].orders, 1u);
    EXPECT_EQ(cached.upgradedFrom, 1u);
  }
  EXPECT_EQ(orders.copies(), 1u);
  EXPECT_EQ(orders.unchanged(), 1u) << "the second cycle found it unchanged";
  feed->order(1, 8);
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderV2Msg>(aapl).orderId, 8u);
    EXPECT_EQ(cycle.get<OrderV2Msg>(aapl).flags, 7u);
  }
  EXPECT_EQ(orders.copies(), 2u);
  engine.stop();
}

// This process publishes Orders too, in the version 1 of its config: the reads are in that version, a newer struct is
// refused
TEST(LvcFrom, VersionOfTheConfig) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  Engine engine(newerRegistry());
  engine.configure(parseYaml(readerConfig(dir.path()) + R"(  - { name: localFeed, type: PriceFeedNode }
messages:
  - { name: Orders, type: trading.Order, version: 1 }
  - { name: BookUS, type: md.Book, version: 1 }
)",
                             "test.yaml"));
  const SymbolId aapl = idOf(engine, "AAPL");
  engine.start();
  auto &reader = *dynamic_cast<PriceReaderNode *>(engine.findNode("reader"));
  dynamic_cast<PriceFeedNode *>(md->findNode("feed"))->order(0, 7);
  OrderMsg order{};
  EXPECT_EQ(reader.orders.get(aapl, order), 1u);
  EXPECT_EQ(order.orderId, 7u);
  OrderV2Msg newer{};
  EXPECT_NE(errorOf([&] { reader.orders.get(aapl, newer); }).find("newer than the message name, version 1"),
            std::string::npos);
  engine.stop();
}

// An LvcCycleCache of the cells of md: when md runs again, the versions start again, so each symbol is copied again
TEST(LvcFrom, CycleCacheAfterTheInstanceRunsAgain) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const SymbolId aapl = idOf(engine, "AAPL");
  engine.start();
  auto &prices = *dynamic_cast<LvcNode *>(engine.findNode("prices"));
  LvcCycleCache orders(std::move(dynamic_cast<PriceReaderNode *>(engine.findNode("reader"))->orders));
  dynamic_cast<PriceFeedNode *>(md->findNode("feed"))->order(0, 7);
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderMsg>(aapl).orderId, 7u);
    EXPECT_EQ(cycle.version(aapl), 1u);
  }
  md.reset();
  ASSERT_TRUE(waitFor([&] { return !prices.attached(); }));
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderMsg>(aapl).orderId, 7u) << "its last values";
    EXPECT_FALSE(cycle.changed(aapl));
  }
  md = publisher(dir.path(), {"AAPL"});
  ASSERT_TRUE(waitFor([&] { return prices.attached(); }));
  dynamic_cast<PriceFeedNode *>(md->findNode("feed"))->order(0, 11);
  {
    auto cycle = orders.begin();
    EXPECT_EQ(cycle.get<OrderMsg>(aapl).orderId, 11u) << "version 1 again, of another message";
    EXPECT_EQ(cycle.version(aapl), 1u);
    EXPECT_TRUE(cycle.changed(aapl));
  }
  engine.stop();
}

// md's table and ours are of different levels of one hierarchy: the reads find md's symbols by the name, which both
// have. A table that tells its symbols apart with more than md's can't.
TEST(LvcFrom, SymbolsOfAnotherLevel) {
  for (const bool detailedInstance : {true, false}) {
    SCOPED_TRACE(detailedInstance ? "options to stocks" : "stocks to options");
    ShmDir dir;
    std::unique_ptr<Engine> md =
        publisher(dir.path(), {"MSFT", "AAPL"}, 8, detailedInstance ? "lvc.Option" : "lvc.Stock");
    Engine engine(registry());
    engine.configure(
        parseYaml(readerConfig(dir.path(), "", 8, detailedInstance ? "lvc.Stock" : "lvc.Option"), "test.yaml"));
    const SymbolId aapl = idOf(engine, "AAPL"); // 0 here, 1 there
    engine.start();
    auto &reader = *dynamic_cast<PriceReaderNode *>(engine.findNode("reader"));
    dynamic_cast<PriceFeedNode *>(md->findNode("feed"))->order(1, 7);
    OrderMsg order{};
    EXPECT_EQ(reader.orders.get(aapl, order), 1u);
    EXPECT_EQ(order.orderId, 7u);
  }
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  const std::string error = errorOf([&] {
    Engine engine(registry());
    engine.configure(parseYaml(readerConfig(dir.path(), "", 8, "lvc.Ticker"), "test.yaml"));
    engine.start();
  });
  EXPECT_NE(error.find("lvc prices of instance md has symbols main, not lvc.Ticker like the local table, nor a level "
                       "of its hierarchy with the same identity"),
            std::string::npos)
      << error;
}

// md adds symbols and publishes them while readers on other threads look them up: each read finds its own symbol
TEST(LvcFrom, Threads) {
  constexpr int Symbols = 200, Readers = 3;
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {}, Symbols);
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path(), "", Symbols), "test.yaml"));
  std::vector<SymbolId> local;
  for (int i = Symbols - 1; i >= 0; --i) { // in another order than md
    local.push_back(idOf(engine, ("S" + std::to_string(i)).c_str()));
  }
  std::ranges::reverse(local); // local[i]: Si
  engine.start();
  auto &reader = *dynamic_cast<PriceReaderNode *>(engine.findNode("reader"));
  auto *feed = dynamic_cast<PriceFeedNode *>(md->findNode("feed"));
  SymbolTable<MainSymbol> remote = md->getSymbolTable<MainSymbol>();

  std::atomic<bool> done{false};
  std::atomic<uint64_t> wrong{0}, found{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < Readers; ++t) {
    threads.emplace_back([&, t] {
      std::vector<uint64_t> last(Symbols, 0);
      while (!done.load(std::memory_order_acquire)) {
        for (int i = t; i < Symbols; i += 1 + t) {
          OrderMsg order{};
          const uint64_t version = reader.orders.get(local[i], order);
          if (version == 0) {
            continue;
          }
          // Symbol i publishes the orders i * 1000 + 1, + 2...
          wrong += order.orderId / 1000 != uint64_t(i) || order.orderId % 1000 != version || version < last[i];
          found += last[i] == 0;
          last[i] = version;
        }
      }
    });
  }
  for (int round = 1; round <= 20; ++round) {
    for (int i = 0; i < Symbols; ++i) {
      const SymbolId id = remote.getIndex(MainSymbol::of("S" + std::to_string(i)));
      feed->order(id, uint64_t(i) * 1000 + round);
    }
  }
  std::this_thread::sleep_for(20ms);
  done = true;
  for (std::thread &thread : threads) {
    thread.join();
  }
  EXPECT_EQ(wrong.load(), 0u);
  EXPECT_GT(found.load(), 0u);
  OrderMsg order{};
  for (int i = 0; i < Symbols; ++i) {
    ASSERT_EQ(reader.orders.get(local[i], order), 20u) << i;
    EXPECT_EQ(order.orderId, uint64_t(i) * 1000 + 20);
  }
  engine.stop();
}

TEST(LvcFrom, Errors) {
  ShmDir dir;
  const auto startError = [&](const std::string &config, Registry &types = registry()) {
    return errorOf([&] {
      Engine engine(types);
      engine.configure(parseYaml(config, "test.yaml"));
      engine.start();
    });
  };
  std::string error = startError(readerConfig(dir.path()));
  EXPECT_NE(error.find("lvc prices: instance md doesn't run: no shared memory of it in "), std::string::npos) << error;
  EXPECT_NE(startError(readerConfig(dir.path(), ", wait: 50ms")).find(" after 50ms"), std::string::npos);
  const auto configError = [&](const std::string &params) {
    return errorOf([&] {
      Engine engine(registry());
      engine.configure(parseYaml(
          "symbols: [{ type: main, capacity: 8 }]\nnodes: [{ name: prices, type: LVC, params: " + params + " }]",
          "test.yaml"));
    });
  };
  error = configError("{ symbols: main, copies: 1, from: { instance: md, node: prices } }");
  EXPECT_NE(error.find("copies: an LVC with from keeps no cell of its own"), std::string::npos) << error;
  error = configError("{ symbols: main, from: { instance: md, lvc: prices } }");
  EXPECT_NE(error.find("unknown key lvc in from: instance, node, wait, dir"), std::string::npos) << error;
  error = configError("{ symbols: main, from: md }");
  EXPECT_NE(error.find("from: the instance and the LVC node to read"), std::string::npos) << error;

  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  error = startError(readerConfig(dir.path()).replace(readerConfig(dir.path()).find("node: prices"), 12, "node: px"));
  EXPECT_NE(error.find("lvc px of instance md has no Orders in shared memory"), std::string::npos) << error;
  Registry orders;
  orders.addMessage<BookMsg>();
  orders.addNode("PriceReaderNode", nodeFactory<PriceReaderNode>());
  error = startError(readerConfig(dir.path()), orders);
  EXPECT_NE(error.find("message Orders of lvc prices of instance md has type trading.Order, which this process "
                       "doesn't register"),
            std::string::npos)
      << error;
  Registry books;
  books.addMessage<OrderMsg>();
  books.addMessage<BookMsg>();
  books.addNode("PriceReaderNode", nodeFactory<PriceReaderNode>());
  books.addNode("BookOrdersNode", nodeFactory<BookOrdersNode>());
  error = startError(readerConfig(dir.path()) + "  - { name: books, type: BookOrdersNode }\n", books);
  EXPECT_NE(error.find("message Orders of lvc prices of instance md has type trading.Order, here it is md.Book"),
            std::string::npos)
      << error;
  error = startError(R"(
symbols: [{ type: main, capacity: 8 }]
nodes:
  - name: prices
    type: LVC
    params: { symbols: main, from: { instance: md, node: prices, dir: )" +
                     dir.path() + R"( } }
)");
  EXPECT_NE(error.find("lvc prices has no subscriber"), std::string::npos) << error;
}

// md ended without stopping its cells (kill -9) and runs again before the node looked: its old cells still say
// Running, and a process holds the lock, maybe with the same pid (the first process of a container is 1 at each
// start). Here the cells are replaced by a copy: the same content and pid, another file.
TEST(LvcFrom, InstanceRunsAgainAfterACrash) {
  ShmDir dir;
  std::unique_ptr<Engine> md = publisher(dir.path(), {"AAPL"});
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  engine.start();
  auto &prices = *dynamic_cast<LvcNode *>(engine.findNode("prices"));
  ASSERT_EQ(prices.attaches(), 1u);
  const std::string path =
      SharedMemory::folder(dir.path(), "md") + "/" + SharedMemory::fileName({"lvc", "prices", "Orders"});
  std::filesystem::copy_file(path, path + ".copy");
  std::filesystem::rename(path + ".copy", path);
  EXPECT_TRUE(waitFor([&] { return prices.attaches() >= 2; }));
  engine.stop();
}
