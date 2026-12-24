#include "../TestPlatform.hpp"

#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/SharedMemory.hpp>

#include <atomic>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;

namespace hier_syms {

/// Adds attributes to MainSymbol, and its identity: the name
struct StockSym {
  NN_SYM("h.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

struct StockV2Sym {
  NN_SYM("h.Stock", 2)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  double tickSize; // new in version 2
};

/// A third level
struct OptionSym {
  NN_SYM("h.Option", 1)
  StockSym h;
  int64_t strike;
};

struct FutureSym {
  NN_SYM("h.Future", 1)
  MainSymbol h;
  uint64_t expiry;
};

struct VenueRef {
  uint64_t venue;
};

/// Arrays declared after the parent
struct ListedSym {
  MainSymbol h;
  NN_VSYM("h.Listed", 1, (VenueRef, venues))
  uint32_t lotSize;
  uint32_t _pad0;
};

/// Tells its symbols apart with more than the name
struct TickerSym {
  NN_SYM("h.Ticker", 1)
  MainSymbol h;
  uint32_t exchange;
  uint32_t _pad0;

  uint64_t hash() const { return h.hash() ^ exchange; }
  bool operator==(const TickerSym &other) const { return h == other.h && exchange == other.exchange; }
};

/// MainSymbol in a version 2, and a Stock on it: the fields after h move
struct MainV2Symbol {
  NN_SYM("main", 2)
  char name[64];
  uint64_t extra;
  uint64_t hash() const { return hashText(name); }
  bool operator==(const MainV2Symbol &) const = default;
};
struct StockOnMainV2Sym {
  NN_SYM("h.Stock", 3)
  MainV2Symbol h;
  uint32_t currency;
  uint32_t lotSize;
  double tickSize;
  uint64_t more;
};

} // namespace hier_syms

using namespace hier_syms;

static_assert(IsSymbol<StockSym> && IsSymbol<OptionSym> && IsSymbol<ListedSym>, "the identity of the parent");
static_assert(HasParentSymbol<OptionSym> && !HasParentSymbol<MainSymbol>);
static_assert(SymInfo<OptionSym>.parent == &SymInfo<StockSym> && SymInfo<StockSym>.parent == &SymInfo<MainSymbol>);
static_assert(SymInfo<OptionSym>.identity == MainSymbol::SYM_ID && SymInfo<TickerSym>.identity == TickerSym::SYM_ID);
static_assert(SymInfo<ListedSym>.dims == 1 && SymInfo<ListedSym>.dimsOffset == sizeof(MainSymbol));
static_assert(MainSymbol::SYM_ID == typeIdOf("main") && MainSymbol::SYM_TYPE == "main" && sizeof(MainSymbol) == 64);

TEST(EngineSymbolHierarchy, MainSymbol) {
  const MainSymbol aapl = MainSymbol::of("AAPL");
  EXPECT_EQ(aapl.nameView(), "AAPL");
  EXPECT_EQ(aapl, MainSymbol{.name = "AAPL"});
  EXPECT_EQ(aapl.hash(), MainSymbol{.name = "AAPL"}.hash());

  const std::string longest(64, 'x');
  MainSymbol symbol{};
  EXPECT_TRUE(symbol.setName(longest));
  EXPECT_EQ(symbol.nameView(), longest) << "64 characters, without a 0 at the end";
  EXPECT_FALSE(symbol.setName(longest + "y"));
  EXPECT_THROW(MainSymbol::of(longest + "y"), std::length_error);
  EXPECT_NE(Registry().symbol("main"), nullptr) << "in every registry";
}

TEST(EngineSymbolHierarchy, ViewsOfParents) {
  Registry registry;
  registry.addSymbol<OptionSym>();
  EXPECT_NE(registry.symbol("h.Stock"), nullptr) << "the parents are registered with their derived type";
  Engine engine(registry);
  engine.addSymbolTable("h.Option", 10);

  SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  EXPECT_EQ(&names.store(), &options.store()) << "one table, seen as its parents";

  const SymbolId id = names.getIndex(MainSymbol::of("AAPL 150C"));
  EXPECT_EQ(id, 0u);
  EXPECT_EQ(options.at(id).strike, 0) << "the fields of the derived types are 0";
  EXPECT_EQ(stocks.find(StockSym{.h = MainSymbol::of("AAPL 150C")}), id);
  EXPECT_EQ(options.getIndex(OptionSym{.h = {.h = MainSymbol::of("AAPL 150C"), .lotSize = 100}, .strike = 150}), id)
      << "the same name";
  EXPECT_EQ(options.at(id).strike, 150) << "the fields of the derived types, filled";
  EXPECT_EQ(stocks.at(id).lotSize, 100u);
  EXPECT_EQ(names.at(id).nameView(), "AAPL 150C");
  EXPECT_EQ(options.getIndex(OptionSym{.h = {.h = MainSymbol::of("AAPL 160C")}, .strike = 160}), 1u);
  EXPECT_EQ(options.at(1).strike, 160);
  EXPECT_EQ(names.size(), 2u);

  EXPECT_THROW(engine.getSymbolTable<FutureSym>(), std::logic_error) << "not a parent";
}

TEST(EngineSymbolHierarchy, TwoDerivedTables) {
  Registry registry;
  registry.addSymbol<StockSym>();
  registry.addSymbol<FutureSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Stock", 4);
  engine.addSymbolTable("h.Future", 4);
  try {
    engine.getSymbolTable<MainSymbol>();
    FAIL() << "no error";
  } catch (const std::logic_error &e) {
    EXPECT_STREQ(e.what(), "symbol type main is the parent of two tables, h.Stock and h.Future: use their types");
  }
  EXPECT_NO_THROW(engine.getSymbolTable<StockSym>());

  engine.addSymbolTable("main", 4);
  EXPECT_EQ(&engine.getSymbolTable<MainSymbol>().store(), engine.findSymbolStore(MainSymbol::SYM_ID))
      << "its own table first";
}

TEST(EngineSymbolHierarchy, VersionOfTheConfig) {
  Registry registry;
  registry.addSymbol<StockSym>();
  registry.addSymbol<StockV2Sym>();
  Engine engine(registry);
  try {
    engine.addSymbolTable("h.Stock", 4, {}, 3);
    FAIL() << "no error";
  } catch (const std::invalid_argument &e) {
    EXPECT_STREQ(e.what(), "symbol type h.Stock has no version 3");
  }
  engine.addSymbolTable("h.Stock", 4, {}, 1);
  try {
    engine.getSymbolTable<StockV2Sym>();
    FAIL() << "no error";
  } catch (const std::logic_error &e) {
    EXPECT_STREQ(e.what(), "h.Stock version 2 (80 bytes) is newer than the version of the table, h.Stock version 1 "
                           "(72 bytes)");
  }
  EXPECT_NO_THROW(engine.getSymbolTable<StockSym>());
  EXPECT_NO_THROW(engine.getSymbolTable<MainSymbol>());

  Engine newest(registry);
  newest.addSymbolTable("h.Stock", 4);
  SymbolTable<StockSym> v1 = newest.getSymbolTable<StockSym>();
  const SymbolId id = v1.getIndex(StockSym{.h = MainSymbol::of("MSFT"), .currency = 840, .lotSize = 1});
  EXPECT_EQ(newest.getSymbolTable<StockV2Sym>().at(id).tickSize, 0.0) << "an older view reads as it is";
  EXPECT_EQ(newest.getSymbolTable<StockV2Sym>().at(id).currency, 840u);
}

// A node that knows only names adds a symbol, nodes that know more fill the fields of their levels: once
TEST(EngineSymbolHierarchy, FillsEachLevelOnce) {
  Registry registry;
  registry.addSymbol<OptionSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Option", 10);
  SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  const MainSymbol aapl = MainSymbol::of("AAPL 150C");

  const SymbolId id = names.getIndex(aapl);
  EXPECT_TRUE(names.filled(id));
  EXPECT_FALSE(stocks.filled(id));
  EXPECT_FALSE(options.filled(id));
  EXPECT_EQ(names.store().filled(id), sizeof(MainSymbol));

  EXPECT_EQ(stocks.getIndex(StockSym{.h = aapl, .currency = 840, .lotSize = 100}), id) << "the same ID";
  EXPECT_TRUE(stocks.filled(id));
  EXPECT_FALSE(options.filled(id));
  EXPECT_EQ(stocks.at(id).currency, 840u);
  EXPECT_EQ(stocks.at(id).lotSize, 100u);
  EXPECT_EQ(options.at(id).strike, 0) << "a level not filled reads 0";

  EXPECT_EQ(stocks.getIndex(StockSym{.h = aapl, .currency = 978, .lotSize = 10}), id);
  EXPECT_EQ(stocks.at(id).currency, 840u) << "filled once: the first key's";
  EXPECT_EQ(stocks.at(id).lotSize, 100u);

  EXPECT_EQ(options.getIndex(OptionSym{.h = {.h = aapl, .currency = 1, .lotSize = 1}, .strike = 150}), id);
  EXPECT_TRUE(options.filled(id));
  EXPECT_EQ(options.at(id).strike, 150) << "the fields of its own level";
  EXPECT_EQ(options.at(id).h.currency, 840u) << "the stock's stay";
  EXPECT_EQ(options.at(id).h.lotSize, 100u);
  EXPECT_EQ(names.at(id).nameView(), "AAPL 150C");

  const MainSymbol msft = MainSymbol::of("MSFT 300P");
  const SymbolId put = options.getIndex(OptionSym{.h = {.h = msft, .currency = 840, .lotSize = 100}, .strike = 300});
  EXPECT_TRUE(options.filled(put)) << "added by the table's own type: all its levels";
  EXPECT_EQ(stocks.getIndex(StockSym{.h = msft, .currency = 1}), put);
  EXPECT_EQ(options.at(put).h.currency, 840u);

  const SymbolId ibm = names.getIndex(MainSymbol::of("IBM"));
  EXPECT_EQ(options.find(OptionSym{.h = {.h = MainSymbol::of("IBM")}, .strike = 5}), ibm);
  EXPECT_FALSE(options.filled(ibm)) << "find() fills nothing";
  EXPECT_EQ(options.at(ibm).strike, 0);
}

// A newer version's fields are filled like a level's
TEST(EngineSymbolHierarchy, FillsNewerFieldsOnce) {
  Registry registry;
  registry.addSymbol<StockSym>();
  registry.addSymbol<StockV2Sym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Stock", 4);
  SymbolTable<StockSym> v1 = engine.getSymbolTable<StockSym>();
  SymbolTable<StockV2Sym> v2 = engine.getSymbolTable<StockV2Sym>();

  const SymbolId id = v1.getIndex(StockSym{.h = MainSymbol::of("MSFT"), .currency = 840, .lotSize = 1});
  EXPECT_TRUE(v1.filled(id));
  EXPECT_FALSE(v2.filled(id));
  EXPECT_EQ(v2.getIndex(StockV2Sym{.h = MainSymbol::of("MSFT"), .currency = 978, .lotSize = 5, .tickSize = 0.01}), id);
  EXPECT_TRUE(v2.filled(id));
  EXPECT_EQ(v2.at(id).tickSize, 0.01) << "the newer field";
  EXPECT_EQ(v2.at(id).currency, 840u) << "the older ones stay";
  EXPECT_EQ(v2.at(id).lotSize, 1u);
}

// Two nodes fill the same symbols with other values while others read them: each symbol gets the values of one of them,
// whole, and they don't change once filled
TEST(EngineSymbolHierarchy, FillWhileOthersRead) {
  Registry registry;
  registry.addSymbol<OptionSym>();
  Engine engine(registry);
  constexpr uint64_t Count = 2000;
  engine.addSymbolTable("h.Option", Count);
  SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  std::vector<MainSymbol> keys;
  for (uint64_t i = 0; i < Count; ++i) {
    keys.push_back(MainSymbol::of("S" + std::to_string(i)));
    ASSERT_EQ(names.getIndex(keys.back()), i);
  }
  std::atomic<bool> done{false};
  std::atomic<uint64_t> wrong{0}, seen{0};
  std::vector<std::thread> threads;
  for (int r = 0; r < 2; ++r) {
    threads.emplace_back([&] {
      std::vector<int64_t> first(Count, 0);
      while (!done.load(std::memory_order_acquire)) {
        for (SymbolId id = 0; id < Count; ++id) {
          if (!options.filled(id)) {
            continue;
          }
          const OptionSym &option = options.at(id);
          // Filler a: strike id, currency 840; filler b: strike -id - 1, currency 978
          const bool a = option.strike == int64_t(id) && option.h.currency == 840 && option.h.lotSize == 100;
          const bool b = option.strike == -int64_t(id) - 1 && option.h.currency == 978 && option.h.lotSize == 10;
          if ((!a && !b) || (first[id] != 0 && first[id] != option.strike + 1000000)) {
            wrong.fetch_add(1, std::memory_order_relaxed);
          }
          if (first[id] == 0) {
            first[id] = option.strike + 1000000;
            seen.fetch_add(1, std::memory_order_relaxed);
          }
        }
      }
    });
  }
  for (const bool a : {true, false}) {
    threads.emplace_back([&, a] {
      for (uint64_t i = 0; i < Count; ++i) {
        const OptionSym option{.h = {.h = keys[i], .currency = a ? 840u : 978u, .lotSize = a ? 100u : 10u},
                               .strike = a ? int64_t(i) : -int64_t(i) - 1};
        if (options.getIndex(option) != i) {
          wrong.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  threads[2].join();
  threads[3].join();
  done.store(true, std::memory_order_release);
  threads[0].join();
  threads[1].join();
  EXPECT_EQ(wrong.load(), 0u);
  EXPECT_GT(seen.load(), 0u);
  for (SymbolId id = 0; id < Count; ++id) {
    EXPECT_TRUE(options.filled(id));
  }
}

// With shared memory, filled() of each symbol is in the segment, after the slots: other processes see the levels filled
TEST(EngineSymbolHierarchy, FilledInSharedMemory) {
  nntest::TempDir dir("nnsym");
  SharedMemory shm("fill", dir.path());
  SymbolStore store(symInfo<OptionSym>(), 4, nullptr, &shm);
  SymbolTable<MainSymbol> names(store);
  SymbolTable<StockSym> stocks(store);
  const SymbolId a = names.getIndex(MainSymbol::of("A"));
  const SymbolId b = stocks.getIndex(StockSym{.h = MainSymbol::of("B"), .currency = 1});

  ShmSegment other = ShmSegment::open(store.segment()->path()); // as another process maps it
  const ShmHeader &header = other.header();
  ASSERT_EQ(header.params[2], 4 * store.slotSize()) << "after the slots";
  ASSERT_GE(other.payloadSize(), header.params[2] + 4 * sizeof(uint32_t));
  const auto filledOf = [&](SymbolId id) {
    uint32_t filled = 0;
    std::memcpy(&filled, static_cast<const std::byte *>(other.payload()) + header.params[2] + id * 4, 4);
    return filled;
  };
  EXPECT_EQ(filledOf(a), sizeof(MainSymbol));
  EXPECT_EQ(filledOf(b), sizeof(StockSym));
  stocks.getIndex(StockSym{.h = MainSymbol::of("A"), .currency = 2});
  EXPECT_EQ(filledOf(a), sizeof(StockSym));
  const auto *slotA = static_cast<const std::byte *>(other.payload()) + a * store.slotSize();
  EXPECT_EQ(reinterpret_cast<const StockSym *>(slotA)->currency, 2u);
}

TEST(EngineSymbolHierarchy, ArraysAfterTheParent) {
  Registry registry;
  registry.addSymbol<ListedSym>();
  Engine engine(registry);
  const uint32_t maxDims[] = {3};
  engine.addSymbolTable("h.Listed", 4, maxDims);
  SymbolTable<ListedSym> listed = engine.getSymbolTable<ListedSym>();

  ListedSym key{};
  key.h.setName("VOD");
  key.lotSize = 10;
  key.dims[0] = {1, 999, 999, 1}; // descriptors of the key are not copied
  const SymbolId id = listed.getIndex(key);
  ListedSym &vod = listed.at(id);
  EXPECT_EQ(vod.h.nameView(), "VOD");
  EXPECT_EQ(vod.lotSize, 10u);
  EXPECT_EQ(vod.venues().size(), 0u);
  EXPECT_EQ(vod.venues().capacity(), 3u);
  vod.venues().push()->venue = 7;
  EXPECT_EQ(listed.at(id).venues()[0].venue, 7u);
  EXPECT_EQ(engine.getSymbolTable<MainSymbol>().find(MainSymbol::of("VOD")), id);
}

TEST(EngineSymbolHierarchy, OwnIdentity) {
  Registry registry;
  registry.addSymbol<TickerSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Ticker", 4);
  SymbolTable<TickerSym> tickers = engine.getSymbolTable<TickerSym>();
  const SymbolId a = tickers.getIndex(TickerSym{.h = MainSymbol::of("BP"), .exchange = 1});
  const SymbolId b = tickers.getIndex(TickerSym{.h = MainSymbol::of("BP"), .exchange = 2});
  EXPECT_NE(a, b);
  try {
    engine.getSymbolTable<MainSymbol>();
    FAIL() << "no error";
  } catch (const std::logic_error &e) {
    EXPECT_STREQ(e.what(), "h.Ticker tells its symbols apart with the hash() of h.Ticker, main with another");
  }
}

TEST(EngineSymbolHierarchy, ParentVersionConflict) {
  Registry registry;
  registry.addSymbol<StockSym>();
  registry.addSymbol<StockOnMainV2Sym>();
  bool found = false;
  for (const std::string &error : registry.errors()) {
    found = found || error.find("versions of a derived type must have the same parent") != std::string::npos;
  }
  EXPECT_TRUE(found) << "a new version of the parent moves the fields of the derived types";
  EXPECT_THROW(Engine{registry}, std::invalid_argument);
}
