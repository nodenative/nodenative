// Symbol ID fields from another instance in shared memory: the ShmSubscriber writes the IDs of its own tables, in the
// messages and in the symbols that name other symbols
#include "../TestPlatform.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/ShmSubscriberNode.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;

namespace {

struct RStockSym {
  NN_SYM("shmref.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(RStockSym, h, currency, lotSize)
};

/// Tells its symbols apart by their name and the stock they name
struct ROptionSym {
  NN_SYM("shmref.Option", 1)
  MainSymbol h;
  RStockSym::Id underlying;
  int64_t strike;
  NN_FIELDS(ROptionSym, h, underlying, strike)

  uint64_t hash() const { return h.hash() ^ underlying.id; }
  bool operator==(const ROptionSym &other) const { return h == other.h && underlying == other.underlying; }
};

/// The table of options: an option names a stock to hedge with, which a fill sets
struct RWeeklySym {
  NN_SYM("shmref.Weekly", 1)
  ROptionSym h;
  RStockSym::Id hedge;
  NN_FIELDS(RWeeklySym, h, hedge)
};

/// The table of stocks: a stock names an option, which a fill sets
struct RListedSym {
  NN_SYM("shmref.Listed", 1)
  RStockSym h;
  ROptionSym::Id front;
  NN_FIELDS(RListedSym, h, front)
};

/// Another table of a type derived from stocks
struct RIndexSym {
  NN_SYM("shmref.Index", 1)
  RStockSym h;
  NN_FIELDS(RIndexSym, h)
};

/// Two levels: a link added by name gets its next one in a fill, later, so that links can name each other
struct RNodeSym {
  NN_SYM("shmref.Node", 1)
  MainSymbol h;
  NN_FIELDS(RNodeSym, h)
};
struct RLinkSym {
  NN_SYM("shmref.Link", 1)
  RNodeSym h;
  RNodeSym::Id next; // in the table of links: the only one of a type derived from RNodeSym
  NN_FIELDS(RLinkSym, h, next)
};

/// Symbols whose identities name each other's table: a left names a base, in the table of rights, which name a left
struct RBaseSym {
  NN_SYM("shmref.Base", 1)
  MainSymbol h;
  NN_FIELDS(RBaseSym, h)
};
struct RLeftSym {
  NN_SYM("shmref.Left", 1)
  MainSymbol h;
  RBaseSym::Id right;
  NN_FIELDS(RLeftSym, h, right)

  uint64_t hash() const { return h.hash() ^ right.id; }
  bool operator==(const RLeftSym &other) const { return h == other.h && right == other.right; }
};
struct RRightSym {
  NN_SYM("shmref.Right", 1)
  RBaseSym h;
  RLeftSym::Id left;
  NN_FIELDS(RRightSym, h, left)

  uint64_t hash() const { return h.h.hash() ^ left.id; }
  bool operator==(const RRightSym &other) const { return h.h == other.h.h && left == other.left; }
};

struct RLeg {
  RStockSym::Id stock;
  int64_t qty;
  NN_FIELDS(RLeg, stock, qty)
};

struct RGroupSym {
  NN_SYM("shmref.Group", 1)
  MainSymbol h;
  NN_FIELDS(RGroupSym, h)
};
struct RPart {
  RGroupSym::Id group; // in the table of bundles
  NN_FIELDS(RPart, group)
};

/// Its arrays name stocks, and other bundles
struct RBundleSym {
  RGroupSym h;
  NN_VSYM("shmref.Bundle", 1, (RLeg, legs), (RPart, parts))
  NN_FIELDS(RBundleSym, h)
};

struct RFillMsg {
  NN_MSG("shmref.Fill", 1)
  uint64_t qty;
  RStockSym::Id stock;
  ROptionSym::Id option;
  RStockSym::Id legs[2];
  NN_FIELDS(RFillMsg, qty, stock, option, legs)
};

struct RBasketMsg {
  NN_VMSG("shmref.Basket", 1, (RLeg, legs))
  uint64_t id;
  NN_FIELDS(RBasketMsg, id)
};

struct RHopMsg {
  NN_MSG("shmref.Hop", 1)
  RNodeSym::Id at;
  NN_FIELDS(RHopMsg, at)
};

struct RPairMsg {
  NN_MSG("shmref.Pair", 1)
  RLeftSym::Id left;
  RRightSym::Id right;
  RBundleSym::Id bundle;
  NN_FIELDS(RPairMsg, left, right, bundle)
};

/// Version 1 in the instance, 2 in the subscriber, whose tables have the instance's IDs: converted all the same. Its
/// struct grows.
struct RSizedMsg {
  NN_MSG("shmref.Sized", 1)
  RStockSym::Id stock;
  int64_t qty;
  NN_FIELDS(RSizedMsg, stock, qty)
};
struct RSizedV2Msg {
  NN_MSG("shmref.Sized", 2)
  RStockSym::Id stock;
  int64_t qty;
  int64_t lots;
  NN_FIELDS(RSizedV2Msg, stock, qty, lots)

  void upgrade(uint32_t) { lots = qty / 100; }
};
/// Only its elements grow
struct RSizedLeg {
  RStockSym::Id stock;
  int64_t qty;
  NN_FIELDS(RSizedLeg, stock, qty)
};
struct RSizedLegV2 {
  RStockSym::Id stock;
  int64_t qty;
  int64_t lots;
  NN_FIELDS(RSizedLegV2, stock, qty, lots)
};
struct RLegsMsg {
  NN_VMSG("shmref.Legs", 1, (RSizedLeg, legs))
  uint64_t id;
  NN_FIELDS(RLegsMsg, id)
};
struct RLegsV2Msg {
  NN_VMSG("shmref.Legs", 2, (RSizedLegV2, legs))
  uint64_t id;
  NN_FIELDS(RLegsV2Msg, id)

  void upgrade(uint32_t) {
    for (RSizedLegV2 &leg : legs()) {
      leg.lots = leg.qty / 100;
    }
  }
};

class SizedFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    sized = registerMsg<RSizedMsg, RStockSym>("Sized");
    legs = registerMsg<RLegsMsg, RStockSym>("Legs", std::array<uint32_t, 1>{4});
  }
  Publisher sized, legs;
};

/// Writes the stock, the quantity and the lots of each
class SizedCollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<RSizedV2Msg, RStockSym, &SizedCollectNode::onSized>(*this, "Sized");
    engine().subscribeMsg<RLegsV2Msg, RStockSym, &SizedCollectNode::onLegs>(*this, "Legs");
  }
  std::string text(RStockSym::Id stock, int64_t qty, int64_t lots) {
    const RStockSym *found = engine().getSymbolTable<RStockSym>().get(stock.id);
    return std::string(found == nullptr ? "?" : found->h.nameView()) + "/" + std::to_string(stock.id) + " " +
           std::to_string(qty) + " " + std::to_string(lots);
  }
  void onSized(SymbolId, const RSizedV2Msg &msg) { add(text(msg.stock, msg.qty, msg.lots)); }
  void onLegs(SymbolId, const RLegsV2Msg &msg) {
    std::string all = "legs";
    for (const RSizedLegV2 &leg : msg.legs()) {
      all += " " + text(leg.stock, leg.qty, leg.lots);
    }
    add(std::move(all));
  }
  void add(std::string text) {
    std::lock_guard lock(mutex);
    texts.push_back(std::move(text));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(mutex);
    return texts;
  }

  std::mutex mutex;
  std::vector<std::string> texts;
};

/// Publishes Fills and Baskets on stocks, and Hops without symbol, from the test's thread (instance md)
class RefFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    fills = registerMsg<RFillMsg, RListedSym>("Fills");
    baskets = registerMsg<RBasketMsg, RListedSym>("Baskets", std::array<uint32_t, 1>{4});
    hops = registerMsg<RHopMsg, NoSymbol>("Hops");
    pairs = registerMsg<RPairMsg, NoSymbol>("Pairs");
  }
  Publisher fills, baskets, hops, pairs;
};

/// Writes what it receives with the names of the symbols, as its tables have them
class RefCollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<RFillMsg, RStockSym, &RefCollectNode::onFill>(*this, "Fills");
    engine().subscribeMsg<RBasketMsg, RStockSym, &RefCollectNode::onBasket>(*this, "Baskets");
    engine().subscribeMsg<RHopMsg, NoSymbol, &RefCollectNode::onHop>(*this, "Hops");
    engine().subscribeMsg<RPairMsg, NoSymbol, &RefCollectNode::onPair>(*this, "Pairs");
  }
  std::string stock(SymbolId id) {
    const RStockSym *found = engine().getSymbolTable<RStockSym>().get(id);
    return found == nullptr ? "?" : std::string(found->h.nameView());
  }
  std::string stock(RStockSym::Id ref) { return ref.id == UndefinedSymbol ? "-" : stock(ref.id); }
  std::string option(ROptionSym::Id ref) {
    if (ref.id == UndefinedSymbol) {
      return "-";
    }
    const ROptionSym *found = engine().getSymbolTable<ROptionSym>().get(ref.id);
    return found == nullptr ? "?" : std::string(found->h.nameView()) + "/" + stock(found->underlying);
  }
  void onFill(SymbolId symbol, const RFillMsg &msg) {
    add(stock(symbol) + ": " + std::to_string(msg.qty) + " " + stock(msg.stock) + " " + option(msg.option) + " " +
        stock(msg.legs[0]) + "," + stock(msg.legs[1]));
    std::lock_guard lock(mutex);
    lastFill = msg;
  }
  void onBasket(SymbolId symbol, const RBasketMsg &msg) {
    std::string text = stock(symbol) + ": basket " + std::to_string(msg.id);
    for (const RLeg &leg : msg.legs()) {
      text += " " + stock(leg.stock) + "x" + std::to_string(leg.qty);
    }
    add(text);
  }
  void onHop(SymbolId, const RHopMsg &msg) {
    std::lock_guard lock(mutex);
    hops.push_back(msg.at);
  }
  void onPair(SymbolId, const RPairMsg &msg) {
    std::lock_guard lock(mutex);
    pairs.push_back(msg);
  }
  std::vector<RPairMsg> pairsReceived() {
    std::lock_guard lock(mutex);
    return pairs;
  }
  void add(std::string text) {
    std::lock_guard lock(mutex);
    texts.push_back(std::move(text));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(mutex);
    return texts;
  }
  std::vector<RNodeSym::Id> hopsReceived() {
    std::lock_guard lock(mutex);
    return hops;
  }

  std::mutex mutex;
  std::vector<std::string> texts;
  std::vector<RNodeSym::Id> hops;
  std::vector<RPairMsg> pairs;
  RFillMsg lastFill{};
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<RListedSym>(); // and RStockSym
    r.addSymbol<RWeeklySym>(); // and ROptionSym
    r.addSymbol<RIndexSym>();
    r.addSymbol<RLinkSym>(); // and RNodeSym
    r.addSymbol<RLeftSym>();
    r.addSymbol<RRightSym>(); // and RBaseSym
    r.addSymbol<RBundleSym>();
    r.addMessage<RFillMsg>();
    r.addMessage<RBasketMsg>();
    r.addMessage<RHopMsg>();
    r.addMessage<RPairMsg>();
    r.addNode("RefFeedNode", nodeFactory<RefFeedNode>());
    r.addNode("RefCollectNode", nodeFactory<RefCollectNode>());
    return r;
  }();
  return registry;
}

/// Sized and Legs in version 1 for the instance, 2 for the subscriber
Registry &sizedRegistry(bool newer) {
  static Registry older = [] {
    Registry r;
    r.addSymbol<RStockSym>();
    r.addMessage<RSizedMsg>();
    r.addMessage<RLegsMsg>();
    r.addNode("SizedFeedNode", nodeFactory<SizedFeedNode>());
    return r;
  }();
  static Registry newest = [] {
    Registry r;
    r.addSymbol<RStockSym>();
    r.addMessage<RSizedV2Msg>();
    r.addMessage<RLegsV2Msg>();
    r.addNode("SizedCollectNode", nodeFactory<SizedCollectNode>());
    return r;
  }();
  return newer ? newest : older;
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

std::string errorOf(auto &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

constexpr uint64_t Links = 20000;

std::string tables(bool options = true, const std::string &more = "") {
  return "symbols: [{ type: shmref.Listed, capacity: 64 }, { type: shmref.Link, capacity: " +
         std::to_string(Links + 16) +
         " }, { type: shmref.Left, capacity: 8 }, { type: shmref.Right, capacity: 8 }, { type: shmref.Bundle, "
         "capacity: 8, maxDims: [4, 2] }" +
         (options ? ", { type: shmref.Weekly, capacity: 64 }" : "") + more + "]\n";
}

/// The instance md: a feed, and a Disruptor in shared memory. Its tables are there too.
std::unique_ptr<Engine> instance(const std::string &dir, const std::string &symbols = tables()) {
  auto engine = std::make_unique<Engine>(registry());
  engine->setInstance("md");
  engine->configure(parseYaml("shm: { dir: " + dir + " }\n" + symbols + R"(
nodes:
  - { name: feed, type: RefFeedNode }
  - { name: bus, type: Disruptor, params: { capacity: 64, messages: [Fills, Baskets, Hops, Pairs], shm: true } }
)",
                              "md.yaml"));
  engine->start();
  return engine;
}

/// The subscribing engine, not started. With otherFirst, its tables have another symbol first: its IDs differ.
std::unique_ptr<Engine> subscriber(const std::string &dir,
                                   const std::string &symbols = tables(),
                                   const std::string &params = ", symbols: shmref.Listed",
                                   bool otherFirst = true,
                                   Registry &with = registry(),
                                   const std::string &collector = "RefCollectNode") {
  auto engine = std::make_unique<Engine>(with);
  engine->configure(parseYaml(symbols + R"(
nodes:
  - name: in
    type: ShmSubscriber
    thread: in
    params: { instance: md, disruptor: bus, dir: )" +
                                  dir + params + R"( }
  - { name: collector, type: )" + collector +
                                  R"( }
)",
                              "test.yaml"));
  if (otherFirst) {
    engine->getSymbolTable<RListedSym>().getIndex(RListedSym{.h = {.h = MainSymbol::of("OTHER")}});
    engine->getSymbolTable<RLinkSym>().getIndex(RLinkSym{.h = {MainSymbol::of("OTHER")}});
    engine->getSymbolTable<RLeftSym>().getIndex(RLeftSym{.h = MainSymbol::of("OTHER")});
    engine->getSymbolTable<RRightSym>().getIndex(RRightSym{.h = {MainSymbol::of("OTHER")}});
    engine->getSymbolTable<RBundleSym>().getIndex(RBundleSym{.h = {MainSymbol::of("OTHER")}});
  }
  return engine;
}

ShmSubscriberNode &in(Engine &engine) { return *dynamic_cast<ShmSubscriberNode *>(engine.findNode("in")); }
RefFeedNode &feed(Engine &engine) { return *dynamic_cast<RefFeedNode *>(engine.findNode("feed")); }
RefCollectNode &collector(Engine &engine) { return *dynamic_cast<RefCollectNode *>(engine.findNode("collector")); }

SymbolId stock(Engine &engine, const char *name) {
  return engine.getSymbolTable<RListedSym>().getIndex(
      RListedSym{.h = {.h = MainSymbol::of(name), .currency = 840, .lotSize = 100}});
}

SymbolId option(Engine &engine, const char *name, SymbolId underlying) {
  return engine.getSymbolTable<ROptionSym>().getIndex(
      ROptionSym{.h = MainSymbol::of(name), .underlying = RStockSym::Id(underlying), .strike = 150});
}

std::string linkName(Engine &engine, RNodeSym::Id ref) {
  const RLinkSym *link = engine.getSymbolTable<RLinkSym>().get(ref.id);
  return link == nullptr ? "?" : std::string(link->h.h.nameView());
}

/// Publishes the fills and the basket of Translated on md
void publishFills(Engine &md) {
  const SymbolId aapl = stock(md, "AAPL"), msft = stock(md, "MSFT");
  const SymbolId call = option(md, "AAPL C150", aapl);
  const SymbolId put = option(md, "IBM P90", stock(md, "IBM")); // IBM: named by this option only
  RFillMsg fill{};
  fill.qty = 1;
  fill.stock = RStockSym::Id(msft);
  fill.option = ROptionSym::Id(call);
  fill.legs[0] = RStockSym::Id(aapl);
  EXPECT_EQ(feed(md).fills.publish(aapl, fill), PublishResult::Ok);
  fill.qty = 2;
  fill.stock = RStockSym::Id();
  fill.option = ROptionSym::Id(put);
  fill.legs[1] = RStockSym::Id(msft);
  EXPECT_EQ(feed(md).fills.publish(msft, fill), PublishResult::Ok);
  MsgBuffer<RBasketMsg> basket(4);
  basket->id = 7;
  *basket->legs().push() = {RStockSym::Id(msft), 10};
  *basket->legs().push() = {RStockSym::Id(), 20};
  *basket->legs().push() = {RStockSym::Id(aapl), 30};
  EXPECT_EQ(feed(md).baskets.publish(aapl, *basket), PublishResult::Ok);
}

const std::vector<std::string> Fills = {
    "AAPL: 1 MSFT AAPL C150/AAPL AAPL,-",
    "MSFT: 2 - IBM P90/IBM AAPL,MSFT",
    "AAPL: basket 7 MSFTx10 -x20 AAPLx30",
};

} // namespace

// The fields of the messages (in the struct, a fixed array, the elements of an array), and of the symbols they name,
// get the subscriber's IDs; again after the instance restarts with other IDs
TEST(ShmSymbolId, Translated) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->getSymbolTable<ROptionSym>().getIndex(ROptionSym{.h = MainSymbol::of("OTHER")});
  engine->start();
  publishFills(*md);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 3; }))
      << in(*engine).received() << ", dropped " << in(*engine).dropped();
  EXPECT_EQ(collector(*engine).received(), Fills);
  EXPECT_EQ(in(*engine).dropped(), 0u);
  EXPECT_EQ(in(*engine).translated(), 3u) << "copied: our IDs differ";
  SymbolTable<RStockSym> ours = engine->getSymbolTable<RStockSym>();
  const SymbolId msft = ours.find(RStockSym{.h = MainSymbol::of("MSFT")});
  {
    std::lock_guard lock(collector(*engine).mutex);
    EXPECT_EQ(collector(*engine).lastFill.legs[1].id, msft);
    EXPECT_NE(msft, md->getSymbolTable<RStockSym>().find(RStockSym{.h = MainSymbol::of("MSFT")}));
  }
  // The options are ours, with our stocks: their identity names them
  SymbolTable<ROptionSym> options = engine->getSymbolTable<ROptionSym>();
  const SymbolId ibm = ours.find(RStockSym{.h = MainSymbol::of("IBM")});
  ASSERT_NE(ibm, UndefinedSymbol);
  EXPECT_NE(options.find(ROptionSym{.h = MainSymbol::of("IBM P90"), .underlying = RStockSym::Id(ibm)}),
            UndefinedSymbol);
  EXPECT_EQ(options.size(), 3u);

  // Restarted, its symbols in another order: the same names
  md.reset();
  ASSERT_TRUE(waitFor([&] { return !in(*engine).attached(); }));
  md = instance(dir.path());
  stock(*md, "ZZZ");
  ASSERT_TRUE(waitFor([&] { return in(*engine).attached(); }));
  publishFills(*md);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 6; }))
      << in(*engine).received() << ", dropped " << in(*engine).dropped();
  std::vector<std::string> twice = Fills;
  twice.insert(twice.end(), Fills.begin(), Fills.end());
  EXPECT_EQ(collector(*engine).received(), twice);
  EXPECT_EQ(options.size(), 3u) << "the same options";
}

// Tables that only the subscriber fills get the instance's symbols in the order of their IDs: the same IDs. Its
// messages are published as they came, but those that name a symbol added meanwhile, with another ID here, or that
// the instance filled partly (each message checks whether it filled more).
TEST(ShmSymbolId, SameIds) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(), ", symbols: shmref.Listed", false);
  engine->start();
  // The options of publishFills() whole, with their hedge: option() adds them partly filled
  const SymbolId aapl = stock(*md, "AAPL");
  stock(*md, "MSFT");
  const SymbolId ibm = stock(*md, "IBM");
  SymbolTable<RWeeklySym> weekly = md->getSymbolTable<RWeeklySym>();
  weekly.getIndex(
      RWeeklySym{.h = {.h = MainSymbol::of("AAPL C150"), .underlying = RStockSym::Id(aapl), .strike = 150}});
  weekly.getIndex(RWeeklySym{.h = {.h = MainSymbol::of("IBM P90"), .underlying = RStockSym::Id(ibm), .strike = 150}});
  publishFills(*md);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 3; }))
      << in(*engine).received() << ", dropped " << in(*engine).dropped();
  EXPECT_EQ(collector(*engine).received(), Fills);
  EXPECT_EQ(in(*engine).translated(), 2u) << "the fills name symbols that it adds then, the basket none";
  const SymbolId msft = md->getSymbolTable<RStockSym>().find(RStockSym{.h = MainSymbol::of("MSFT")});
  {
    std::lock_guard lock(collector(*engine).mutex);
    EXPECT_EQ(collector(*engine).lastFill.legs[1].id, msft) << "the instance's ID, ours too";
  }
  publishFills(*md);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 6; }));
  EXPECT_EQ(in(*engine).translated(), 2u) << "the same symbols";

  // A symbol of the subscriber's own: the instance's next one has another ID here
  const SymbolId local = stock(*engine, "LOCAL"), added = stock(*md, "NEW");
  ASSERT_EQ(local, added);
  RFillMsg fill{};
  fill.qty = 3;
  fill.stock = RStockSym::Id(added);
  EXPECT_EQ(feed(*md).fills.publish(msft, fill), PublishResult::Ok);
  fill.qty = 4;
  fill.stock = RStockSym::Id(msft);
  EXPECT_EQ(feed(*md).fills.publish(msft, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 8; }))
      << in(*engine).received() << ", dropped " << in(*engine).dropped();
  const std::vector<std::string> texts = collector(*engine).received();
  EXPECT_EQ(std::vector<std::string>(texts.end() - 2, texts.end()),
            (std::vector<std::string>{"MSFT: 3 NEW - -,-", "MSFT: 4 MSFT - -,-"}));
  EXPECT_EQ(in(*engine).translated(), 3u);
}

// The same IDs, but a message of an older version: converted, its struct or its elements
TEST(ShmSymbolId, SameIdsOfAnOlderVersion) {
  nntest::TempDir dir("nnref");
  auto md = std::make_unique<Engine>(sizedRegistry(false));
  md->setInstance("md");
  md->configure(parseYaml("shm: { dir: " + dir.path() + R"( }
symbols: [{ type: shmref.Stock, capacity: 16 }]
nodes:
  - { name: feed, type: SizedFeedNode }
  - { name: bus, type: Disruptor, params: { capacity: 64, messages: [Sized, Legs], shm: true } }
)",
                          "md.yaml"));
  md->start();
  auto engine = std::make_unique<Engine>(sizedRegistry(true));
  engine->configure(parseYaml(R"(symbols: [{ type: shmref.Stock, capacity: 16 }]
nodes:
  - name: in
    type: ShmSubscriber
    thread: in
    params: { instance: md, disruptor: bus, symbols: shmref.Stock, dir: )" +
                                  dir.path() + R"( }
  - { name: collector, type: SizedCollectNode }
)",
                              "test.yaml"));
  engine->start();
  SizedFeedNode &feed = *dynamic_cast<SizedFeedNode *>(md->findNode("feed"));
  const SymbolId aapl = md->getSymbolTable<RStockSym>().getIndex(RStockSym{.h = MainSymbol::of("AAPL")});
  const SymbolId msft = md->getSymbolTable<RStockSym>().getIndex(RStockSym{.h = MainSymbol::of("MSFT")});
  // Twice: the symbols are added at the first, the second names only those
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(feed.sized.publish(aapl, RSizedMsg{.stock = RStockSym::Id(aapl), .qty = 500}), PublishResult::Ok);
    MsgBuffer<RLegsMsg> basket(4);
    *basket->legs().push() = {RStockSym::Id(aapl), 200};
    *basket->legs().push() = {RStockSym::Id(msft), 300};
    EXPECT_EQ(feed.legs.publish(msft, *basket), PublishResult::Ok);
  }
  ShmSubscriberNode &node = in(*engine);
  ASSERT_TRUE(waitFor([&] { return node.received() == 4; })) << node.received() << ", dropped " << node.dropped();
  auto &collected = *dynamic_cast<SizedCollectNode *>(engine->findNode("collector"));
  EXPECT_EQ(collected.received(), (std::vector<std::string>{"AAPL/0 500 5", "legs AAPL/0 200 2 MSFT/1 300 3",
                                                            "AAPL/0 500 5", "legs AAPL/0 200 2 MSFT/1 300 3"}));
  EXPECT_EQ(node.translated(), 4u);
}

// A link added by name, then filled with a SymbolIdOf: the next message that names it fills it here. With the same IDs
// too: a symbol not filled yet is not one whose messages pass as they came.
TEST(ShmSymbolId, SymbolFilledLater) {
  for (const bool otherFirst : {true, false}) {
    SCOPED_TRACE(otherFirst ? "other IDs" : "the same IDs");
    nntest::TempDir dir("nnref");
    std::unique_ptr<Engine> md = instance(dir.path());
    std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(), ", symbols: shmref.Listed", otherFirst);
    engine->start();
    SymbolTable<RLinkSym> theirs = md->getSymbolTable<RLinkSym>();
    const SymbolId a = md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of("A")});
    EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = RNodeSym::Id(a)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
    SymbolTable<RLinkSym> ours = engine->getSymbolTable<RLinkSym>();
    const RNodeSym::Id ourA = collector(*engine).hopsReceived().at(0);
    EXPECT_EQ(linkName(*engine, ourA), "A");
    EXPECT_FALSE(ours.filled(ourA.id));

    const SymbolId b = theirs.getIndex(RLinkSym{.h = {MainSymbol::of("B")}});
    theirs.getIndex(RLinkSym{.h = {MainSymbol::of("A")}, .next = RNodeSym::Id(b)});
    EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = RNodeSym::Id(a)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 2; }));
    EXPECT_EQ(collector(*engine).hopsReceived().at(1), ourA);
    EXPECT_TRUE(ours.filled(ourA.id));
    EXPECT_EQ(linkName(*engine, ours.at(ourA.id).next), "B");
    // Filled now: with the same IDs, its next message is published as it came
    const uint64_t translated = in(*engine).translated();
    EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = RNodeSym::Id(a)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 3; }));
    EXPECT_EQ(in(*engine).translated(), translated + (otherFirst ? 1 : 0));
  }
}

// Two links that name each other: each gets the other, since a field that names a symbol not added yet is filled after
TEST(ShmSymbolId, Cycle) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RLinkSym> links = md->getSymbolTable<RLinkSym>();
  const SymbolId a = md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of("A")});
  const SymbolId b = links.getIndex(RLinkSym{.h = {MainSymbol::of("B")}, .next = RNodeSym::Id(a)});
  links.getIndex(RLinkSym{.h = {MainSymbol::of("A")}, .next = RNodeSym::Id(b)});
  links.getIndex(RLinkSym{.h = {MainSymbol::of("C")}, .next = RNodeSym::Id(Links)}); // not there
  const SymbolId self = md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of("S")});
  links.getIndex(RLinkSym{.h = {MainSymbol::of("S")}, .next = RNodeSym::Id(self)});
  EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = RNodeSym::Id(a)}), PublishResult::Ok);
  EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = RNodeSym::Id(self)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 2; }));
  SymbolTable<RLinkSym> ours = engine->getSymbolTable<RLinkSym>();
  const RNodeSym::Id ourA = collector(*engine).hopsReceived().at(0);
  EXPECT_EQ(linkName(*engine, ourA), "A");
  const RNodeSym::Id ourB = ours.at(ourA.id).next;
  EXPECT_EQ(linkName(*engine, ourB), "B");
  EXPECT_EQ(ours.at(ourB.id).next, ourA);
  const SymbolId c = ours.find(RLinkSym{.h = {MainSymbol::of("C")}});
  ASSERT_NE(c, UndefinedSymbol);
  EXPECT_TRUE(ours.filled(c));
  EXPECT_EQ(ours.at(c).next.id, UndefinedSymbol) << "names a symbol md doesn't have";
  const RNodeSym::Id ourSelf = collector(*engine).hopsReceived().at(1);
  EXPECT_EQ(ours.at(ourSelf.id).next, ourSelf);
}

// An option's identity names a stock that md added after the stock that names the option: the stock is added first,
// then the option, then the stock gets its field
TEST(ShmSymbolId, IdentityNamesALaterSymbol) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RStockSym> stocks = md->getSymbolTable<RStockSym>();
  const SymbolId aapl = stocks.getIndex(RStockSym{.h = MainSymbol::of("AAPL"), .currency = 840});
  const SymbolId ibm = stocks.getIndex(RStockSym{.h = MainSymbol::of("IBM"), .currency = 840});
  const SymbolId put = option(*md, "IBM P90", ibm);
  md->getSymbolTable<RListedSym>().getIndex(
      RListedSym{.h = {.h = MainSymbol::of("AAPL"), .currency = 840}, .front = ROptionSym::Id(put)});
  EXPECT_EQ(feed(*md).fills.publish(aapl, RFillMsg{.qty = 1}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  EXPECT_EQ(collector(*engine).received(), (std::vector<std::string>{"AAPL: 1 - - -,-"}));
  SymbolTable<RListedSym> ours = engine->getSymbolTable<RListedSym>();
  const SymbolId ourAapl = ours.find(RListedSym{.h = {.h = MainSymbol::of("AAPL")}});
  ASSERT_NE(ourAapl, UndefinedSymbol);
  EXPECT_TRUE(ours.filled(ourAapl));
  EXPECT_EQ(collector(*engine).option(ours.at(ourAapl).front), "IBM P90/IBM");
  EXPECT_EQ(engine->getSymbolTable<ROptionSym>().size(), 1u);
}

// Long chains of links, each naming the one before, or the one after (set by a fill): read without recursion
TEST(ShmSymbolId, LongChains) {
  for (const bool forward : {false, true}) {
    SCOPED_TRACE(forward ? "each names the next" : "each names the one before");
    nntest::TempDir dir("nnref");
    std::unique_ptr<Engine> md = instance(dir.path());
    std::unique_ptr<Engine> engine = subscriber(dir.path());
    engine->start();
    SymbolTable<RLinkSym> links = md->getSymbolTable<RLinkSym>();
    const auto name = [](uint64_t i) { return "L" + std::to_string(i); };
    RNodeSym::Id previous = RNodeSym::Id(), first = previous;
    for (uint64_t i = 0; i < Links; ++i) {
      const SymbolId id = forward
                              ? md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of(name(i).c_str())})
                              : links.getIndex(RLinkSym{.h = {MainSymbol::of(name(i).c_str())}, .next = previous});
      previous = RNodeSym::Id(id);
      if (i == 0) {
        first = previous;
      }
    }
    for (uint64_t i = 0; forward && i < Links; ++i) {
      links.getIndex(RLinkSym{.h = {MainSymbol::of(name(i).c_str())},
                              .next = i + 1 < Links ? RNodeSym::Id(i + 1) : RNodeSym::Id()});
    }
    EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = forward ? first : previous}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }, 20000ms));
    SymbolTable<RLinkSym> ours = engine->getSymbolTable<RLinkSym>();
    RNodeSym::Id at = collector(*engine).hopsReceived().at(0);
    uint64_t count = 0;
    for (; at.id != UndefinedSymbol && count <= Links; ++count) {
      ASSERT_EQ(linkName(*engine, at), name(forward ? count : Links - 1 - count));
      at = ours.at(at.id).next;
    }
    EXPECT_EQ(count, Links);
  }
}

// A message that names a symbol md doesn't have, or one of a table md doesn't have, is dropped
TEST(ShmSymbolId, Dropped) {
  for (const bool otherFirst : {true, false}) {
    for (const bool options : {true, false}) {
      SCOPED_TRACE(std::string(options ? "md has options" : "md has no options") +
                   (otherFirst ? ", other IDs" : ", the same IDs"));
      nntest::TempDir dir("nnref");
      std::unique_ptr<Engine> md = instance(dir.path(), tables(options));
      std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(), ", symbols: shmref.Listed", otherFirst);
      engine->start();
      const SymbolId aapl = stock(*md, "AAPL");
      RFillMsg fill{};
      fill.qty = 1;
      fill.legs[1] = RStockSym::Id(50); // beyond the symbols of the table, within its capacity
      EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
      fill.qty = 2;
      fill.legs[1] = RStockSym::Id(1000); // beyond its capacity
      EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
      fill.qty = 3;
      fill.legs[1] = RStockSym::Id(aapl);
      fill.option = ROptionSym::Id(0); // an option md doesn't have, or a table
      EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
      fill.qty = 4;
      fill.option = ROptionSym::Id();
      EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
      ASSERT_TRUE(waitFor([&] { return in(*engine).received() + in(*engine).dropped() == 4; }))
          << in(*engine).received() << ", dropped " << in(*engine).dropped();
      EXPECT_EQ(collector(*engine).received(), std::vector<std::string>{"AAPL: 4 - - -,AAPL"});
      EXPECT_EQ(in(*engine).dropped(), 3u);
    }
  }
}

// unknownSymbols, of a subscriber whose tables don't have all the symbols of the instance: add (the default) adds them.
// ignore drops the messages that name one, by their symbol or by a symbol ID field (an option whose identity names one
// is one), and fail fails the engine at the first. A field of a symbol that names one is UndefinedSymbol.
TEST(ShmSymbolId, UnknownSymbols) {
  for (const char *mode : {"add", "ignore", "fail"}) {
    SCOPED_TRACE(mode);
    const bool add = mode == std::string_view("add");
    nntest::TempDir dir("nnref");
    std::unique_ptr<Engine> md = instance(dir.path());
    std::unique_ptr<Engine> engine =
        subscriber(dir.path(), tables(), std::string(", symbols: shmref.Listed, unknownSymbols: ") + mode);
    std::atomic<int> failures{0};
    engine->onFail([&] { failures.fetch_add(1); });
    const SymbolId ourCall = option(*engine, "AAPL C150", stock(*engine, "AAPL")); // not its hedge
    engine->start();
    const SymbolId aapl = stock(*md, "AAPL"), msft = stock(*md, "MSFT");
    const SymbolId call = option(*md, "AAPL C150", aapl);
    md->getSymbolTable<RWeeklySym>().getIndex(
        RWeeklySym{.h = md->getSymbolTable<RWeeklySym>().at(call).h, .hedge = RStockSym::Id(msft)});
    const SymbolId put = option(*md, "IBM P90", stock(*md, "IBM"));
    // Its hedge names a later stock: filled after it, but not when we don't have it
    md->getSymbolTable<RWeeklySym>().getIndex(
        RWeeklySym{.h = md->getSymbolTable<RWeeklySym>().at(put).h, .hedge = RStockSym::Id(stock(*md, "TSLA"))});
    const auto fill = [&](SymbolId symbol, uint64_t qty, SymbolId option, SymbolId leg) {
      EXPECT_EQ(feed(*md).fills.publish(symbol, RFillMsg{.qty = qty,
                                                         .option = ROptionSym::Id(option),
                                                         .legs = {RStockSym::Id(), RStockSym::Id(leg)}}),
                PublishResult::Ok);
    };
    fill(aapl, 1, call, UndefinedSymbol);
    fill(msft, 2, UndefinedSymbol, UndefinedSymbol);
    fill(aapl, 3, put, UndefinedSymbol);
    fill(aapl, 4, UndefinedSymbol, msft);
    fill(aapl, 5, UndefinedSymbol, aapl);
    fill(aapl, 6, put, UndefinedSymbol); // again: md filled it more since we read it, but we don't have it
    ShmSubscriberNode &node = in(*engine);
    ASSERT_TRUE(waitFor([&] { return node.received() + node.unknownSymbols() == 6; }))
        << node.received() << ", unknown " << node.unknownSymbols() << ", dropped " << node.dropped();
    // read(): the engine's thread fills the hedge while this one reads
    const std::string hedge = collector(*engine).stock(engine->getSymbolTable<RWeeklySym>().read(ourCall).hedge);
    if (add) {
      EXPECT_EQ(collector(*engine).received(), (std::vector<std::string>{
                                                   "AAPL: 1 - AAPL C150/AAPL -,-",
                                                   "MSFT: 2 - - -,-",
                                                   "AAPL: 3 - IBM P90/IBM -,-",
                                                   "AAPL: 4 - - -,MSFT",
                                                   "AAPL: 5 - - -,AAPL",
                                                   "AAPL: 6 - IBM P90/IBM -,-",
                                               }));
      EXPECT_EQ(hedge, "MSFT");
    } else {
      EXPECT_EQ(collector(*engine).received(), (std::vector<std::string>{
                                                   "AAPL: 1 - AAPL C150/AAPL -,-",
                                                   "AAPL: 5 - - -,AAPL",
                                               }));
      EXPECT_EQ(hedge, "-");
      EXPECT_EQ(engine->getSymbolTable<RStockSym>().size(), 2u) << "OTHER and AAPL";
      EXPECT_EQ(engine->getSymbolTable<ROptionSym>().size(), 1u);
    }
    EXPECT_EQ(node.unknownSymbols(), add ? 0u : 4u);
    EXPECT_EQ(node.dropped(), 0u) << "counted apart";
    if (mode == std::string_view("fail")) {
      EXPECT_EQ(failures.load(), 1) << "once";
      EXPECT_EQ(engine->failure(), "node in: message Fills of instance md names the symbol shmref.Listed MSFT, which "
                                   "our table doesn't have (unknownSymbols: fail)");
    } else {
      EXPECT_EQ(failures.load(), 0);
      EXPECT_EQ(engine->failure(), "");
    }
  }
}

// unknownSymbols: fail, at a symbol ID field of the message: the error names it, of its own table
TEST(ShmSymbolId, UnknownSymbolOfAField) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(), ", symbols: shmref.Listed, unknownSymbols: fail");
  stock(*engine, "AAPL");
  engine->start();
  const SymbolId aapl = stock(*md, "AAPL");
  const SymbolId put = option(*md, "IBM P90", stock(*md, "IBM"));
  EXPECT_EQ(feed(*md).fills.publish(aapl, RFillMsg{.qty = 1, .option = ROptionSym::Id(put)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).unknownSymbols() == 1 && !engine->failure().empty(); }))
      << "counted, then failed";
  EXPECT_EQ(engine->failure(), "node in: message Fills of instance md names the symbol shmref.Weekly IBM P90, which "
                               "our table doesn't have (unknownSymbols: fail)");
}

// Without symbols, the fields keep md's IDs
TEST(ShmSymbolId, WithoutSymbols) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(), "");
  engine->start();
  stock(*md, "AAPL");
  const SymbolId msft = stock(*md, "MSFT");
  RFillMsg fill{};
  fill.legs[1] = RStockSym::Id(msft);
  EXPECT_EQ(feed(*md).fills.publish(UndefinedSymbol, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  std::lock_guard lock(collector(*engine).mutex);
  EXPECT_EQ(collector(*engine).lastFill.legs[1].id, msft);
  EXPECT_EQ(engine->getSymbolTable<RStockSym>().size(), 1u) << "OTHER only";
}

// The tables of the fields: one here for each, one there
TEST(ShmSymbolId, StartErrors) {
  nntest::TempDir dir("nnref");
  {
    std::unique_ptr<Engine> md = instance(dir.path());
    std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(false));
    const std::string error = errorOf([&] { engine->start(); });
    EXPECT_TRUE(error.starts_with("node in, init: test.yaml:7:")) << error << ": at symbols";
    EXPECT_TRUE(error.ends_with(": ShmSubscriber in: the symbol ID fields of message Fills come from another instance "
                                "by the symbols they name, and symbol type shmref.Option is not activated"))
        << error;
  }
  std::unique_ptr<Engine> md = instance(dir.path(), tables(true, ", { type: shmref.Index, capacity: 4 }"));
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  EXPECT_EQ(errorOf([&] { engine->start(); }), "node in, init: the symbol ID fields of message Fills name symbols of "
                                               "type shmref.Stock, and instance md has two tables "
                                               "of types derived from it, shmref.Listed and shmref.Index");
  // unknownSymbols: add, ignore or fail, and only with symbols
  const auto at = [](const std::string &error, std::string_view message) {
    return error.starts_with("test.yaml:7:") && error.ends_with(message) ? testing::AssertionSuccess()
                                                                         : testing::AssertionFailure() << error;
  };
  EXPECT_TRUE(at(errorOf([&] { subscriber(dir.path(), tables(), ", symbols: shmref.Listed, unknownSymbols: maybe"); }),
                 ": unknownSymbols: add (the default), ignore or fail"));
  EXPECT_TRUE(at(errorOf([&] { subscriber(dir.path(), tables(), ", unknownSymbols: ignore"); }),
                 ": unknownSymbols needs symbols: without, the IDs of the instance's symbols go as they are"));
  EXPECT_EQ(errorOf([&] { subscriber(dir.path(), tables(), ", unknownSymbols: add"); }), "no error");
}

// An option added with its identity, which names a stock, then filled with another stock that md added after it: the
// fill keeps the identity of our option
TEST(ShmSymbolId, IdentityThenFill) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  const SymbolId ibm = stock(*md, "IBM");
  const SymbolId weekly = option(*md, "IBM W1", ibm);
  const SymbolId msft = stock(*md, "MSFT");
  md->getSymbolTable<RWeeklySym>().getIndex(
      RWeeklySym{.h = {.h = MainSymbol::of("IBM W1"), .underlying = RStockSym::Id(ibm), .strike = 150},
                 .hedge = RStockSym::Id(msft)});
  EXPECT_EQ(feed(*md).fills.publish(ibm, RFillMsg{.qty = 1, .option = ROptionSym::Id(weekly)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  EXPECT_EQ(collector(*engine).received(), (std::vector<std::string>{"IBM: 1 - IBM W1/IBM -,-"}));
  SymbolTable<RWeeklySym> ours = engine->getSymbolTable<RWeeklySym>();
  ASSERT_EQ(ours.size(), 1u);
  EXPECT_TRUE(ours.filled(0));
  EXPECT_EQ(collector(*engine).stock(ours.at(0).hedge), "MSFT");
  EXPECT_EQ(collector(*engine).stock(ours.at(0).h.underlying), "IBM");
}

// Lefts and rights name each other in their identities, a right the left before it: each is added after the symbols
// its identity names, and before the later ones
TEST(ShmSymbolId, IdentitiesInTurn) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RLeftSym> lefts = md->getSymbolTable<RLeftSym>();
  SymbolTable<RRightSym> rights = md->getSymbolTable<RRightSym>();
  const SymbolId l0 = lefts.getIndex(RLeftSym{.h = MainSymbol::of("L0")});
  const SymbolId r0 = rights.getIndex(RRightSym{.h = {MainSymbol::of("R0")}, .left = RLeftSym::Id(l0)});
  const SymbolId l1 = lefts.getIndex(RLeftSym{.h = MainSymbol::of("L1"), .right = RBaseSym::Id(r0)});
  const SymbolId r1 = rights.getIndex(RRightSym{.h = {MainSymbol::of("R1")}, .left = RLeftSym::Id(l1)});
  EXPECT_EQ(feed(*md).pairs.publish(UndefinedSymbol, RPairMsg{.left = RLeftSym::Id(l1)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  SymbolTable<RLeftSym> ourLefts = engine->getSymbolTable<RLeftSym>();
  SymbolTable<RRightSym> ourRights = engine->getSymbolTable<RRightSym>();
  const RLeftSym::Id ourL1 = collector(*engine).pairsReceived().at(0).left;
  ASSERT_NE(ourL1.id, UndefinedSymbol);
  EXPECT_EQ(ourLefts.at(ourL1.id).h.nameView(), "L1");
  const RBaseSym::Id ourR0 = ourLefts.at(ourL1.id).right;
  ASSERT_NE(ourR0.id, UndefinedSymbol);
  EXPECT_EQ(ourRights.at(ourR0.id).h.h.nameView(), "R0");
  const RLeftSym::Id ourL0 = ourRights.at(ourR0.id).left;
  ASSERT_NE(ourL0.id, UndefinedSymbol);
  EXPECT_EQ(ourLefts.at(ourL0.id).h.nameView(), "L0");
  EXPECT_EQ(ourRights.size(), 2u) << "OTHER and R0: R1, added after L1, isn't read yet";

  EXPECT_EQ(feed(*md).pairs.publish(UndefinedSymbol, RPairMsg{.right = RRightSym::Id(r1)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 2; }));
  const RRightSym::Id ourR1 = collector(*engine).pairsReceived().at(1).right;
  ASSERT_NE(ourR1.id, UndefinedSymbol);
  EXPECT_EQ(ourRights.at(ourR1.id).h.h.nameView(), "R1");
  EXPECT_EQ(ourRights.at(ourR1.id).left, ourL1);
  EXPECT_EQ(ourRights.size(), 3u);
}

// The arrays of a symbol name stocks, and bundles: those md added before it, since its arrays come with it
TEST(ShmSymbolId, SymbolArrays) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  const SymbolId aapl = stock(*md, "AAPL"), msft = stock(*md, "MSFT");
  SymbolTable<RBundleSym> bundles = md->getSymbolTable<RBundleSym>();
  const SymbolId first = bundles.getIndex(RBundleSym{.h = {MainSymbol::of("A")}});
  const SymbolId bundle = bundles.getIndex(RBundleSym{.h = {MainSymbol::of("B")}});
  const SymbolId last = bundles.getIndex(RBundleSym{.h = {MainSymbol::of("C")}});
  *bundles.at(bundle).legs().push() = {RStockSym::Id(msft), 10}; // before a message names it
  *bundles.at(bundle).legs().push() = {RStockSym::Id(), 20};
  *bundles.at(bundle).legs().push() = {RStockSym::Id(aapl), 30};
  *bundles.at(bundle).parts().push() = {RGroupSym::Id(first)};
  *bundles.at(bundle).parts().push() = {RGroupSym::Id(last)}; // written after C was added
  EXPECT_EQ(feed(*md).pairs.publish(UndefinedSymbol, RPairMsg{.bundle = RBundleSym::Id(bundle)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  const RBundleSym::Id ours = collector(*engine).pairsReceived().at(0).bundle;
  ASSERT_NE(ours.id, UndefinedSymbol);
  std::string text;
  for (const RLeg &leg : engine->getSymbolTable<RBundleSym>().at(ours.id).legs()) {
    text += " " + collector(*engine).stock(leg.stock) + "x" + std::to_string(leg.qty);
  }
  EXPECT_EQ(text, " MSFTx10 -x20 AAPLx30");
  SymbolTable<RBundleSym> ourBundles = engine->getSymbolTable<RBundleSym>();
  const auto parts = ourBundles.at(ours.id).parts();
  ASSERT_EQ(parts.size(), 2u);
  ASSERT_NE(parts[0].group.id, UndefinedSymbol);
  EXPECT_EQ(ourBundles.at(parts[0].group.id).h.h.nameView(), "A");
  EXPECT_EQ(parts[1].group.id, UndefinedSymbol) << "C: after B";
}

// md has a table of stocks and one of a type derived from it: the fields read the one of their type, as md's engine
TEST(ShmSymbolId, TableOfTheType) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path(), tables(true, ", { type: shmref.Stock, capacity: 8 }"));
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  const SymbolId aapl = stock(*md, "AAPL");
  md->getSymbolTable<RStockSym>().getIndex(RStockSym{.h = MainSymbol::of("XYZ")});
  const SymbolId tsla = md->getSymbolTable<RStockSym>().getIndex(RStockSym{.h = MainSymbol::of("TSLA")});
  EXPECT_EQ(feed(*md).fills.publish(aapl, RFillMsg{.qty = 1, .legs = {RStockSym::Id(tsla)}}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  EXPECT_EQ(collector(*engine).received(), (std::vector<std::string>{"AAPL: 1 - - TSLA,-"}));
}

namespace {

/// The subscriber's versions of a fill and of a basket: a hedge more, and in a fill the stock quoted, which upgrade()
/// copies
struct RFillV2Msg {
  NN_MSG("shmref.Fill", 2)
  uint64_t qty;
  RStockSym::Id stock;
  ROptionSym::Id option;
  RStockSym::Id legs[2];
  RStockSym::Id hedge;
  RStockSym::Id quoted;
  NN_FIELDS(RFillV2Msg, qty, stock, option, legs, hedge, quoted)

  void upgrade(uint32_t) { quoted = stock; }
};
struct RLegV2 {
  RStockSym::Id stock;
  int64_t qty;
  RStockSym::Id hedge;
  NN_FIELDS(RLegV2, stock, qty, hedge)
};
struct RBasketV2Msg {
  NN_VMSG("shmref.Basket", 2, (RLegV2, legs))
  uint64_t id;
  NN_FIELDS(RBasketV2Msg, id)
};

class RefV2CollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<RFillV2Msg, RStockSym, &RefV2CollectNode::onFill>(*this, "Fills");
    engine().subscribeMsg<RBasketV2Msg, RStockSym, &RefV2CollectNode::onBasket>(*this, "Baskets");
  }
  void onFill(SymbolId, const RFillV2Msg &msg) {
    std::lock_guard lock(mutex);
    fills.push_back(msg);
  }
  void onBasket(SymbolId, const RBasketV2Msg &msg) {
    std::lock_guard lock(mutex);
    legs.clear();
    for (const RLegV2 &leg : msg.legs()) {
      legs.push_back(leg);
    }
  }
  std::mutex mutex;
  std::vector<RFillV2Msg> fills;
  std::vector<RLegV2> legs;
};

/// The registry of a subscriber built with the newer versions
Registry &newerRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<RListedSym>();
    r.addSymbol<RWeeklySym>();
    r.addSymbol<RIndexSym>();
    r.addSymbol<RLinkSym>();
    r.addSymbol<RLeftSym>();
    r.addSymbol<RRightSym>();
    r.addSymbol<RBundleSym>();
    r.addMessage<RFillV2Msg>();
    r.addMessage<RBasketV2Msg>();
    r.addMessage<RHopMsg>();
    r.addMessage<RPairMsg>();
    r.addNode("RefV2CollectNode", nodeFactory<RefV2CollectNode>());
    return r;
  }();
  return registry;
}

} // namespace

// Fields of our version that the instance's older one doesn't have, in the struct and in the elements of an array:
// they get their defaults (UndefinedSymbol), or the value of upgrade(), which sees our IDs (issue #87)
TEST(ShmSymbolId, FieldsOfANewerVersion) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine =
      subscriber(dir.path(), tables(), ", symbols: shmref.Listed", true, newerRegistry(), "RefV2CollectNode");
  engine->start();
  publishFills(*md);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 3; }))
      << in(*engine).received() << ", dropped " << in(*engine).dropped();
  EXPECT_EQ(in(*engine).dropped(), 0u);
  SymbolTable<RStockSym> ours = engine->getSymbolTable<RStockSym>();
  const SymbolId aapl = ours.find(RStockSym{.h = MainSymbol::of("AAPL")});
  const SymbolId msft = ours.find(RStockSym{.h = MainSymbol::of("MSFT")});
  ASSERT_NE(aapl, 0u) << "0: md's AAPL";
  ASSERT_NE(msft, md->getSymbolTable<RStockSym>().find(RStockSym{.h = MainSymbol::of("MSFT")}));
  auto &collector = *dynamic_cast<RefV2CollectNode *>(engine->findNode("collector"));
  std::lock_guard lock(collector.mutex);
  ASSERT_EQ(collector.fills.size(), 2u);
  EXPECT_EQ(collector.fills[0].stock.id, msft);
  EXPECT_EQ(collector.fills[0].legs[0].id, aapl);
  EXPECT_EQ(collector.fills[0].hedge.id, UndefinedSymbol);
  EXPECT_EQ(collector.fills[0].quoted.id, msft) << "upgrade() copied our ID";
  EXPECT_EQ(collector.fills[1].stock.id, UndefinedSymbol);
  EXPECT_EQ(collector.fills[1].legs[1].id, msft);
  EXPECT_EQ(collector.fills[1].hedge.id, UndefinedSymbol);
  ASSERT_EQ(collector.legs.size(), 3u);
  EXPECT_EQ(collector.legs[0].stock.id, msft);
  EXPECT_EQ(collector.legs[2].stock.id, aapl);
  EXPECT_EQ(collector.legs[2].qty, 30);
  for (const RLegV2 &leg : collector.legs) {
    EXPECT_EQ(leg.hedge.id, UndefinedSymbol);
  }
}
