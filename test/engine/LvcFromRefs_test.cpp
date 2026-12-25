// SymbolRef fields read from the LVC of another instance: an LVC with from gives its readers the IDs of the local
// tables, in the messages and in the identities of the symbols of its cells
#include "../TestPlatform.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/LvcNode.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;

namespace {

struct LStockSym {
  NN_SYM("lvcref.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(LStockSym, h, currency, lotSize)
};

/// Tells its symbols apart by their name and the stock they name
struct LOptionSym {
  NN_SYM("lvcref.Option", 1)
  MainSymbol h;
  LStockSym::Ref underlying;
  int64_t strike;
  NN_FIELDS(LOptionSym, h, underlying, strike)

  uint64_t hash() const { return h.hash() ^ underlying.value; }
  bool operator==(const LOptionSym &other) const { return h == other.h && underlying == other.underlying; }
};

/// A tree: a desk is told apart by its name and its parent, in its own table
struct LDeskSym {
  NN_SYM("lvcref.Desk", 1)
  MainSymbol h;
  SymbolRef<LDeskSym> parent;
  NN_FIELDS(LDeskSym, h, parent)

  uint64_t hash() const { return h.hash() ^ parent.value; }
  bool operator==(const LDeskSym &other) const { return h == other.h && parent == other.parent; }
};

/// md has no table of them
struct LVenueSym {
  NN_SYM("lvcref.Venue", 1)
  MainSymbol h;
  NN_FIELDS(LVenueSym, h)
};

/// Assets: md may have tables of two types derived from them. A swap tells its symbols apart with more than an asset.
struct LAssetSym {
  NN_SYM("lvcref.Asset", 1)
  MainSymbol h;
  NN_FIELDS(LAssetSym, h)
};
struct LBondSym {
  NN_SYM("lvcref.Bond", 1)
  LAssetSym h;
  int64_t coupon;
  NN_FIELDS(LBondSym, h, coupon)
};
struct LFutureSym {
  NN_SYM("lvcref.Future", 1)
  LAssetSym h;
  int64_t expiry;
  NN_FIELDS(LFutureSym, h, expiry)
};
struct LSwapSym {
  NN_SYM("lvcref.Swap", 1)
  LAssetSym h;
  int64_t tenor;
  NN_FIELDS(LSwapSym, h, tenor)

  uint64_t hash() const { return h.h.hash() ^ uint64_t(tenor); }
  bool operator==(const LSwapSym &other) const { return h.h == other.h.h && tenor == other.tenor; }
};

struct LQuoteMsg {
  NN_MSG("lvcref.Quote", 1)
  int64_t price;
  LStockSym::Ref stock;
  LOptionSym::Ref option;
  LDeskSym::Ref desk;
  LStockSym::Ref hedges[2];
  LVenueSym::Ref venue;
  SymbolRef<MainSymbol> book; // md's tables of stocks, options... are of types derived from it: its own table is used
  NN_FIELDS(LQuoteMsg, price, stock, option, desk, hedges, venue, book)
};

/// Version 2, which md doesn't know: converted, then given the local IDs, those that upgrade() wrote too
struct LQuoteV2Msg {
  NN_MSG("lvcref.Quote", 2)
  int64_t price;
  LStockSym::Ref stock;
  LOptionSym::Ref option;
  LDeskSym::Ref desk;
  LStockSym::Ref hedges[2];
  LVenueSym::Ref venue;
  SymbolRef<MainSymbol> book;
  LStockSym::Ref quoted;
  LStockSym::Ref added; // that upgrade() doesn't set
  NN_FIELDS(LQuoteV2Msg, price, stock, option, desk, hedges, venue, book, quoted, added)

  void upgrade(uint32_t) { quoted = stock; }
};

struct LLeg {
  LStockSym::Ref stock;
  int64_t qty;
  NN_FIELDS(LLeg, stock, qty)
};

struct LBasketMsg {
  NN_VMSG("lvcref.Basket", 1, (LLeg, legs))
  uint64_t id;
  LDeskSym::Ref desk;
  NN_FIELDS(LBasketMsg, id, desk)
};

/// The element of version 2: one more field
struct LLegV2 {
  LStockSym::Ref stock;
  int64_t qty;
  LStockSym::Ref hedge;
  NN_FIELDS(LLegV2, stock, qty, hedge)
};

struct LBasketV2Msg {
  NN_VMSG("lvcref.Basket", 2, (LLegV2, legs))
  uint64_t id;
  LDeskSym::Ref desk;
  int64_t upgraded;
  NN_FIELDS(LBasketV2Msg, id, desk, upgraded)

  void upgrade(uint32_t from) { upgraded = from; }
};

struct LRiskMsg {
  NN_MSG("lvcref.Risk", 1)
  LAssetSym::Ref asset;
  int64_t delta;
  SymbolRef<MainSymbol> book; // md's tables of stocks, options... are of types derived from it: its own table is used
  NN_FIELDS(LRiskMsg, asset, delta, book)
};

// Publishes in the instance md
class RefFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    quotes = registerMsg<LQuoteMsg, MainSymbol>("Quotes");
    baskets = registerMsg<LBasketMsg, MainSymbol>("Baskets", {4});
    risks = registerMsg<LRiskMsg, MainSymbol>("Risks");
    optionQuotes = registerMsg<LQuoteMsg, LOptionSym>("OptionQuotes");
    deskQuotes = registerMsg<LQuoteMsg, LDeskSym>("DeskQuotes");
  }
  Publisher quotes, baskets, risks, optionQuotes, deskQuotes;
};

class RefReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    quotes = engine().addLvcSubscriber<MainSymbol>(this, "Quotes");
    baskets = engine().addLvcSubscriber<MainSymbol>(this, "Baskets");
  }
  LvcSubscriber quotes, baskets;
};

class RiskReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { risks = engine().addLvcSubscriber<MainSymbol>(this, "Risks"); }
  LvcSubscriber risks;
};

// Reads cells whose symbols name others
class KeyReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    options = engine().addLvcSubscriber<LOptionSym>(this, "OptionQuotes");
    desks = engine().addLvcSubscriber<LDeskSym>(this, "DeskQuotes");
  }
  LvcSubscriber options, desks;
};

void addTypes(Registry &r) {
  r.addSymbol<LStockSym>();
  r.addSymbol<LOptionSym>();
  r.addSymbol<LDeskSym>();
  r.addSymbol<LVenueSym>();
  r.addSymbol<LBondSym>();
  r.addSymbol<LFutureSym>();
  r.addSymbol<LSwapSym>();
  r.addMessage<LBasketMsg>();
  r.addMessage<LRiskMsg>();
  r.addNode("RefFeedNode", nodeFactory<RefFeedNode>());
  r.addNode("RefReaderNode", nodeFactory<RefReaderNode>());
  r.addNode("RiskReaderNode", nodeFactory<RiskReaderNode>());
  r.addNode("KeyReaderNode", nodeFactory<KeyReaderNode>());
}

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    addTypes(r);
    r.addMessage<LQuoteMsg>();
    return r;
  }();
  return registry;
}

/// Knows the versions 2, which md doesn't
Registry &newerRegistry() {
  static Registry registry = [] {
    Registry r;
    addTypes(r);
    r.addMessage<LQuoteMsg>();
    r.addMessage<LQuoteV2Msg>();
    r.addMessage<LBasketV2Msg>();
    return r;
  }();
  return registry;
}

class ShmDir {
public:
  ShmDir() : _dir("nnlvcref"), _path(_dir.path()) {}
  const std::string &path() const { return _path; }

private:
  nntest::TempDir _dir;
  std::string _path;
};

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

std::string tables(const std::string &more = "") {
  return R"(
symbols:
  - { type: main, capacity: 16 }
  - { type: lvcref.Stock, capacity: 16 }
  - { type: lvcref.Option, capacity: 16 }
  - { type: lvcref.Desk, capacity: 16 }
)" + more;
}

/// The instance md, with its LVCs in shared memory
std::unique_ptr<Engine> startMd(const std::string &dir, const std::string &moreTables = "") {
  auto engine = std::make_unique<Engine>(registry());
  engine->setInstance("md");
  engine->configure(parseYaml("shm: { dir: " + dir + " }\n" + tables(moreTables) + R"(
nodes:
  - { name: feed, type: RefFeedNode }
  - { name: prices, type: LVC, params: { symbols: main, messages: [Quotes, Baskets, Risks], shm: true } }
  - { name: options, type: LVC, params: { symbols: lvcref.Option, messages: [OptionQuotes], shm: true } }
  - { name: desks, type: LVC, params: { symbols: lvcref.Desk, messages: [DeskQuotes], shm: true } }
)",
                              "md.yaml"));
  engine->start();
  return engine;
}

std::string readerConfig(const std::string &dir,
                         const std::string &node = "RefReaderNode",
                         const std::string &moreTables = "  - { type: lvcref.Venue, capacity: 4 }\n") {
  return tables(moreTables) + "nodes:\n  - { name: reader, type: " + node + R"( }
  - { name: prices, type: LVC, params: { symbols: main, from: { instance: md, node: prices, dir: )" +
         dir + R"( } } }
)";
}

LStockSym stock(const char *name) {
  LStockSym s{};
  s.h = MainSymbol::of(name);
  return s;
}
LOptionSym option(const char *name, SymbolId underlying) {
  LOptionSym o{};
  o.h = MainSymbol::of(name);
  o.underlying = underlying;
  return o;
}
LDeskSym desk(const char *name, SymbolId parent = UndefinedSymbol) {
  LDeskSym d{};
  d.h = MainSymbol::of(name);
  d.parent = parent;
  return d;
}

/// The symbols of md and of the reader, with other IDs
struct Ids {
  SymbolId aapl, msft, c100, us, main;
};

/// md: stocks AAPL 0, MSFT 1; option C100 of AAPL 0; desks eq 0, us 1 (in eq); main AAPL 0
Ids mdSymbols(Engine &md) {
  SymbolTable<LStockSym> stocks = md.getSymbolTable<LStockSym>();
  SymbolTable<LDeskSym> desks = md.getSymbolTable<LDeskSym>();
  Ids ids{};
  ids.aapl = stocks.getIndex(stock("AAPL"));
  ids.msft = stocks.getIndex(stock("MSFT"));
  ids.c100 = md.getSymbolTable<LOptionSym>().getIndex(option("C100", ids.aapl));
  ids.us = desks.getIndex(desk("us", desks.getIndex(desk("eq"))));
  ids.main = md.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("AAPL"));
  return ids;
}

/// The reader: stocks IBM 0, MSFT 1, AAPL 2; options P90 of IBM 0, C100 of AAPL 1; desks fx 0, eq 1, us 2; main
/// IBM 0, AAPL 1
Ids readerSymbols(Engine &engine) {
  SymbolTable<LStockSym> stocks = engine.getSymbolTable<LStockSym>();
  SymbolTable<LOptionSym> options = engine.getSymbolTable<LOptionSym>();
  SymbolTable<LDeskSym> desks = engine.getSymbolTable<LDeskSym>();
  SymbolTable<MainSymbol> main = engine.getSymbolTable<MainSymbol>();
  Ids ids{};
  options.getIndex(option("P90", stocks.getIndex(stock("IBM"))));
  ids.msft = stocks.getIndex(stock("MSFT"));
  ids.aapl = stocks.getIndex(stock("AAPL"));
  ids.c100 = options.getIndex(option("C100", ids.aapl));
  desks.getIndex(desk("fx"));
  ids.us = desks.getIndex(desk("us", desks.getIndex(desk("eq"))));
  main.getIndex(MainSymbol::of("IBM"));
  ids.main = main.getIndex(MainSymbol::of("AAPL"));
  return ids;
}

LQuoteMsg quote(int64_t price, SymbolId stock, SymbolId option, SymbolId desk, SymbolId hedge, SymbolId venue = 0) {
  LQuoteMsg msg{};
  msg.price = price;
  msg.stock = stock;
  msg.option = option;
  msg.desk = desk;
  msg.hedges[0] = hedge;
  msg.venue = venue;
  return msg;
}

} // namespace

TEST(LvcFromRefs, Fields) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const Ids local = readerSymbols(engine);
  ASSERT_NE(remote.aapl, local.aapl);
  ASSERT_NE(remote.c100, local.c100);
  ASSERT_NE(remote.us, local.us);
  engine.start();
  auto &reader = *dynamic_cast<RefReaderNode *>(engine.findNode("reader"));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));

  LQuoteMsg first = quote(70, remote.aapl, remote.c100, remote.us, remote.msft);
  first.hedges[1] = remote.aapl;
  EXPECT_EQ(feed.quotes.publish(remote.main, first), PublishResult::Ok);
  LQuoteMsg msg{};
  EXPECT_EQ(reader.quotes.get(local.main, msg), 1u);
  EXPECT_EQ(msg.price, 70);
  EXPECT_EQ(msg.stock, LStockSym::Ref(local.aapl));
  EXPECT_EQ(msg.option, LOptionSym::Ref(local.c100)) << "found by its name and its stock, with the local ID";
  EXPECT_EQ(msg.desk, LDeskSym::Ref(local.us)) << "found by its name and its parent, in the same table";
  EXPECT_EQ(msg.hedges[0], LStockSym::Ref(local.msft));
  EXPECT_EQ(msg.hedges[1], LStockSym::Ref(local.aapl));
  EXPECT_EQ(msg.venue, LVenueSym::Ref()) << "md has no table of venues";
  // A buffer that ends after the stock: the fields after it are not there
  uint64_t start[3] = {0, 0, 42};
  EXPECT_EQ(reader.quotes.read(local.main, start, 16), 1u);
  EXPECT_EQ(start[1], local.aapl);
  EXPECT_EQ(start[2], 42u);

  // A stock that the local table doesn't have: UndefinedSymbol, until it has it
  SymbolTable<LStockSym> mdStocks = md->getSymbolTable<LStockSym>();
  const SymbolId tsla = mdStocks.getIndex(stock("TSLA"));
  EXPECT_EQ(feed.quotes.publish(remote.main, quote(71, tsla, UndefinedSymbol, UndefinedSymbol, tsla)),
            PublishResult::Ok);
  EXPECT_EQ(reader.quotes.get(local.main, msg), 2u);
  EXPECT_EQ(msg.price, 71);
  EXPECT_EQ(msg.stock, LStockSym::Ref());
  EXPECT_EQ(msg.hedges[0], LStockSym::Ref());
  EXPECT_EQ(msg.hedges[1], LStockSym::Ref()) << "UndefinedSymbol stays";
  EXPECT_EQ(reader.quotes.get(local.main, msg), 2u) << "again: the local table hasn't grown";
  EXPECT_EQ(msg.stock, LStockSym::Ref());
  SymbolTable<LStockSym> stocks = engine.getSymbolTable<LStockSym>();
  stocks.getIndex(stock("GOOG")); // grows, without TSLA
  EXPECT_EQ(reader.quotes.get(local.main, msg), 2u);
  EXPECT_EQ(msg.stock, LStockSym::Ref());
  const SymbolId localTsla = stocks.getIndex(stock("TSLA"));
  EXPECT_EQ(reader.quotes.get(local.main, msg), 2u);
  EXPECT_EQ(msg.stock, LStockSym::Ref(localTsla));
  EXPECT_EQ(msg.hedges[0], LStockSym::Ref(localTsla));

  // An option of a stock that the local table doesn't have yet: found once both are there
  const SymbolId nvda = mdStocks.getIndex(stock("NVDA"));
  const SymbolId c50 = md->getSymbolTable<LOptionSym>().getIndex(option("C50", nvda));
  EXPECT_EQ(feed.quotes.publish(remote.main, quote(72, nvda, c50, UndefinedSymbol, UndefinedSymbol)),
            PublishResult::Ok);
  EXPECT_EQ(reader.quotes.get(local.main, msg), 3u);
  EXPECT_EQ(msg.option, LOptionSym::Ref());
  const SymbolId localNvda = stocks.getIndex(stock("NVDA"));
  EXPECT_EQ(reader.quotes.get(local.main, msg), 3u);
  EXPECT_EQ(msg.stock, LStockSym::Ref(localNvda));
  EXPECT_EQ(msg.option, LOptionSym::Ref()) << "the local table of options doesn't have it yet";
  const SymbolId localC50 = engine.getSymbolTable<LOptionSym>().getIndex(option("C50", localNvda));
  EXPECT_EQ(reader.quotes.get(local.main, msg), 3u);
  EXPECT_EQ(msg.option, LOptionSym::Ref(localC50));

  // An option of the same name, of another stock, is another symbol
  EXPECT_EQ(
      feed.quotes.publish(remote.main, quote(73, UndefinedSymbol,
                                             md->getSymbolTable<LOptionSym>().getIndex(option("C100", remote.msft)),
                                             UndefinedSymbol, UndefinedSymbol)),
      PublishResult::Ok);
  EXPECT_EQ(reader.quotes.get(local.main, msg), 4u);
  EXPECT_EQ(msg.option, LOptionSym::Ref());

  // IDs that aren't those of md's tables
  EXPECT_EQ(feed.quotes.publish(remote.main, quote(74, 15, 1000, SymbolId(1) << 40, 14)), PublishResult::Ok);
  EXPECT_EQ(reader.quotes.get(local.main, msg), 5u);
  EXPECT_EQ(msg.stock, LStockSym::Ref());
  EXPECT_EQ(msg.option, LOptionSym::Ref());
  EXPECT_EQ(msg.desk, LDeskSym::Ref());
  EXPECT_EQ(msg.hedges[0], LStockSym::Ref());
  engine.stop();
}

TEST(LvcFromRefs, CycleCache) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const Ids local = readerSymbols(engine);
  engine.start();
  LvcCycleCache quotes(std::move(dynamic_cast<RefReaderNode *>(engine.findNode("reader"))->quotes));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));
  const SymbolId tsla = md->getSymbolTable<LStockSym>().getIndex(stock("TSLA"));
  EXPECT_EQ(feed.quotes.publish(remote.main, quote(70, remote.aapl, remote.c100, remote.us, tsla)), PublishResult::Ok);
  {
    auto cycle = quotes.begin();
    const LQuoteMsg &msg = cycle.get<LQuoteMsg>(local.main);
    EXPECT_EQ(msg.stock, LStockSym::Ref(local.aapl));
    EXPECT_EQ(msg.option, LOptionSym::Ref(local.c100));
    EXPECT_EQ(msg.desk, LDeskSym::Ref(local.us));
    EXPECT_EQ(msg.hedges[0], LStockSym::Ref());
    EXPECT_TRUE(cycle.changed(local.main));
  }
  {
    auto cycle = quotes.begin();
    EXPECT_EQ(cycle.get<LQuoteMsg>(local.main).hedges[0], LStockSym::Ref());
    EXPECT_FALSE(cycle.changed(local.main));
  }
  // The local table gets TSLA: the same message, with it, is a change
  const SymbolId localTsla = engine.getSymbolTable<LStockSym>().getIndex(stock("TSLA"));
  {
    auto cycle = quotes.begin();
    const LQuoteMsg &msg = cycle.get<LQuoteMsg>(local.main);
    EXPECT_EQ(msg.hedges[0], LStockSym::Ref(localTsla));
    EXPECT_EQ(msg.stock, LStockSym::Ref(local.aapl));
    EXPECT_EQ(cycle.version(local.main), 1u);
    EXPECT_TRUE(cycle.changed(local.main));
  }
  {
    auto cycle = quotes.begin();
    EXPECT_EQ(cycle.get<LQuoteMsg>(local.main).hedges[0], LStockSym::Ref(localTsla));
    EXPECT_FALSE(cycle.changed(local.main));
  }
  const uint64_t copies = quotes.copies();
  {
    auto cycle = quotes.begin();
    EXPECT_FALSE(cycle.changed(local.main));
  }
  EXPECT_EQ(quotes.copies(), copies) << "found: not read again";
  EXPECT_EQ(feed.quotes.publish(remote.main, quote(71, remote.msft, UndefinedSymbol, UndefinedSymbol, remote.aapl)),
            PublishResult::Ok);
  {
    auto cycle = quotes.begin();
    const LQuoteMsg &msg = cycle.get<LQuoteMsg>(local.main);
    EXPECT_EQ(msg.price, 71);
    EXPECT_EQ(msg.stock, LStockSym::Ref(local.msft));
    EXPECT_EQ(msg.hedges[0], LStockSym::Ref(local.aapl));
    EXPECT_TRUE(cycle.changed(local.main));
  }
  engine.stop();
}

TEST(LvcFromRefs, Arrays) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const Ids local = readerSymbols(engine);
  engine.start();
  auto &reader = *dynamic_cast<RefReaderNode *>(engine.findNode("reader"));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));
  MsgBuffer<LBasketMsg> basket(4);
  basket->id = 9;
  basket->desk = remote.us;
  *basket->legs().push() = {LStockSym::Ref(remote.msft), 5};
  *basket->legs().push() = {LStockSym::Ref(remote.aapl), -5};
  *basket->legs().push() = {LStockSym::Ref(), 1};
  EXPECT_EQ(feed.baskets.publish(remote.main, *basket), PublishResult::Ok);

  std::vector<uint64_t> buffer((reader.baskets.valueSize() + 7) / 8);
  EXPECT_EQ(reader.baskets.read(local.main, buffer.data(), reader.baskets.valueSize()), 1u);
  const auto &read = *reinterpret_cast<const LBasketMsg *>(buffer.data());
  EXPECT_EQ(read.id, 9u);
  EXPECT_EQ(read.desk, LDeskSym::Ref(local.us));
  ASSERT_EQ(read.legs().size(), 3u);
  EXPECT_EQ(read.legs()[0].stock, LStockSym::Ref(local.msft));
  EXPECT_EQ(read.legs()[0].qty, 5);
  EXPECT_EQ(read.legs()[1].stock, LStockSym::Ref(local.aapl));
  EXPECT_EQ(read.legs()[2].stock, LStockSym::Ref());

  // A buffer for the struct only: its fields get the local IDs, the arrays are not there
  std::vector<uint64_t> fixed(sizeof(LBasketMsg) / 8);
  EXPECT_EQ(reader.baskets.read(local.main, fixed.data(), sizeof(LBasketMsg)), 1u);
  EXPECT_EQ(reinterpret_cast<const LBasketMsg *>(fixed.data())->desk, LDeskSym::Ref(local.us));
  // One that ends in the middle of the legs
  std::vector<uint64_t> cut(sizeof(LBasketMsg) / 8 + 2);
  EXPECT_EQ(reader.baskets.read(local.main, cut.data(), uint32_t(cut.size() * 8)), 1u);
  EXPECT_EQ(reinterpret_cast<const LBasketMsg *>(cut.data())->desk, LDeskSym::Ref(local.us));
  engine.stop();
}

TEST(LvcFromRefs, NewerVersionHere) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  Engine engine(newerRegistry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const Ids local = readerSymbols(engine);
  engine.start();
  auto &reader = *dynamic_cast<RefReaderNode *>(engine.findNode("reader"));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));
  EXPECT_EQ(feed.quotes.publish(remote.main, quote(70, remote.aapl, remote.c100, remote.us, remote.msft)),
            PublishResult::Ok);
  LQuoteV2Msg msg{};
  EXPECT_EQ(reader.quotes.get(local.main, msg), 1u);
  EXPECT_EQ(msg.price, 70);
  EXPECT_EQ(msg.stock, LStockSym::Ref(local.aapl));
  EXPECT_EQ(msg.option, LOptionSym::Ref(local.c100));
  EXPECT_EQ(msg.hedges[0], LStockSym::Ref(local.msft));
  EXPECT_EQ(msg.quoted, LStockSym::Ref(local.aapl)) << "upgrade() copied our ID, translated before";
  // md's AAPL is 0, ours 2: a field that md's version doesn't have keeps the 0 of the conversion
  EXPECT_EQ(msg.added, LStockSym::Ref(SymbolId(0)));

  MsgBuffer<LBasketMsg> basket(4);
  basket->desk = remote.us;
  *basket->legs().push() = {LStockSym::Ref(remote.aapl), 5};
  *basket->legs().push() = {LStockSym::Ref(remote.msft), 6};
  *basket->legs().push() = {LStockSym::Ref(remote.aapl), 7}; // after MSFT, whose IDs are the same in both
  EXPECT_EQ(feed.baskets.publish(remote.main, *basket), PublishResult::Ok);
  std::vector<uint64_t> buffer((reader.baskets.valueSize() + 7) / 8);
  EXPECT_EQ(reader.baskets.read(local.main, buffer.data(), reader.baskets.valueSize()), 1u);
  const auto &read = *reinterpret_cast<const LBasketV2Msg *>(buffer.data());
  EXPECT_EQ(read.upgraded, 1);
  EXPECT_EQ(read.desk, LDeskSym::Ref(local.us));
  ASSERT_EQ(read.legs().size(), 3u);
  EXPECT_EQ(read.legs()[0].stock, LStockSym::Ref(local.aapl));
  EXPECT_EQ(read.legs()[1].stock, LStockSym::Ref(local.msft));
  EXPECT_EQ(read.legs()[1].qty, 6);
  EXPECT_EQ(read.legs()[2].stock, LStockSym::Ref(local.aapl));
  EXPECT_EQ(read.legs()[0].hedge, LStockSym::Ref(SymbolId(0))) << "a field of the element that md's doesn't have";
  // Cut to the struct: converted, then its fields
  std::vector<uint64_t> fixed((sizeof(LBasketV2Msg) + 7) / 8);
  reader.baskets.read(local.main, fixed.data(), sizeof(LBasketV2Msg));
  EXPECT_EQ(reinterpret_cast<const LBasketV2Msg *>(fixed.data())->desk, LDeskSym::Ref(local.us));
  // Cut after the first leg: md's record is translated before it is converted and cut
  const uint32_t cut = uint32_t((sizeof(LBasketV2Msg) + 7) / 8 * 8 + sizeof(LLegV2));
  std::vector<uint64_t> part((cut + 7) / 8);
  reader.baskets.read(local.main, part.data(), cut);
  EXPECT_EQ(reinterpret_cast<const LBasketV2Msg *>(part.data())->legs()[0].stock, LStockSym::Ref(local.aapl));
  engine.stop();
}

// The cells of md's LVCs of options and desks: a reader gives a local symbol, whose identity names other symbols
TEST(LvcFromRefs, SymbolsThatNameSymbols) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  Engine engine(registry());
  engine.configure(parseYaml(tables("  - { type: lvcref.Venue, capacity: 4 }\n") + R"(nodes:
  - { name: reader, type: KeyReaderNode }
  - name: options
    type: LVC
    params: { symbols: lvcref.Option, messages: [OptionQuotes], from: { instance: md, node: options, dir: )" +
                                 dir.path() + R"( } }
  - name: desks
    type: LVC
    params: { symbols: lvcref.Desk, messages: [DeskQuotes], from: { instance: md, node: desks, dir: )" +
                                 dir.path() + R"( } }
)",
                             "test.yaml"));
  const Ids local = readerSymbols(engine);
  SymbolTable<LStockSym> stocks = engine.getSymbolTable<LStockSym>();
  SymbolTable<LOptionSym> options = engine.getSymbolTable<LOptionSym>();
  const SymbolId p90 = options.getIndex(option("P90", stocks.getIndex(stock("IBM"))));
  const SymbolId c100msft = options.getIndex(option("C100", local.msft));
  engine.start();
  auto &reader = *dynamic_cast<KeyReaderNode *>(engine.findNode("reader"));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));

  LQuoteMsg c100 = quote(5, remote.aapl, remote.c100, remote.us, UndefinedSymbol);
  c100.book = remote.main;
  EXPECT_EQ(feed.optionQuotes.publish(remote.c100, c100), PublishResult::Ok);
  LQuoteMsg msg{};
  EXPECT_EQ(reader.options.get(local.c100, msg), 1u) << "C100 of AAPL";
  EXPECT_EQ(msg.price, 5);
  EXPECT_EQ(msg.option, LOptionSym::Ref(local.c100));
  EXPECT_EQ(msg.book, SymbolRef<MainSymbol>(local.main)) << "in md's main table, listed after its tables of options";
  LvcReadStatus status;
  EXPECT_EQ(reader.options.get(c100msft, msg, &status), 0u) << "C100 of MSFT: md doesn't have it";
  EXPECT_EQ(status, LvcReadStatus::Unset);
  EXPECT_EQ(reader.options.get(p90, msg, &status), 0u) << "P90 of IBM: md doesn't have IBM";
  // md gets IBM, then P90 of IBM
  const SymbolId ibm = md->getSymbolTable<LStockSym>().getIndex(stock("IBM"));
  EXPECT_EQ(reader.options.get(p90, msg, &status), 0u);
  const SymbolId mdP90 = md->getSymbolTable<LOptionSym>().getIndex(option("P90", ibm));
  EXPECT_EQ(feed.optionQuotes.publish(mdP90, quote(6, ibm, mdP90, UndefinedSymbol, UndefinedSymbol)),
            PublishResult::Ok);
  EXPECT_EQ(reader.options.get(p90, msg, &status), 1u);
  EXPECT_EQ(status, LvcReadStatus::Ok);
  EXPECT_EQ(msg.price, 6);
  EXPECT_EQ(msg.option, LOptionSym::Ref(p90));
  EXPECT_EQ(msg.stock, LStockSym::Ref(stocks.getIndex(stock("IBM"))));

  // Desks: us is found by its parent eq, in the same table
  EXPECT_EQ(feed.deskQuotes.publish(remote.us, quote(7, UndefinedSymbol, UndefinedSymbol, remote.us, UndefinedSymbol)),
            PublishResult::Ok);
  EXPECT_EQ(reader.desks.get(local.us, msg), 1u);
  EXPECT_EQ(msg.price, 7);
  EXPECT_EQ(msg.desk, LDeskSym::Ref(local.us));
  SymbolTable<LDeskSym> desks = engine.getSymbolTable<LDeskSym>();
  const SymbolId usOfFx = desks.getIndex(desk("us", desks.getIndex(desk("fx"))));
  EXPECT_EQ(reader.desks.get(usOfFx, msg, &status), 0u) << "us of fx: md doesn't have it";
  // Three levels, md adding them in another order than ours
  const SymbolId ny = desks.getIndex(desk("ny", local.us));
  EXPECT_EQ(reader.desks.get(ny, msg, &status), 0u);
  SymbolTable<LDeskSym> mdDesks = md->getSymbolTable<LDeskSym>();
  const SymbolId mdNy = mdDesks.getIndex(desk("ny", remote.us));
  EXPECT_EQ(feed.deskQuotes.publish(mdNy, quote(8, UndefinedSymbol, UndefinedSymbol, mdNy, UndefinedSymbol)),
            PublishResult::Ok);
  EXPECT_EQ(reader.desks.get(ny, msg, &status), 1u);
  EXPECT_EQ(msg.price, 8);
  EXPECT_EQ(msg.desk, LDeskSym::Ref(ny));
  engine.stop();
}

// Readers on another thread while both instances add symbols
TEST(LvcFromRefs, Threads) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path()), "test.yaml"));
  const Ids local = readerSymbols(engine);
  engine.start();
  auto &reader = *dynamic_cast<RefReaderNode *>(engine.findNode("reader"));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));
  constexpr int Stocks = 8;
  std::atomic<bool> stop{false};
  std::atomic<int> found{0};
  std::thread thread([&] {
    LQuoteMsg msg{};
    std::vector<bool> seen(16);
    while (!stop.load(std::memory_order_relaxed)) {
      if (reader.quotes.get(local.main, msg) != 0 && msg.stock != LStockSym::Ref() && !seen[msg.stock.value]) {
        seen[msg.stock.value] = true;
        found.fetch_add(1, std::memory_order_relaxed);
      }
    }
  });
  SymbolTable<LStockSym> mdStocks = md->getSymbolTable<LStockSym>();
  SymbolTable<LStockSym> stocks = engine.getSymbolTable<LStockSym>();
  const std::string names[Stocks] = {"S0", "S1", "S2", "S3", "S4", "S5", "S6", "S7"};
  for (int i = 0; i < Stocks; ++i) {
    const SymbolId id = mdStocks.getIndex(stock(names[i].c_str()));
    EXPECT_EQ(feed.quotes.publish(remote.main, quote(i, id, UndefinedSymbol, UndefinedSymbol, UndefinedSymbol)),
              PublishResult::Ok);
    std::this_thread::sleep_for(1ms);
    stocks.getIndex(stock(names[i].c_str()));
    EXPECT_TRUE(waitFor([&] { return found.load() == i + 1; })) << i;
  }
  stop = true;
  thread.join();
  engine.stop();
}

TEST(LvcFromRefs, Errors) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const auto startError = [&](const std::string &config) {
    return errorOf([&] {
      Engine engine(registry());
      engine.configure(parseYaml(config, "test.yaml"));
      engine.start();
    });
  };
  // No local table of the type of a field
  std::string error = startError(readerConfig(dir.path(), "RefReaderNode", ""));
  EXPECT_NE(error.find("node prices, preStartReceive: the SymbolRef fields of message Quotes of lvc prices of instance "
                       "md name symbols of type lvcref.Venue, and this engine has no table of them"),
            std::string::npos)
      << error;
  // md has no table of assets: the reads give UndefinedSymbol
  const std::string swaps = "  - { type: lvcref.Swap, capacity: 4 }\n";
  const std::string bonds = "  - { type: lvcref.Bond, capacity: 4 }\n";
  EXPECT_EQ(startError(readerConfig(dir.path(), "RiskReaderNode", bonds)), "no error");
  md.reset();
  // md has two: which one doesn't tell
  md = startMd(dir.path(), bonds + "  - { type: lvcref.Future, capacity: 4 }\n");
  error = startError(readerConfig(dir.path(), "RiskReaderNode", bonds));
  EXPECT_NE(error.find("the SymbolRef fields of message Risks of lvc prices of instance md name symbols of type "
                       "lvcref.Asset, and instance md has two tables of types derived from it, lvcref.Bond and "
                       "lvcref.Future"),
            std::string::npos)
      << error;
  md.reset();
  // A local table that tells its symbols apart with more than md's
  md = startMd(dir.path(), bonds);
  error = startError(readerConfig(dir.path(), "RiskReaderNode", swaps));
  EXPECT_NE(error.find("the SymbolRef fields of message Risks of lvc prices of instance md name symbols of type "
                       "lvcref.Bond in instance md, which the local table lvcref.Swap can't read: no level of its "
                       "hierarchy with the same identity"),
            std::string::npos)
      << error;
  // An identity that names symbols of a type without a local table: the keys of desks are fine, those of options need
  // stocks
  error = startError(R"(
symbols:
  - { type: lvcref.Option, capacity: 16 }
  - { type: lvcref.Desk, capacity: 16 }
nodes:
  - name: options
    type: LVC
    params: { symbols: lvcref.Option, messages: [OptionQuotes], from: { instance: md, node: options, dir: )" +
                     dir.path() + R"( } }
  - name: desks
    type: LVC
    params: { symbols: lvcref.Desk, messages: [DeskQuotes], from: { instance: md, node: desks, dir: )" +
                     dir.path() + R"( } }
  - { name: reader, type: KeyReaderNode }
)");
  EXPECT_NE(error.find("the SymbolRef fields of the identity of lvcref.Option name symbols of type lvcref.Stock, and "
                       "this engine has no table of them"),
            std::string::npos)
      << error;
}

// Risks name assets of md's table of bonds: the reader's table of bonds finds them
TEST(LvcFromRefs, TableOfADerivedType) {
  ShmDir dir;
  const std::string bonds = "  - { type: lvcref.Bond, capacity: 4 }\n";
  std::unique_ptr<Engine> md = startMd(dir.path(), bonds);
  SymbolTable<LBondSym> mdBonds = md->getSymbolTable<LBondSym>();
  LBondSym bond{};
  bond.h.h = MainSymbol::of("UST10");
  const SymbolId remote = mdBonds.getIndex(bond);
  Engine engine(registry());
  engine.configure(parseYaml(readerConfig(dir.path(), "RiskReaderNode", bonds), "test.yaml"));
  SymbolTable<LBondSym> bonds2 = engine.getSymbolTable<LBondSym>();
  LBondSym other{};
  other.h.h = MainSymbol::of("UST2");
  bonds2.getIndex(other);
  const SymbolId local = bonds2.getIndex(bond);
  engine.start();
  auto &reader = *dynamic_cast<RiskReaderNode *>(engine.findNode("reader"));
  LRiskMsg risk{};
  risk.asset = remote;
  risk.delta = 3;
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));
  SymbolTable<MainSymbol> mdMain = md->getSymbolTable<MainSymbol>();
  mdMain.getIndex(MainSymbol::of("UST2"));
  const SymbolId main = mdMain.getIndex(MainSymbol::of("UST10"));
  risk.book = main;
  EXPECT_EQ(feed.risks.publish(main, risk), PublishResult::Ok);
  const SymbolId localMain = engine.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("UST10"));
  ASSERT_NE(main, localMain);
  LRiskMsg read{};
  EXPECT_EQ(reader.risks.get(localMain, read), 1u);
  EXPECT_EQ(read.delta, 3);
  EXPECT_EQ(read.asset, LAssetSym::Ref(local));
  EXPECT_EQ(read.book, SymbolRef<MainSymbol>(localMain)) << "in md's main table";
  engine.stop();
}

// Identities whose SymbolRef fields loop (IDs set by hand to symbols added later): never found, and no endless search
TEST(LvcFromRefs, Loops) {
  ShmDir dir;
  std::unique_ptr<Engine> md = startMd(dir.path());
  const Ids remote = mdSymbols(*md);
  SymbolTable<LDeskSym> mdDesks = md->getSymbolTable<LDeskSym>();
  const SymbolId self = mdDesks.getIndex(desk("self", mdDesks.size())); // its own parent
  const SymbolId a = mdDesks.getIndex(desk("a", mdDesks.size() + 1));   // b's parent, and b is a's
  const SymbolId b = mdDesks.getIndex(desk("b", a));
  Engine engine(registry());
  engine.configure(parseYaml(tables("  - { type: lvcref.Venue, capacity: 4 }\n") + R"(nodes:
  - { name: reader, type: RefReaderNode }
  - { name: keys, type: KeyReaderNode }
  - name: prices
    type: LVC
    params: { symbols: main, messages: [Quotes, Baskets], from: { instance: md, node: prices, dir: )" +
                                 dir.path() + R"( } }
  - name: desks
    type: LVC
    params: { symbols: lvcref.Desk, messages: [DeskQuotes], from: { instance: md, node: desks, dir: )" +
                                 dir.path() + R"( } }
  - name: options
    type: LVC
    params: { symbols: lvcref.Option, messages: [OptionQuotes], from: { instance: md, node: options, dir: )" +
                                 dir.path() + R"( } }
)",
                             "test.yaml"));
  const Ids local = readerSymbols(engine);
  SymbolTable<LDeskSym> desks = engine.getSymbolTable<LDeskSym>();
  const SymbolId localSelf = desks.getIndex(desk("self", desks.size()));
  engine.start();
  auto &reader = *dynamic_cast<RefReaderNode *>(engine.findNode("reader"));
  auto &keys = *dynamic_cast<KeyReaderNode *>(engine.findNode("keys"));
  auto &feed = *dynamic_cast<RefFeedNode *>(md->findNode("feed"));
  for (const SymbolId loop : {self, a, b}) {
    EXPECT_EQ(feed.quotes.publish(remote.main, quote(70, remote.aapl, UndefinedSymbol, loop, UndefinedSymbol)),
              PublishResult::Ok);
    LQuoteMsg msg{};
    EXPECT_NE(reader.quotes.get(local.main, msg), 0u);
    EXPECT_EQ(msg.desk, LDeskSym::Ref()) << loop;
    EXPECT_EQ(msg.stock, LStockSym::Ref(local.aapl));
  }
  LQuoteMsg msg{};
  LvcReadStatus status;
  EXPECT_EQ(keys.desks.get(localSelf, msg, &status), 0u) << "a local desk that is its own parent";
  EXPECT_EQ(status, LvcReadStatus::Unset);
  engine.stop();
}
