#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>

#include <cstring>

using namespace native::engine;

namespace test_syms {

#define TEST_SYM_TYPES(X)                                                                                              \
  X(Venue, "venue")                                                                                                    \
  X(Stock, "equity.Stock")                                                                                             \
  X(Collide, "test.Collide")
NN_SYM_TYPES(TestSym, 100, TEST_SYM_TYPES)

struct VenueSym {
  NN_SYM(TestSym::Venue, 1)
  char name[16];

  uint64_t hash() const { return hashText(name); }
  bool operator==(const VenueSym &other) const { return std::strncmp(name, other.name, sizeof(name)) == 0; }
};

struct VenueV2Sym {
  NN_SYM(TestSym::Venue, 2)
  char name[16];
  uint32_t mic; // new in version 2
  uint32_t _pad0;

  uint64_t hash() const { return hashText(name); }
  bool operator==(const VenueV2Sym &other) const { return std::strncmp(name, other.name, sizeof(name)) == 0; }
};

struct Listing {
  uint64_t venue; // SymbolId of a VenueSym
  uint32_t lotSize;
  uint32_t _pad0;
};
struct Session {
  uint32_t open;
  uint32_t close;
};
struct Alias {
  char text[8];
};

struct StockSym {
  NN_VSYM(TestSym::Stock, 1, (Listing, listings), (Session, sessions), (Alias, aliases))
  char name[16];
  uint32_t currency;
  uint32_t _pad0;

  uint64_t hash() const { return hashText(name); }
  bool operator==(const StockSym &other) const { return std::strncmp(name, other.name, sizeof(name)) == 0; }
};

/// All symbols have the same hash: operator== tells them apart
struct CollideSym {
  NN_SYM(TestSym::Collide, 1)
  uint64_t key;

  uint64_t hash() const { return 7; }
  bool operator==(const CollideSym &) const = default;
};

} // namespace test_syms

using namespace test_syms;

static_assert(IsSymbol<VenueSym> && IsSymbol<StockSym>);
static_assert(StockSym::SYM_ID == 101 && StockSym::SYM_DIMS == 3 && StockSym::SYM_TYPE == "equity.Stock");
static_assert(!IsSymbol<int>);

TEST(EngineSymbol, GetIndex) {
  Registry registry;
  registry.addSymbol<VenueSym>();
  Engine engine(registry);
  engine.addSymbolTable("venue", 3);
  SymbolTable<VenueSym> venues = engine.getSymbolTable<VenueSym>();

  const SymbolId bloomberg = venues.getIndex(VenueSym{.name = "bloomberg"});
  const SymbolId lseg = venues.getIndex(VenueSym{.name = "lseg"});
  EXPECT_EQ(bloomberg, 0u);
  EXPECT_EQ(lseg, 1u);
  EXPECT_EQ(venues.getIndex(VenueSym{.name = "bloomberg"}), bloomberg) << "the first ID, every time";
  EXPECT_EQ(venues.size(), 2u);
  EXPECT_STREQ(venues.at(lseg).name, "lseg");
  EXPECT_EQ(venues.find(VenueSym{.name = "nyse"}), UndefinedSymbol);
  EXPECT_EQ(venues.get(5), nullptr);

  EXPECT_EQ(venues.getIndex(VenueSym{.name = "nyse"}), 2u);
  EXPECT_EQ(venues.getIndex(VenueSym{.name = "cboe"}), UndefinedSymbol) << "full";
  EXPECT_EQ(venues.getIndex(VenueSym{.name = "nyse"}), 2u) << "still found when full";
}

TEST(EngineSymbol, SameHash) {
  Registry registry;
  registry.addSymbol<CollideSym>();
  Engine engine(registry);
  engine.addSymbolTable("test.Collide", 100);
  SymbolTable<CollideSym> table = engine.getSymbolTable<CollideSym>();
  for (uint64_t key = 0; key < 100; ++key) {
    EXPECT_EQ(table.getIndex(CollideSym{.key = key}), key);
  }
  for (uint64_t key = 0; key < 100; ++key) {
    EXPECT_EQ(table.find(CollideSym{.key = key}), key);
  }
}

TEST(EngineSymbol, Arrays) {
  Registry registry;
  registry.addSymbol<StockSym>();
  Engine engine(registry);
  const uint32_t maxDims[] = {100, 20, 40};
  SymbolStore &store = engine.addSymbolTable("equity.Stock", 10, maxDims);
  EXPECT_EQ(store.slotSize(), requiredSize(symInfo<StockSym>(), maxDims));
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();

  const SymbolId aapl = stocks.getIndex(StockSym{.name = "AAPL", .currency = 840});
  StockSym &stock = stocks.at(aapl);
  EXPECT_EQ(stock.currency, 840u);
  EXPECT_EQ(stock.listings().capacity(), 100u);
  EXPECT_EQ(stock.sessions().capacity(), 20u);
  EXPECT_EQ(stock.aliases().capacity(), 40u);
  for (int i = 0; i < 100; ++i) {
    stock.listings().push()->lotSize = i;
  }
  EXPECT_EQ(stock.listings().push(), nullptr) << "full";
  std::strcpy(stock.aliases().push()->text, "apple");

  // The next symbol doesn't overlap the arrays of the first
  const SymbolId msft = stocks.getIndex(StockSym{.name = "MSFT"});
  stocks.at(msft).listings().push()->lotSize = 1000;
  EXPECT_EQ(stock.listings()[99].lotSize, 99u);
  EXPECT_STREQ(stock.aliases()[0].text, "apple");
  EXPECT_EQ(stocks.getIndex(StockSym{.name = "AAPL"}), aapl);
  EXPECT_EQ(stocks.at(aapl).listings().size(), 100u) << "getIndex doesn't change an existing symbol";
}

TEST(EngineSymbol, Versions) {
  Registry registry;
  registry.addSymbol<VenueSym>();
  registry.addSymbol<VenueV2Sym>();
  Engine engine(registry);
  engine.addSymbolTable("venue", 4);

  SymbolTable<VenueSym> v1 = engine.getSymbolTable<VenueSym>(); // older code reads the newer table
  SymbolTable<VenueV2Sym> v2 = engine.getSymbolTable<VenueV2Sym>();
  EXPECT_EQ(engine.findSymbolStore(VenueSym::SYM_ID)->info().version, 2u) << "the table has the newest version";

  const SymbolId lseg = v1.getIndex(VenueSym{.name = "lseg"});
  EXPECT_EQ(v2.at(lseg).mic, 0u) << "a field the old version doesn't have is 0";
  const SymbolId xnys = v2.getIndex(VenueV2Sym{.name = "nyse", .mic = 1234});
  EXPECT_EQ(v1.find(VenueSym{.name = "nyse"}), xnys);
  EXPECT_STREQ(v1.at(xnys).name, "nyse");
  EXPECT_EQ(v2.at(xnys).mic, 1234u);

  Registry onlyV1;
  onlyV1.addSymbol<VenueSym>();
  Engine old(onlyV1);
  old.addSymbolTable("venue", 4);
  EXPECT_THROW(old.getSymbolTable<VenueV2Sym>(), std::logic_error) << "newer than the table";
}

namespace test_syms {
// Another list that starts at the same ID: "other" gets the ID of "venue"
#define CLASHING_SYM_TYPES(X) X(Other, "other")
NN_SYM_TYPES(ClashingSym, 100, CLASHING_SYM_TYPES)
struct OtherSym {
  NN_SYM(ClashingSym::Other, 1)
  uint64_t key;
  uint64_t hash() const { return key; }
  bool operator==(const OtherSym &) const = default;
};
} // namespace test_syms

TEST(EngineSymbol, Errors) {
  Registry registry;
  registry.addSymbol<VenueSym>();
  registry.addSymbol<StockSym>();
  Engine engine(registry);
  EXPECT_THROW(engine.getSymbolTable<VenueSym>(), std::logic_error) << "not activated";
  EXPECT_THROW(engine.addSymbolTable("nasdaq", 1), std::invalid_argument) << "unknown type";
  const uint32_t two[] = {1, 2};
  EXPECT_THROW(engine.addSymbolTable("equity.Stock", 1, two), std::invalid_argument) << "3 arrays";
  engine.addSymbolTable("venue", 1);
  EXPECT_THROW(engine.addSymbolTable("venue", 1), std::invalid_argument) << "twice";

  Registry clashing;
  clashing.addSymbol<VenueSym>();
  clashing.addSymbol<OtherSym>();
  ASSERT_EQ(clashing.errors().size(), 1u);
  EXPECT_THROW(Engine{clashing}, std::invalid_argument);
}

NN_REGISTER_SYMBOL(test_syms::VenueSym)
NN_REGISTER_SYMBOL(test_syms::VenueSym) // twice is fine

TEST(EngineSymbol, RegisterBeforeMain) {
  const RecordInfo *venue = Registry::instance().symbol("venue");
  ASSERT_NE(venue, nullptr);
  EXPECT_EQ(venue->id, VenueSym::SYM_ID);
  EXPECT_EQ(Registry::instance().symbol(VenueSym::SYM_ID), venue);
  EXPECT_TRUE(Registry::instance().errors().empty());
}
