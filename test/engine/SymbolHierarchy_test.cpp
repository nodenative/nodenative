#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>

#include <stdexcept>
#include <string>

using namespace native::engine;

namespace hier_syms {

#define HIER_SYM_TYPES(X)                                                                                              \
  X(Stock, "h.Stock")                                                                                                  \
  X(Option, "h.Option")                                                                                                \
  X(Future, "h.Future")                                                                                                \
  X(Listed, "h.Listed")                                                                                                \
  X(Ticker, "h.Ticker")
NN_SYM_TYPES(HierSym, 200, HIER_SYM_TYPES)

/// Adds attributes to MainSymbol, and its identity: the name
struct StockSym {
  NN_SYM(HierSym::Stock, 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

struct StockV2Sym {
  NN_SYM(HierSym::Stock, 2)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  double tickSize; // new in version 2
};

/// A third level
struct OptionSym {
  NN_SYM(HierSym::Option, 1)
  StockSym h;
  int64_t strike;
};

struct FutureSym {
  NN_SYM(HierSym::Future, 1)
  MainSymbol h;
  uint64_t expiry;
};

struct VenueRef {
  uint64_t venue;
};

/// Arrays declared after the parent
struct ListedSym {
  MainSymbol h;
  NN_VSYM(HierSym::Listed, 1, (VenueRef, venues))
  uint32_t lotSize;
  uint32_t _pad0;
};

/// Tells its symbols apart with more than the name
struct TickerSym {
  NN_SYM(HierSym::Ticker, 1)
  MainSymbol h;
  uint32_t exchange;
  uint32_t _pad0;

  uint64_t hash() const { return h.hash() ^ exchange; }
  bool operator==(const TickerSym &other) const { return h == other.h && exchange == other.exchange; }
};

/// MainSymbol in a version 2, and a Stock on it: the fields after h move
struct MainV2Symbol {
  NN_SYM(EngineSym::Main, 2)
  char name[64];
  uint64_t extra;
  uint64_t hash() const { return hashText(name); }
  bool operator==(const MainV2Symbol &) const = default;
};
struct StockOnMainV2Sym {
  NN_SYM(HierSym::Stock, 3)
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
static_assert(MainSymbol::SYM_ID == 1 && MainSymbol::SYM_TYPE == "main" && sizeof(MainSymbol) == 64);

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
  options.at(id).strike = 150;
  options.at(id).h.lotSize = 100;
  EXPECT_EQ(stocks.find(StockSym{.h = MainSymbol::of("AAPL 150C")}), id);
  EXPECT_EQ(options.getIndex(OptionSym{.h = {.h = MainSymbol::of("AAPL 150C")}}), id) << "the same name";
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
