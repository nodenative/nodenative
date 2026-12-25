#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/SymbolNodes.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <latch>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;

namespace changes_test {

struct ChStockSym {
  NN_SYM("changes.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

struct ChOptionSym {
  NN_SYM("changes.Option", 1)
  ChStockSym h;
  int64_t strike;
};

/// A level of 64 bytes: a copy that races with its fill may see some of it
struct ChWideSym {
  NN_SYM("changes.Wide", 1)
  MainSymbol h;
  int64_t v[8];
};

struct Coupon {
  int64_t date;
  int64_t amount;
};

struct ChBondSym {
  MainSymbol h;
  NN_VSYM("changes.Bond", 1, (Coupon, coupons))
  int64_t maturity;
};

} // namespace changes_test

using namespace changes_test;

namespace {

template <typename F> bool waitFor(F &&condition, std::chrono::milliseconds timeout = 2000ms) {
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
  return {};
}

ChStockSym stock(const char *name, uint32_t currency = 0) { return {.h = MainSymbol::of(name), .currency = currency}; }
ChOptionSym option(const char *name, int64_t strike) { return {.h = stock(name, 840), .strike = strike}; }

/// The changes of one poll() with room for max
std::vector<SymbolChange> poll(SymbolChanges &changes, size_t max = 64) {
  std::vector<SymbolChange> out(max);
  out.resize(changes.poll(out));
  return out;
}

std::vector<std::pair<SymbolId, uint32_t>> pairs(const std::vector<SymbolChange> &changes) {
  std::vector<std::pair<SymbolId, uint32_t>> result;
  for (const SymbolChange &change : changes) {
    result.emplace_back(change.id, change.filled);
  }
  return result;
}

using Pairs = std::vector<std::pair<SymbolId, uint32_t>>;

struct Options {
  Registry registry;
  std::unique_ptr<Engine> engine;
  SymbolStore *store;

  explicit Options(uint64_t capacity) {
    registry.addSymbol<ChStockSym>();
    registry.addSymbol<ChOptionSym>();
    engine = std::make_unique<Engine>(registry);
    store = &engine->addSymbolTable("changes.Option", capacity);
  }
  SymbolTable<MainSymbol> names() { return engine->getSymbolTable<MainSymbol>(); }
  SymbolTable<ChStockSym> stocks() { return engine->getSymbolTable<ChStockSym>(); }
  SymbolTable<ChOptionSym> options() { return engine->getSymbolTable<ChOptionSym>(); }
};

constexpr uint32_t NameSize = sizeof(MainSymbol), StockSize = sizeof(ChStockSym), OptionSize = sizeof(ChOptionSym);

} // namespace

// Each symbol when it is added, then each time more of its levels are filled; the symbols there at the start first
TEST(SymbolChanges, AddsAndFills) {
  Options t(16);
  const SymbolId aapl = t.names().getIndex(MainSymbol::of("AAPL"));
  const SymbolId msft = t.options().getIndex(option("MSFT", 300));
  SymbolChanges changes(*t.store);
  EXPECT_EQ(pairs(poll(changes)), (Pairs{{aapl, NameSize}, {msft, OptionSize}})) << "those in the table first";
  EXPECT_TRUE(poll(changes).empty());

  t.names().getIndex(MainSymbol::of("AAPL"));
  t.options().getIndex(option("MSFT", 300));
  EXPECT_TRUE(poll(changes).empty()) << "a symbol that is there, and filled: no change";
  EXPECT_EQ(t.store->changes(), 2u);

  t.stocks().getIndex(stock("AAPL", 840));
  EXPECT_EQ(pairs(poll(changes)), (Pairs{{aapl, StockSize}})) << "a level filled";
  t.stocks().getIndex(stock("AAPL", 978));
  EXPECT_TRUE(poll(changes).empty()) << "filled once: other values change nothing";

  t.options().getIndex(option("AAPL", 150));
  const SymbolId ibm = t.names().getIndex(MainSymbol::of("IBM"));
  EXPECT_EQ(pairs(poll(changes, 1)), (Pairs{{aapl, OptionSize}})) << "at most the room given";
  EXPECT_EQ(pairs(poll(changes, 1)), (Pairs{{ibm, NameSize}}));
  EXPECT_TRUE(poll(changes, 1).empty());

  t.stocks().getIndex(stock("IBM", 840));
  t.options().getIndex(option("IBM", 120));
  EXPECT_EQ(pairs(poll(changes)), (Pairs{{ibm, OptionSize}})) << "two fills between polls come as one";
  EXPECT_EQ(t.store->changes(), 7u) << "3 adds, 4 fills";
  EXPECT_EQ(changes.rescans(), 0u);

  SymbolChanges later(*t.store);
  EXPECT_EQ(pairs(poll(later)), (Pairs{{aapl, OptionSize}, {msft, OptionSize}, {ibm, OptionSize}}))
      << "a reader created later: the table as it is";
}

// A reader that falls more than the log behind reads the whole table again
TEST(SymbolChanges, FallsBehind) {
  constexpr uint64_t Log = SymbolStore::ChangeLogSize;
  Options t(2 * Log + 8);
  SymbolChanges changes(*t.store);
  for (uint64_t i = 0; i < Log; ++i) {
    t.names().getIndex(MainSymbol::of("S" + std::to_string(i)));
  }
  std::vector<SymbolChange> all = poll(changes, 2 * Log);
  EXPECT_EQ(all.size(), Log) << "the log holds them all";
  EXPECT_EQ(changes.rescans(), 0u);

  // The size of the log and one more: the oldest is gone. The fill of a symbol read before comes too.
  t.stocks().getIndex(stock("S7", 840));
  for (uint64_t i = Log; i < 2 * Log; ++i) {
    t.names().getIndex(MainSymbol::of("S" + std::to_string(i)));
  }
  all = poll(changes, 2 * Log + 8);
  EXPECT_EQ(changes.rescans(), 1u);
  ASSERT_EQ(all.size(), Log + 1);
  EXPECT_EQ(all[0].id, 7u);
  EXPECT_EQ(all[0].filled, StockSize);
  for (uint64_t i = 1; i <= Log; ++i) {
    EXPECT_EQ(all[i].id, Log + i - 1);
    EXPECT_EQ(all[i].filled, NameSize);
  }
  EXPECT_TRUE(poll(changes).empty());
}

// The change that replaces the entry a reader reads first is under way while the reader reads it: the entry holds the
// ID of a symbol that is not there yet, and the change it held is gone. The reader reads the whole table instead.
TEST(SymbolChanges, EntryReplacedWhileRead) {
  constexpr uint64_t Log = SymbolStore::ChangeLogSize;
  Options t(Log + 8);
  SymbolChanges changes(*t.store);
  for (uint64_t i = 0; i < Log; ++i) {
    t.names().getIndex(MainSymbol::of("S" + std::to_string(i)));
  }
  struct Context {
    SymbolChanges *changes;
    const SymbolStore *store;
    std::vector<SymbolChange> *seen;
    uint64_t *sizeThen;
  };
  std::vector<SymbolChange> seen;
  uint64_t sizeThen = 0;
  const Context context{&changes, t.store, &seen, &sizeThen};
  // The fill of a new symbol runs under the lock of the table, after its entry is written and before the count
  const MainSymbol late = MainSymbol::of("late");
  const SymbolId id = t.store->intern(
      &late, sizeof(late), late.hash(), symInfo<MainSymbol>().symbolEqual,
      [](void *, const void *context) {
        const auto &c = *static_cast<const Context *>(context);
        *c.sizeThen = c.store->size();
        std::array<SymbolChange, 16> out;
        c.seen->assign(out.begin(), out.begin() + ptrdiff_t(c.changes->poll(out)));
      },
      &context);
  EXPECT_EQ(id, Log);
  EXPECT_EQ(sizeThen, Log);
  ASSERT_EQ(seen.size(), 16u);
  for (const SymbolChange &change : seen) {
    EXPECT_LT(change.id, sizeThen) << "only symbols that are there";
  }
  EXPECT_EQ(seen[0].id, 0u) << "the change the entry had comes through the table";
  EXPECT_EQ(changes.rescans(), 1u);

  std::vector<bool> given(Log + 1, false);
  for (const SymbolChange &change : seen) {
    given[change.id] = true;
  }
  for (const SymbolChange &change : poll(changes, 2 * Log)) {
    EXPECT_FALSE(given[change.id]) << change.id;
    given[change.id] = true;
  }
  EXPECT_EQ(std::count(given.begin(), given.end(), true), ptrdiff_t(Log + 1)) << "every symbol once, the late one too";
}

// Threads add and fill symbols while a reader polls: it gets each symbol, with more filled each time, and last with
// what the table has
TEST(SymbolChanges, Threads) {
  constexpr int Writers = 4, Names = 3000;
  Options t(Writers * Names + 8);
  SymbolChanges changes(*t.store);
  std::atomic<bool> writing{true};
  std::map<SymbolId, std::vector<uint32_t>> given; // the reader's thread only, then this one
  int wrongOrder = 0;
  const auto read = [&] {
    std::array<SymbolChange, 7> out;
    const size_t n = changes.poll(out);
    for (size_t i = 0; i < n; ++i) {
      std::vector<uint32_t> &filled = given[out[i].id];
      if (!filled.empty() && out[i].filled <= filled.back()) {
        ++wrongOrder;
      }
      filled.push_back(out[i].filled);
    }
    return n;
  };
  std::thread reader([&] {
    while (writing.load(std::memory_order_acquire)) {
      read();
    }
  });
  std::latch go(Writers);
  std::vector<std::thread> writers;
  for (int w = 0; w < Writers; ++w) {
    writers.emplace_back([&, w] {
      go.arrive_and_wait();
      for (int i = 0; i < Names; ++i) {
        const std::string name = "W" + std::to_string(w) + "-" + std::to_string(i);
        t.names().getIndex(MainSymbol::of(name));
        if (i % 2 == 0) {
          t.stocks().getIndex(stock(name.c_str(), 840));
        }
        if (i % 3 == 0) {
          ChOptionSym full = option(name.c_str(), i);
          t.options().getIndex(full);
        }
      }
    });
  }
  for (std::thread &writer : writers) {
    writer.join();
  }
  writing.store(false, std::memory_order_release);
  reader.join();
  while (read() != 0) {
  }
  EXPECT_EQ(wrongOrder, 0);
  ASSERT_EQ(t.store->size(), uint64_t(Writers * Names));
  ASSERT_EQ(given.size(), t.store->size());
  for (const auto &[id, filled] : given) {
    EXPECT_EQ(filled.back(), t.store->filled(id)) << id;
  }
  std::printf("changes %llu, rescans %llu\n", (unsigned long long)t.store->changes(),
              (unsigned long long)changes.rescans());
}

namespace {

/// Keeps the messages of a message name of type changes.Bond
class BondCollectorNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine()
        .addMessage("Bonds", symInfo<ChBondSym>())
        .subscribe(symInfo<ChBondSym>(), MsgSymbols::of(symInfo<ChBondSym>()), &BondCollectorNode::onBond, this, this);
  }
  struct Received {
    SymbolId symbol;
    std::string name;
    int64_t maturity;
    uint32_t coupons;
    uint32_t couponCapacity;
  };
  static void onBond(void *self, SymbolId symbol, const void *msg) {
    auto &node = *static_cast<BondCollectorNode *>(self);
    const auto &bond = *static_cast<const ChBondSym *>(msg);
    std::lock_guard lock(node._mutex);
    node._received.push_back(
        {symbol, std::string(bond.h.nameView()), bond.maturity, bond.coupons().size(), bond.coupons().capacity()});
  }
  size_t count() {
    std::lock_guard lock(_mutex);
    return _received.size();
  }
  Received at(size_t i) {
    std::lock_guard lock(_mutex);
    return _received.at(i);
  }

private:
  std::mutex _mutex;
  std::vector<Received> _received;
};

/// Checks the messages of Wides: the level of each symbol is all there or not at all
class WideCheckNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  static constexpr uint64_t Symbols = 20000;
  void init() override {
    engine()
        .addMessage("Wides", symInfo<ChWideSym>())
        .subscribe(symInfo<ChWideSym>(), MsgSymbols::of(symInfo<ChWideSym>()), &WideCheckNode::onWide, this, this);
  }
  static void onWide(void *self, SymbolId symbol, const void *msg) {
    auto &node = *static_cast<WideCheckNode *>(self);
    const auto &wide = *static_cast<const ChWideSym *>(msg);
    for (int64_t v : wide.v) {
      if (v != wide.v[0]) {
        node.torn.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (symbol < Symbols) {
      node.latest[symbol].store(wide.v[0], std::memory_order_relaxed);
    }
  }
  std::atomic<uint64_t> torn{0};
  std::vector<std::atomic<int64_t>> latest = std::vector<std::atomic<int64_t>>(Symbols);
};

Registry &bondRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<ChBondSym>();
    r.addSymbol<ChStockSym>();
    r.addSymbol<ChWideSym>();
    r.addNode("BondCollector", nodeFactory<BondCollectorNode>());
    r.addNode("WideCheck", nodeFactory<WideCheckNode>());
    return r;
  }();
  return registry;
}

std::string bondConfig(const std::string &params, const std::string &thread = "thread: symbols, ") {
  return R"(
symbols: [{ type: changes.Bond, capacity: 8, maxDims: [4] }]
nodes:
  - { name: bonds, type: SymbolPublisher, )" +
         thread + "params: " + params + R"( }
  - { name: collector, type: BondCollector }
)";
}

} // namespace

TEST(SymbolPublisher, Publishes) {
  Engine engine(bondRegistry());
  engine.configure(parseYaml(bondConfig("{ symbols: changes.Bond, message: Bonds }"), "test.yaml"));
  SymbolTable<ChBondSym> bonds = engine.getSymbolTable<ChBondSym>();
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  const SymbolId de = bonds.getIndex(ChBondSym{.h = MainSymbol::of("DE 2030"), .maturity = 20300815});
  bonds.at(de).coupons().push()->amount = 25; // its arrays: on the thread that added it, before others see the ID
  engine.start();
  auto &node = *dynamic_cast<SymbolPublisherNode *>(engine.findNode("bonds"));
  auto &collector = *dynamic_cast<BondCollectorNode *>(engine.findNode("collector"));
  EXPECT_EQ(node.message(), "Bonds");
  EXPECT_EQ(&node.store(), engine.findSymbolStore(ChBondSym::SYM_ID));
  EXPECT_EQ(engine.findDispatcher("Bonds")->describe(),
            "Bonds (changes.Bond v1): published by bonds; subscribed by collector");

  ASSERT_TRUE(waitFor([&] { return collector.count() == 1; }));
  EXPECT_EQ(collector.at(0).symbol, de) << "about the symbol itself";
  EXPECT_EQ(collector.at(0).name, "DE 2030");
  EXPECT_EQ(collector.at(0).maturity, 20300815);
  EXPECT_EQ(collector.at(0).coupons, 0u) << "the arrays are not in the message";

  const SymbolId us = names.getIndex(MainSymbol::of("US 2034")); // the name only
  ASSERT_TRUE(waitFor([&] { return collector.count() == 2; }));
  EXPECT_EQ(collector.at(1).symbol, us);
  EXPECT_EQ(collector.at(1).name, "US 2034");
  EXPECT_EQ(collector.at(1).maturity, 0) << "a level not filled: 0";

  names.getIndex(MainSymbol::of("DE 2030")); // no change
  bonds.getIndex(ChBondSym{.h = MainSymbol::of("US 2034"), .maturity = 20340215});
  ASSERT_TRUE(waitFor([&] { return collector.count() == 3; }));
  EXPECT_EQ(collector.at(2).symbol, us);
  EXPECT_EQ(collector.at(2).maturity, 20340215) << "again once filled";
  std::this_thread::sleep_for(20ms);
  EXPECT_EQ(collector.count(), 3u);
  EXPECT_EQ(node.published(), 3u);
  EXPECT_EQ(node.rescans(), 0u);
  engine.stop();
}

// A thread adds symbols by name, then fills their level, while the node publishes them: a message has the whole level
// or none of it (read() copies what is filled), and the last message of each symbol has it
TEST(SymbolPublisher, FillsWhilePublishing) {
  constexpr int64_t Symbols = WideCheckNode::Symbols;
  Engine engine(bondRegistry());
  engine.configure(parseYaml(R"(
threads: [{ name: symbols, io: busy }]
symbols: [{ type: changes.Wide, capacity: 20000 }]
nodes:
  - { name: wides, type: SymbolPublisher, thread: symbols, params: { symbols: changes.Wide, message: Wides } }
  - { name: check, type: WideCheck }
)",
                             "test.yaml"));
  engine.start();
  auto &check = *dynamic_cast<WideCheckNode *>(engine.findNode("check"));
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  SymbolTable<ChWideSym> wides = engine.getSymbolTable<ChWideSym>();
  for (int64_t i = 0; i < Symbols; ++i) {
    const std::string name = "W" + std::to_string(i);
    const SymbolId id = names.getIndex(MainSymbol::of(name));
    ChWideSym wide{.h = MainSymbol::of(name)};
    std::ranges::fill(wide.v, i + 1);
    ASSERT_EQ(wides.getIndex(wide), id);
  }
  EXPECT_TRUE(waitFor([&] {
    for (int64_t i = 0; i < Symbols; ++i) {
      if (check.latest[i].load(std::memory_order_relaxed) != i + 1) {
        return false;
      }
    }
    return true;
  }));
  EXPECT_EQ(check.torn.load(), 0u);
  auto &node = *dynamic_cast<SymbolPublisherNode *>(engine.findNode("wides"));
  std::printf("published %llu, rescans %llu\n", (unsigned long long)node.published(),
              (unsigned long long)node.rescans());
  engine.stop();
}

TEST(SymbolPublisher, Errors) {
  const auto error = [](const std::string &config) {
    return errorOf([&] {
      Engine engine(bondRegistry());
      engine.configure(parseYaml(config, "test.yaml"));
    });
  };
  EXPECT_NE(error(bondConfig("{ symbols: changes.Bond, message: Bonds }", "")).find("give the node a thread"),
            std::string::npos);
  EXPECT_NE(error(bondConfig("{ message: Bonds }")).find("symbols is missing"), std::string::npos)
      << error(bondConfig("{ message: Bonds }"));
  EXPECT_NE(error(bondConfig("{ symbols: changes.Bill, message: Bonds }")).find("unknown symbol type changes.Bill"),
            std::string::npos);
  EXPECT_NE(error(bondConfig("{ symbols: changes.Stock, message: Bonds }")).find("not activated"), std::string::npos)
      << error(bondConfig("{ symbols: changes.Stock, message: Bonds }"));
  EXPECT_NE(error(bondConfig("{ symbols: changes.Bond }")).find("message"), std::string::npos)
      << error(bondConfig("{ symbols: changes.Bond }"));
  EXPECT_NE(error(bondConfig("{ symbols: changes.Bond, message: Bonds, from: now }")).find("from"), std::string::npos)
      << error(bondConfig("{ symbols: changes.Bond, message: Bonds, from: now }"));

  // The message name has another type
  Engine engine(bondRegistry());
  engine.addMessage("Bonds", symInfo<ChStockSym>());
  const std::string other = errorOf([&] {
    engine.configure(parseYaml(bondConfig("{ symbols: changes.Bond, message: Bonds }"), "test.yaml"));
    engine.start();
  });
  EXPECT_NE(other.find("message Bonds has type changes.Stock, not changes.Bond"), std::string::npos) << other;
}
