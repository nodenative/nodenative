#include "../TestPlatform.hpp"

#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/SharedMemory.hpp>
#include <native/log.hpp>

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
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

/// A hierarchy without MainSymbol: its identity, then a level with an attribute
struct PairSym {
  NN_SYM("h.Pair", 1)
  uint32_t base;
  uint32_t quote;
  uint64_t hash() const { return (uint64_t(base) << 32) | quote; }
  bool operator==(const PairSym &) const = default;
  NN_FIELDS(PairSym, base, quote)
};
struct PairInfoSym {
  NN_SYM("h.PairInfo", 1)
  PairSym h;
  double tick;
  NN_FIELDS(PairInfoSym, h, tick)
};

/// Padding after lot, and a text: neither a byte after the text's end nor the padding is a value
struct PaddedSym {
  NN_SYM("h.Padded", 1)
  MainSymbol h;
  uint32_t lot;
  // 4 bytes of padding
  uint64_t big;
  char venue[8];
  NN_FIELDS(PaddedSym, h, lot, big, venue)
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

// A key with other values than the fields a symbol has filled keeps them, and is logged once per symbol and key size
TEST(EngineSymbolHierarchy, KeptValuesWarnOnce) {
  Registry registry;
  registry.addSymbol<OptionSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Option", 4);
  SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  const SymbolStore &store = options.store();
  const MainSymbol aapl = MainSymbol::of("AAPL 150C");

  const SymbolId id = names.getIndex(aapl);
  stocks.getIndex(StockSym{.h = aapl, .currency = 840, .lotSize = 100});
  stocks.getIndex(StockSym{.h = aapl, .currency = 840, .lotSize = 100});
  names.getIndex(aapl);
  EXPECT_EQ(store.kept(), 0u) << "the same values, or only the identity";

  stocks.getIndex(StockSym{.h = aapl, .currency = 978, .lotSize = 100});
  EXPECT_EQ(store.kept(), 1u);
  stocks.getIndex(StockSym{.h = aapl, .currency = 978, .lotSize = 10});
  EXPECT_EQ(store.kept(), 1u) << "once per symbol and key size";
  EXPECT_EQ(stocks.at(id).currency, 840u) << "the first values stay";

  options.getIndex(OptionSym{.h = {.h = aapl, .currency = 840, .lotSize = 100}, .strike = 150});
  EXPECT_EQ(store.kept(), 1u) << "fills the strike: the stock's fields are the same";
  options.getIndex(OptionSym{.h = {.h = aapl, .currency = 840, .lotSize = 100}, .strike = 160});
  EXPECT_EQ(store.kept(), 2u) << "another key size";
  EXPECT_EQ(options.at(id).strike, 150);

  const SymbolId msft = names.getIndex(MainSymbol::of("MSFT"));
  options.getIndex(OptionSym{.h = {.h = MainSymbol::of("MSFT"), .currency = 1}, .strike = 1});
  options.getIndex(OptionSym{.h = {.h = MainSymbol::of("MSFT"), .currency = 2}, .strike = 1});
  EXPECT_EQ(store.kept(), 3u) << "once per symbol";
  EXPECT_EQ(options.at(msft).h.currency, 1u);

  // From another process: the fields its record has
  const MainSymbol ibm = MainSymbol::of("IBM");
  const SymbolId ibmId = stocks.getIndex(StockSym{.h = ibm, .currency = 840, .lotSize = 100});
  const OptionSym record{.h = {.h = ibm, .currency = 840, .lotSize = 7}, .strike = 150};
  alignas(8) std::byte key[sizeof(OptionSym)];
  EXPECT_EQ(options.store().internRecord(&record, sizeof(StockSym), key), ibmId);
  EXPECT_EQ(store.kept(), 4u) << "lotSize";
}

// Padding, bytes after the end of a text, and the descriptors of the arrays are not values
TEST(EngineSymbolHierarchy, KeptValuesOnlyFields) {
  Registry registry;
  registry.addSymbol<PaddedSym>();
  registry.addSymbol<ListedSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Padded", 4);
  const uint32_t maxDims[] = {3};
  engine.addSymbolTable("h.Listed", 4, maxDims);
  SymbolTable<PaddedSym> padded = engine.getSymbolTable<PaddedSym>();
  SymbolTable<ListedSym> listed = engine.getSymbolTable<ListedSym>();

  const auto key = [](uint32_t lot, const char *venue) {
    PaddedSym symbol;
    std::memset(&symbol, 0xab, sizeof(symbol)); // not value-initialized
    symbol.h = MainSymbol::of("VOD");
    symbol.lot = lot;
    symbol.big = 1;
    std::strncpy(symbol.venue, venue, sizeof(symbol.venue) - 1);
    symbol.venue[std::strlen(venue)] = 0;
    return symbol;
  };
  PaddedSym first{};
  first.h = MainSymbol::of("VOD");
  first.lot = 10;
  first.big = 1;
  std::strcpy(first.venue, "XLON");
  const SymbolId id = padded.getIndex(first);
  EXPECT_EQ(padded.getIndex(key(10, "XLON")), id);
  EXPECT_EQ(padded.store().kept(), 0u) << "padding and bytes after the text";
  padded.getIndex(key(10, "XPAR"));
  EXPECT_EQ(padded.store().kept(), 1u) << "the text";

  ListedSym vod{};
  vod.h.setName("VOD");
  vod.lotSize = 10;
  listed.getIndex(vod);
  vod.dims[0] = {1, 999, 999, 1};
  listed.getIndex(vod);
  EXPECT_EQ(listed.store().kept(), 0u) << "the descriptors of the key are not the table's";
  vod.lotSize = 20;
  listed.getIndex(vod);
  EXPECT_EQ(listed.store().kept(), 1u) << "a type without NN_FIELDS: its bytes";
}

TEST(EngineSymbolHierarchy, DifferentFields) {
  const std::vector<detail::RecordColumn> columns = detail::recordColumns(SymInfo<PaddedSym>);
  PaddedSym a{};
  a.h = MainSymbol::of("A");
  a.lot = 10;
  a.big = 1;
  std::strcpy(a.venue, "XLON");
  PaddedSym b = a;
  EXPECT_EQ(detail::differentFields(columns, &a, &b, 0, sizeof(PaddedSym)), "");
  b.lot = 20;
  b.big = 2;
  EXPECT_EQ(detail::differentFields(columns, &a, &b, 0, sizeof(PaddedSym)), "lot, big");
  EXPECT_EQ(detail::differentFields(columns, &a, &b, 0, offsetof(PaddedSym, big)), "lot") << "up to end";
  EXPECT_EQ(detail::differentFields(columns, &a, &b, offsetof(PaddedSym, big), sizeof(PaddedSym)), "big")
      << "from begin";
  b.h = MainSymbol::of("B");
  EXPECT_EQ(detail::differentFields(columns, &a, &b, 0, sizeof(MainSymbol)), "name") << "the alias of h.name";
}

// Two nodes fill the same symbols with other values while others read them: each symbol gets the values of one of them,
// whole, and they don't change once filled
TEST(EngineSymbolHierarchy, FillWhileOthersRead) {
  // Each symbol gets a warning, for the values of the other filler: not shown
  native::log::Options quiet;
  quiet.levels = {{"symbols", native::log::Level::Error}};
  native::log::setup(quiet);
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
  EXPECT_EQ(options.store().kept(), Count) << "the second key of each symbol has other values";
  native::log::setup(native::log::Options{});
}

// read() copies the levels filled, the others 0, while getIndex() fills them on other threads: no data race (TSan),
// and each copy has whole levels, which don't change once filled
TEST(EngineSymbolHierarchy, ReadWhileFilled) {
  Registry registry;
  registry.addSymbol<OptionSym>();
  Engine engine(registry);
  constexpr uint64_t Count = 2000;
  engine.addSymbolTable("h.Option", Count);
  SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  std::vector<MainSymbol> keys;
  for (uint64_t i = 0; i < Count; ++i) {
    keys.push_back(MainSymbol::of("S" + std::to_string(i)));
    ASSERT_EQ(names.getIndex(keys.back()), i);
  }
  std::atomic<bool> done{false};
  // Relaxed: the fills start after a first copy of each reader, which no happens-before orders with them, as in an
  // engine whose threads don't wait for each other. A copy of the bytes not filled yet is then a race TSan sees.
  std::atomic<int> passes{0};
  std::atomic<uint64_t> wrong{0};
  std::vector<std::thread> threads;
  for (int r = 0; r < 2; ++r) {
    threads.emplace_back([&] {
      std::vector<OptionSym> last(Count, OptionSym{});
      for (bool first = true; !done.load(std::memory_order_acquire); first = false) {
        for (SymbolId id = 0; id < Count; ++id) {
          const OptionSym option = options.read(id);
          const int64_t strike = int64_t(id) + 1;
          const uint32_t currency = option.h.currency;
          const bool stock = (currency == 0 && option.h.lotSize == 0) || (currency == 840 && option.h.lotSize == 100) ||
                             (currency == 978 && option.h.lotSize == 10);
          const bool level = option.strike == 0 ? true : currency != 0 && std::abs(option.strike) == strike;
          // Once filled, a level keeps its values
          const OptionSym &before = last[id];
          const bool kept = (before.h.currency == 0 || before.h.currency == currency) &&
                            (before.strike == 0 || before.strike == option.strike);
          if (option.h.h.nameView() != keys[id].nameView() || !stock || !level || !kept) {
            wrong.fetch_add(1, std::memory_order_relaxed);
          }
          last[id] = option;
        }
        if (first) {
          passes.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (const bool a : {true, false}) {
    threads.emplace_back([&, a] {
      while (passes.load(std::memory_order_relaxed) < 2) {
        std::this_thread::yield();
      }
      for (uint64_t i = 0; i < Count; ++i) {
        const StockSym stock{.h = keys[i], .currency = a ? 840u : 978u, .lotSize = a ? 100u : 10u};
        const OptionSym option{.h = stock, .strike = a ? int64_t(i) + 1 : -int64_t(i) - 1};
        if (stocks.getIndex(stock) != i || options.getIndex(option) != i) {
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
  for (SymbolId id = 0; id < Count; ++id) {
    EXPECT_NE(options.read(id).strike, 0);
  }
}

// The name of a symbol without MainSymbol: the JSON of its identity, which doesn't change, not of the levels that a
// getIndex() may fill while it is read
TEST(EngineSymbolHierarchy, NameOfTheIdentity) {
  Registry registry;
  registry.addSymbol<PairInfoSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.PairInfo", 4);
  SymbolTable<PairInfoSym> infos = engine.getSymbolTable<PairInfoSym>();
  const SymbolId id = infos.getIndex(PairInfoSym{.h = {.base = 1, .quote = 2}, .tick = 0.5});
  const SymbolStore &store = infos.store();
  EXPECT_EQ(symbolName(store.info(), store.slot(id)), R"({"base":1,"quote":2})");
  EXPECT_EQ(symbolName(SymInfo<PairSym>, store.slot(id)), R"({"base":1,"quote":2})");
}

// read() of a symbol partly filled: the levels filled, the rest 0; the arrays are not in the copy
TEST(EngineSymbolHierarchy, Read) {
  Registry registry;
  registry.addSymbol<OptionSym>();
  registry.addSymbol<ListedSym>();
  Engine engine(registry);
  engine.addSymbolTable("h.Option", 4);
  SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  const MainSymbol aapl = MainSymbol::of("AAPL");
  const SymbolId id = stocks.getIndex(StockSym{.h = aapl, .currency = 840, .lotSize = 100});

  OptionSym option = options.read(id);
  EXPECT_EQ(option.h.h.nameView(), "AAPL");
  EXPECT_EQ(option.h.currency, 840u);
  EXPECT_EQ(option.h.lotSize, 100u);
  EXPECT_EQ(option.strike, 0) << "a level not filled";
  EXPECT_EQ(stocks.read(id).currency, 840u) << "a view of a parent level";

  options.getIndex(OptionSym{.h = {.h = aapl}, .strike = 150});
  EXPECT_EQ(options.read(id).strike, 150);
  EXPECT_EQ(options.read(id).h.currency, 840u) << "filled once";

  OptionSym copy{};
  std::memset(&copy, 0xff, sizeof(copy));
  EXPECT_EQ(options.store().read(id, &copy, sizeof(StockSym)), sizeof(OptionSym)) << "returns filled()";
  EXPECT_EQ(copy.h.lotSize, 100u);
  EXPECT_EQ(copy.strike, -1) << "no byte after size";

  const uint32_t maxDims[] = {3};
  engine.addSymbolTable("h.Listed", 4, maxDims);
  SymbolTable<ListedSym> listed = engine.getSymbolTable<ListedSym>();
  ListedSym key{};
  key.h.setName("VOD");
  key.lotSize = 10;
  const SymbolId vod = listed.getIndex(key);
  listed.at(vod).venues().push()->venue = 7;
  const ListedSym read = listed.read(vod);
  EXPECT_EQ(read.lotSize, 10u);
  EXPECT_EQ(read.venues().size(), 0u) << "the descriptors are 0: their offsets are from the slot";
  EXPECT_EQ(read.venues().capacity(), 0u);
  EXPECT_EQ(listed.at(vod).venues().size(), 1u);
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

TEST(EngineSymbolHierarchy, Levels) {
  const std::vector<SymbolLevel> levels = symbolLevels(symInfo<OptionSym>());
  ASSERT_EQ(levels.size(), 3u);
  EXPECT_EQ(levels[0].type, OptionSym::SYM_ID);
  EXPECT_EQ(levels[0].size, sizeof(OptionSym));
  EXPECT_EQ(levels[1].type, StockSym::SYM_ID);
  EXPECT_EQ(levels[1].version, 1u);
  EXPECT_EQ(levels[1].size, sizeof(StockSym));
  EXPECT_EQ(levels[2].type, MainSymbol::SYM_ID);
  EXPECT_EQ(identityLevel(symInfo<OptionSym>()), 2u) << "the name";
  EXPECT_EQ(identityLevel(symInfo<TickerSym>()), 0u) << "its own";
  EXPECT_EQ(identityLevel(symInfo<MainSymbol>()), 0u);
}

// The start of the struct of the most detailed type both have, in the smaller version
TEST(EngineSymbolHierarchy, CommonPrefix) {
  const auto prefix = [](const RecordInfo &theirs, const RecordInfo &ours) {
    const std::vector<SymbolLevel> levels = symbolLevels(theirs);
    return commonPrefix(levels, levels[identityLevel(theirs)].type, ours);
  };
  EXPECT_EQ(prefix(symInfo<OptionSym>(), symInfo<OptionSym>()), sizeof(OptionSym));
  EXPECT_EQ(prefix(symInfo<OptionSym>(), symInfo<StockSym>()), sizeof(StockSym)) << "a parent reads its start";
  EXPECT_EQ(prefix(symInfo<StockSym>(), symInfo<OptionSym>()), sizeof(StockSym)) << "the rest is not filled";
  EXPECT_EQ(prefix(symInfo<OptionSym>(), symInfo<FutureSym>()), sizeof(MainSymbol)) << "siblings: the name";
  EXPECT_EQ(prefix(symInfo<OptionSym>(), symInfo<MainSymbol>()), sizeof(MainSymbol));
  EXPECT_EQ(prefix(symInfo<StockV2Sym>(), symInfo<OptionSym>()), sizeof(StockSym)) << "the older version";
  EXPECT_EQ(prefix(symInfo<StockSym>(), symInfo<StockV2Sym>()), sizeof(StockSym));
  EXPECT_EQ(prefix(symInfo<StockV2Sym>(), symInfo<StockSym>()), sizeof(StockSym));
  // A table would merge the symbols that the other keeps apart, or keep apart those it merges
  EXPECT_EQ(prefix(symInfo<TickerSym>(), symInfo<StockSym>()), 0u);
  EXPECT_EQ(prefix(symInfo<StockSym>(), symInfo<TickerSym>()), 0u);
  EXPECT_EQ(prefix(symInfo<TickerSym>(), symInfo<TickerSym>()), sizeof(TickerSym));

  // Their type alone, from an older process: of ours or a parent, with the identity of that type here
  const SymbolLevel stock{StockSym::SYM_ID, 1, sizeof(StockSym)};
  EXPECT_EQ(commonPrefix({&stock, 1}, 0, symInfo<OptionSym>()), sizeof(StockSym));
  const SymbolLevel option{OptionSym::SYM_ID, 1, sizeof(OptionSym)};
  EXPECT_EQ(commonPrefix({&option, 1}, 0, symInfo<StockSym>()), 0u) << "its parents are not known";
  const SymbolLevel other{typeIdOf("h.Other"), 1, 8};
  EXPECT_EQ(commonPrefix({&other, 1}, 0, symInfo<OptionSym>()), 0u);
}

// A symbol of a parent fills the fields of that level only; one of a derived type gives the fields of ours
TEST(EngineSymbolHierarchy, InternRecordOfAnotherLevel) {
  std::vector<uint64_t> key(sizeof(OptionSym) / 8);
  SymbolStore options(symInfo<OptionSym>(), 4, nullptr);
  const StockSym stock{.h = MainSymbol::of("A"), .currency = 840, .lotSize = 100};
  const SymbolId a = options.internRecord(&stock, sizeof(StockSym), key.data());
  EXPECT_EQ(options.filled(a), sizeof(StockSym));
  const auto &optionA = *static_cast<const OptionSym *>(options.slot(a));
  EXPECT_EQ(optionA.h.currency, 840u);
  EXPECT_EQ(optionA.strike, 0);
  const StockSym named{.h = MainSymbol::of("B"), .currency = 978, .lotSize = 10};
  const SymbolId b = options.internRecord(&named, sizeof(StockSym), key.data(), sizeof(MainSymbol));
  EXPECT_EQ(options.filled(b), sizeof(MainSymbol)) << "only what the other table filled";
  EXPECT_EQ(static_cast<const OptionSym *>(options.slot(b))->h.currency, 0u);
  EXPECT_EQ(options.internRecord(&named, sizeof(StockSym), key.data()), b) << "fills the rest, once";
  EXPECT_EQ(options.filled(b), sizeof(StockSym));
  EXPECT_EQ(static_cast<const OptionSym *>(options.slot(b))->h.currency, 978u);

  SymbolStore stocks(symInfo<StockSym>(), 4, nullptr);
  const OptionSym option{.h = {.h = MainSymbol::of("C"), .currency = 392, .lotSize = 1}, .strike = 150};
  const SymbolId c = stocks.internRecord(&option, sizeof(StockSym), key.data());
  EXPECT_EQ(stocks.filled(c), sizeof(StockSym));
  EXPECT_EQ(static_cast<const StockSym *>(stocks.slot(c))->currency, 392u);
}

// fillRecord() fills a symbol that the table has as internRecord() does, and adds none
TEST(EngineSymbolHierarchy, FillRecord) {
  std::vector<uint64_t> key(sizeof(OptionSym) / 8);
  SymbolStore options(symInfo<OptionSym>(), 4, nullptr);
  const StockSym stock{.h = MainSymbol::of("A"), .currency = 840, .lotSize = 100};
  EXPECT_EQ(options.fillRecord(&stock, sizeof(StockSym), key.data()), UndefinedSymbol) << "unknown";
  EXPECT_EQ(options.size(), 0u);
  const SymbolId a = options.internRecord(&stock, sizeof(StockSym), key.data(), sizeof(MainSymbol));
  EXPECT_EQ(options.filled(a), sizeof(MainSymbol));
  EXPECT_EQ(options.fillRecord(&stock, sizeof(StockSym), key.data()), a);
  EXPECT_EQ(options.filled(a), sizeof(StockSym)) << "the rest filled";
  EXPECT_EQ(static_cast<const OptionSym *>(options.slot(a))->h.currency, 840u);
  const StockSym other{.h = MainSymbol::of("B"), .currency = 978, .lotSize = 10};
  EXPECT_EQ(options.fillRecord(&other, sizeof(StockSym), key.data()), UndefinedSymbol);
  EXPECT_EQ(options.size(), 1u);
}

// A record with other values than its symbol's filled fields changes nothing, not even the levels not filled
TEST(EngineSymbolHierarchy, InternRecordIfSame) {
  std::vector<uint64_t> key(sizeof(OptionSym) / 8);
  SymbolStore options(symInfo<OptionSym>(), 2, nullptr);
  bool differs = true;
  const StockSym stock{.h = MainSymbol::of("A"), .currency = 840, .lotSize = 100};
  const SymbolId a = options.internRecordIfSame(&stock, sizeof(StockSym), UINT32_MAX, key.data(), differs);
  EXPECT_FALSE(differs) << "new";
  EXPECT_EQ(options.filled(a), sizeof(StockSym));
  EXPECT_EQ(options.internRecordIfSame(&stock, sizeof(StockSym), UINT32_MAX, key.data(), differs), a);
  EXPECT_FALSE(differs) << "the same values";

  OptionSym option{.h = {.h = MainSymbol::of("A"), .currency = 978, .lotSize = 100}, .strike = 150};
  EXPECT_EQ(options.internRecordIfSame(&option, sizeof(OptionSym), UINT32_MAX, key.data(), differs), a);
  EXPECT_TRUE(differs) << "currency";
  EXPECT_EQ(options.filled(a), sizeof(StockSym)) << "the strike is not filled either";
  const auto &slot = *static_cast<const OptionSym *>(options.slot(a));
  EXPECT_EQ(slot.h.currency, 840u);
  EXPECT_EQ(slot.strike, 0);
  EXPECT_EQ(options.kept(), 1u) << "logged like intern()";

  option.h.currency = 840;
  EXPECT_EQ(options.internRecordIfSame(&option, sizeof(OptionSym), UINT32_MAX, key.data(), differs), a);
  EXPECT_FALSE(differs);
  EXPECT_EQ(options.filled(a), sizeof(OptionSym)) << "fills the strike";
  EXPECT_EQ(slot.strike, 150);
  option.strike = 160;
  EXPECT_EQ(options.internRecordIfSame(&option, sizeof(OptionSym), UINT32_MAX, key.data(), differs), a);
  EXPECT_TRUE(differs) << "all filled: the strike differs";
  EXPECT_EQ(slot.strike, 150);
  EXPECT_EQ(options.internRecordIfSame(&option, sizeof(OptionSym), sizeof(StockSym), key.data(), differs), a);
  EXPECT_FALSE(differs) << "up to filled: the strike is not compared";

  const MainSymbol b = MainSymbol::of("B");
  EXPECT_EQ(options.internRecordIfSame(&b, sizeof(MainSymbol), UINT32_MAX, key.data(), differs), 1u);
  EXPECT_FALSE(differs) << "only the identity";
  const MainSymbol c = MainSymbol::of("C");
  EXPECT_EQ(options.internRecordIfSame(&c, sizeof(MainSymbol), UINT32_MAX, key.data(), differs), UndefinedSymbol);
  EXPECT_FALSE(differs) << "the table is full";
}

// Threads that add the same symbols with other values: the first one of each symbol adds it, the others differ, also
// when they find it only under the lock that adds symbols
TEST(EngineSymbolHierarchy, InternRecordIfSameFromThreads) {
  constexpr uint32_t Threads = 4, Symbols = 1000;
  SymbolStore stocks(symInfo<StockSym>(), Symbols, nullptr);
  std::vector<std::vector<uint8_t>> same(Threads, std::vector<uint8_t>(Symbols));
  std::atomic<uint32_t> arrived{0};
  std::vector<std::thread> threads;
  for (uint32_t t = 0; t < Threads; ++t) {
    threads.emplace_back([&, t] {
      std::vector<uint64_t> key(sizeof(StockSym) / 8);
      for (uint32_t i = 0; i < Symbols; ++i) {
        const StockSym stock{.h = MainSymbol::of("S" + std::to_string(i)), .currency = t, .lotSize = 1};
        // All the threads at once on each symbol: some find it only under the lock that adds it
        arrived.fetch_add(1);
        while (arrived.load() < (i + 1) * Threads) {
          std::this_thread::yield();
        }
        bool differs = false;
        stocks.internRecordIfSame(&stock, sizeof(StockSym), UINT32_MAX, key.data(), differs);
        same[t][i] = differs ? 0 : 1;
      }
    });
  }
  for (std::thread &thread : threads) {
    thread.join();
  }
  ASSERT_EQ(stocks.size(), Symbols);
  for (SymbolId id = 0; id < Symbols; ++id) {
    const auto &slot = *static_cast<const StockSym *>(stocks.slot(id));
    const uint32_t i = uint32_t(std::stoul(std::string(slot.h.nameView().substr(1))));
    uint32_t added = 0;
    for (uint32_t t = 0; t < Threads; ++t) {
      added += same[t][i];
    }
    ASSERT_EQ(added, 1u) << "symbol " << slot.h.nameView() << ": only the one that added it";
    ASSERT_EQ(same[slot.currency][i], 1u) << "symbol " << slot.h.nameView() << ": its values";
  }
}

// The arrays come with the struct of the type that declares them: a parent's has no descriptors to read
TEST(EngineSymbolHierarchy, ArraysOfAnotherLevel) {
  const uint32_t maxDims[] = {3};
  SymbolStore listed(symInfo<ListedSym>(), 4, maxDims);
  std::vector<uint64_t> key(listed.slotSize() / 8);
  const auto name = std::make_unique<MainSymbol>(MainSymbol::of("VOD")); // nothing after it to read
  const SymbolId vod = listed.internRecord(name.get(), sizeof(MainSymbol), key.data());
  const auto &slot = *static_cast<const ListedSym *>(listed.slot(vod));
  EXPECT_EQ(slot.venues().size(), 0u);
  EXPECT_EQ(slot.venues().capacity(), 3u);

  // From another table of the type: its arrays, compacted after its struct
  struct Sent {
    ListedSym symbol;
    VenueRef venues[2];
  } sent{};
  sent.symbol.h = MainSymbol::of("BP");
  sent.symbol.lotSize = 5;
  sent.symbol.dims[0] = {uint32_t(offsetof(Sent, venues)), 2, 2, sizeof(VenueRef)};
  sent.venues[0].venue = 7;
  sent.venues[1].venue = 8;
  ASSERT_TRUE(validRecord(1, symInfo<ListedSym>().dimsOffset, sizeof(ListedSym), &sent, sizeof(sent)));
  const SymbolId bp = listed.internRecord(&sent, sizeof(ListedSym), key.data());
  const auto &copy = *static_cast<const ListedSym *>(listed.slot(bp));
  ASSERT_EQ(copy.venues().size(), 2u);
  EXPECT_EQ(copy.venues()[1].venue, 8u);
}

// The levels of a table in shared memory; those of an older build are its type alone
TEST(EngineSymbolHierarchy, LevelsInSharedMemory) {
  nntest::TempDir dir("nnsym");
  SharedMemory shm("levels", dir.path());
  SymbolStore store(symInfo<OptionSym>(), 4, nullptr, &shm);
  ShmSegment segment = ShmSegment::open(store.segment()->path()); // as another process maps it
  EXPECT_EQ(segment.header().params[4], 3u);
  EXPECT_EQ(segment.header().params[5], 2u);
  EXPECT_EQ(sharedPrefix(segment, symInfo<StockSym>()), sizeof(StockSym));
  EXPECT_EQ(sharedPrefix(segment, symInfo<OptionSym>()), sizeof(OptionSym));
  EXPECT_EQ(sharedPrefix(segment, symInfo<FutureSym>()), sizeof(MainSymbol));
  EXPECT_EQ(sharedPrefix(segment, symInfo<TickerSym>()), 0u);

  // Written by hand: an older build, then levels that are not valid
  ShmSegment table = shm.create("symbols-by-hand", ShmKind::Symbols, 4096);
  ShmHeader &header = table.header();
  header.setRecord(symInfo<StockSym>(), nullptr);
  EXPECT_EQ(sharedPrefix(table, symInfo<OptionSym>()), sizeof(StockSym)) << "a parent of ours";
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u) << "its parents are not known";
  const std::vector<SymbolLevel> levels = symbolLevels(symInfo<StockSym>());
  std::memcpy(static_cast<std::byte *>(table.payload()) + 64, levels.data(), levels.size() * sizeof(SymbolLevel));
  header.params[3] = 64;
  header.params[4] = levels.size();
  header.params[5] = 1;
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), sizeof(MainSymbol));
  header.params[5] = 2;
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u) << "identity past the levels";
  header.params[5] = 1;
  header.params[4] = MaxSymbolLevels + 1;
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u);
  header.params[4] = levels.size();
  header.params[3] = 4096 - 16;
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u) << "past the payload";
  header.params[3] = 60;
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u) << "not aligned";
  header.params[3] = 64;
  header.type = FutureSym::SYM_ID;
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u) << "levels of another type";
  header.type = StockSym::SYM_ID;
  header.recordSize = sizeof(MainSymbol);
  EXPECT_EQ(sharedPrefix(table, symInfo<MainSymbol>()), 0u) << "levels of another size";
  // A parent larger than the record: the record has no more
  const SymbolLevel lying[] = {{typeIdOf("h.Small"), 1, 64}, {StockSym::SYM_ID, 1, 4096}, levels[1]};
  std::memcpy(static_cast<std::byte *>(table.payload()) + 64, lying, sizeof(lying));
  header.type = lying[0].type;
  header.recordSize = 64;
  header.params[4] = 3;
  header.params[5] = 2;
  EXPECT_EQ(sharedPrefix(table, symInfo<StockSym>()), 64u);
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
