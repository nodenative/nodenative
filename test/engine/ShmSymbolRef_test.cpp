// SymbolRef fields from another instance in shared memory: the ShmSubscriber writes the IDs of its own tables, in the
// messages and in the symbols that name other symbols
#include "../TestPlatform.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/ShmSubscriberNode.hpp>

#include <array>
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
  SymbolRef<RStockSym> underlying;
  int64_t strike;
  NN_FIELDS(ROptionSym, h, underlying, strike)

  uint64_t hash() const { return h.hash() ^ underlying.value; }
  bool operator==(const ROptionSym &other) const { return h == other.h && underlying == other.underlying; }
};

/// The table of options: an option names a stock to hedge with, which a fill sets
struct RWeeklySym {
  NN_SYM("shmref.Weekly", 1)
  ROptionSym h;
  SymbolRef<RStockSym> hedge;
  NN_FIELDS(RWeeklySym, h, hedge)
};

/// The table of stocks: a stock names an option, which a fill sets
struct RListedSym {
  NN_SYM("shmref.Listed", 1)
  RStockSym h;
  SymbolRef<ROptionSym> front;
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
  SymbolRef<RNodeSym> next; // in the table of links: the only one of a type derived from RNodeSym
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
  SymbolRef<RBaseSym> right;
  NN_FIELDS(RLeftSym, h, right)

  uint64_t hash() const { return h.hash() ^ right.value; }
  bool operator==(const RLeftSym &other) const { return h == other.h && right == other.right; }
};
struct RRightSym {
  NN_SYM("shmref.Right", 1)
  RBaseSym h;
  SymbolRef<RLeftSym> left;
  NN_FIELDS(RRightSym, h, left)

  uint64_t hash() const { return h.h.hash() ^ left.value; }
  bool operator==(const RRightSym &other) const { return h.h == other.h.h && left == other.left; }
};

struct RLeg {
  SymbolRef<RStockSym> stock;
  int64_t qty;
  NN_FIELDS(RLeg, stock, qty)
};

struct RGroupSym {
  NN_SYM("shmref.Group", 1)
  MainSymbol h;
  NN_FIELDS(RGroupSym, h)
};
struct RPart {
  SymbolRef<RGroupSym> group; // in the table of bundles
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
  SymbolRef<RStockSym> stock;
  SymbolRef<ROptionSym> option;
  SymbolRef<RStockSym> legs[2];
  NN_FIELDS(RFillMsg, qty, stock, option, legs)
};

struct RBasketMsg {
  NN_VMSG("shmref.Basket", 1, (RLeg, legs))
  uint64_t id;
  NN_FIELDS(RBasketMsg, id)
};

struct RHopMsg {
  NN_MSG("shmref.Hop", 1)
  SymbolRef<RNodeSym> at;
  NN_FIELDS(RHopMsg, at)
};

struct RPairMsg {
  NN_MSG("shmref.Pair", 1)
  SymbolRef<RLeftSym> left;
  SymbolRef<RRightSym> right;
  SymbolRef<RBundleSym> bundle;
  NN_FIELDS(RPairMsg, left, right, bundle)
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
  std::string stock(SymbolRef<RStockSym> ref) { return ref ? stock(ref.id()) : "-"; }
  std::string option(SymbolRef<ROptionSym> ref) {
    if (!ref) {
      return "-";
    }
    const ROptionSym *found = engine().getSymbolTable<ROptionSym>().get(ref.id());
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
  std::vector<SymbolRef<RNodeSym>> hopsReceived() {
    std::lock_guard lock(mutex);
    return hops;
  }

  std::mutex mutex;
  std::vector<std::string> texts;
  std::vector<SymbolRef<RNodeSym>> hops;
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

/// The subscribing engine, not started. Its tables have another symbol first: its IDs differ.
std::unique_ptr<Engine> subscriber(const std::string &dir,
                                   const std::string &symbols = tables(),
                                   const std::string &params = ", symbols: shmref.Listed") {
  auto engine = std::make_unique<Engine>(registry());
  engine->configure(parseYaml(symbols + R"(
nodes:
  - name: in
    type: ShmSubscriber
    thread: in
    params: { instance: md, disruptor: bus, dir: )" +
                                  dir + params + R"( }
  - { name: collector, type: RefCollectNode }
)",
                              "test.yaml"));
  engine->getSymbolTable<RListedSym>().getIndex(RListedSym{.h = {.h = MainSymbol::of("OTHER")}});
  engine->getSymbolTable<RLinkSym>().getIndex(RLinkSym{.h = {MainSymbol::of("OTHER")}});
  engine->getSymbolTable<RLeftSym>().getIndex(RLeftSym{.h = MainSymbol::of("OTHER")});
  engine->getSymbolTable<RRightSym>().getIndex(RRightSym{.h = {MainSymbol::of("OTHER")}});
  engine->getSymbolTable<RBundleSym>().getIndex(RBundleSym{.h = {MainSymbol::of("OTHER")}});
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
      ROptionSym{.h = MainSymbol::of(name), .underlying = SymbolRef<RStockSym>::of(underlying), .strike = 150});
}

std::string linkName(Engine &engine, SymbolRef<RNodeSym> ref) {
  const RLinkSym *link = ref ? engine.getSymbolTable<RLinkSym>().get(ref.id()) : nullptr;
  return link == nullptr ? "?" : std::string(link->h.h.nameView());
}

/// Publishes the fills and the basket of Translated on md
void publishFills(Engine &md) {
  const SymbolId aapl = stock(md, "AAPL"), msft = stock(md, "MSFT");
  const SymbolId call = option(md, "AAPL C150", aapl);
  const SymbolId put = option(md, "IBM P90", stock(md, "IBM")); // IBM: named by this option only
  RFillMsg fill{};
  fill.qty = 1;
  fill.stock = SymbolRef<RStockSym>::of(msft);
  fill.option = SymbolRef<ROptionSym>::of(call);
  fill.legs[0] = SymbolRef<RStockSym>::of(aapl);
  EXPECT_EQ(feed(md).fills.publish(aapl, fill), PublishResult::Ok);
  fill.qty = 2;
  fill.stock = SymbolRef<RStockSym>::none();
  fill.option = SymbolRef<ROptionSym>::of(put);
  fill.legs[1] = SymbolRef<RStockSym>::of(msft);
  EXPECT_EQ(feed(md).fills.publish(msft, fill), PublishResult::Ok);
  MsgBuffer<RBasketMsg> basket(4);
  basket->id = 7;
  *basket->legs().push() = {SymbolRef<RStockSym>::of(msft), 10};
  *basket->legs().push() = {SymbolRef<RStockSym>::none(), 20};
  *basket->legs().push() = {SymbolRef<RStockSym>::of(aapl), 30};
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
TEST(ShmSymbolRef, Translated) {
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
  SymbolTable<RStockSym> ours = engine->getSymbolTable<RStockSym>();
  const SymbolId msft = ours.find(RStockSym{.h = MainSymbol::of("MSFT")});
  {
    std::lock_guard lock(collector(*engine).mutex);
    EXPECT_EQ(collector(*engine).lastFill.legs[1].id(), msft);
    EXPECT_NE(msft, md->getSymbolTable<RStockSym>().find(RStockSym{.h = MainSymbol::of("MSFT")}));
  }
  // The options are ours, with our stocks: their identity names them
  SymbolTable<ROptionSym> options = engine->getSymbolTable<ROptionSym>();
  const SymbolId ibm = ours.find(RStockSym{.h = MainSymbol::of("IBM")});
  ASSERT_NE(ibm, UndefinedSymbol);
  EXPECT_NE(options.find(ROptionSym{.h = MainSymbol::of("IBM P90"), .underlying = SymbolRef<RStockSym>::of(ibm)}),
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

// A link added by name, then filled with a SymbolRef: the next message that names it fills it here
TEST(ShmSymbolRef, SymbolFilledLater) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RLinkSym> theirs = md->getSymbolTable<RLinkSym>();
  const SymbolId a = md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of("A")});
  EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = SymbolRef<RNodeSym>::of(a)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  SymbolTable<RLinkSym> ours = engine->getSymbolTable<RLinkSym>();
  const SymbolRef<RNodeSym> ourA = collector(*engine).hopsReceived().at(0);
  EXPECT_EQ(linkName(*engine, ourA), "A");
  EXPECT_FALSE(ours.filled(ourA.id()));

  const SymbolId b = theirs.getIndex(RLinkSym{.h = {MainSymbol::of("B")}});
  theirs.getIndex(RLinkSym{.h = {MainSymbol::of("A")}, .next = SymbolRef<RNodeSym>::of(b)});
  EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = SymbolRef<RNodeSym>::of(a)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 2; }));
  EXPECT_EQ(collector(*engine).hopsReceived().at(1), ourA);
  EXPECT_TRUE(ours.filled(ourA.id()));
  EXPECT_EQ(linkName(*engine, ours.at(ourA.id()).next), "B");
}

// Two links that name each other: each gets the other, since a field that names a symbol not added yet is filled after
TEST(ShmSymbolRef, Cycle) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RLinkSym> links = md->getSymbolTable<RLinkSym>();
  const SymbolId a = md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of("A")});
  const SymbolId b = links.getIndex(RLinkSym{.h = {MainSymbol::of("B")}, .next = SymbolRef<RNodeSym>::of(a)});
  links.getIndex(RLinkSym{.h = {MainSymbol::of("A")}, .next = SymbolRef<RNodeSym>::of(b)});
  links.getIndex(RLinkSym{.h = {MainSymbol::of("C")}, .next = SymbolRef<RNodeSym>::of(Links)}); // not there
  const SymbolId self = md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of("S")});
  links.getIndex(RLinkSym{.h = {MainSymbol::of("S")}, .next = SymbolRef<RNodeSym>::of(self)});
  EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = SymbolRef<RNodeSym>::of(a)}), PublishResult::Ok);
  EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = SymbolRef<RNodeSym>::of(self)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 2; }));
  SymbolTable<RLinkSym> ours = engine->getSymbolTable<RLinkSym>();
  const SymbolRef<RNodeSym> ourA = collector(*engine).hopsReceived().at(0);
  EXPECT_EQ(linkName(*engine, ourA), "A");
  const SymbolRef<RNodeSym> ourB = ours.at(ourA.id()).next;
  EXPECT_EQ(linkName(*engine, ourB), "B");
  EXPECT_EQ(ours.at(ourB.id()).next, ourA);
  const SymbolId c = ours.find(RLinkSym{.h = {MainSymbol::of("C")}});
  ASSERT_NE(c, UndefinedSymbol);
  EXPECT_TRUE(ours.filled(c));
  EXPECT_FALSE(ours.at(c).next) << "names a symbol md doesn't have";
  const SymbolRef<RNodeSym> ourSelf = collector(*engine).hopsReceived().at(1);
  EXPECT_EQ(ours.at(ourSelf.id()).next, ourSelf);
}

// An option's identity names a stock that md added after the stock that names the option: the stock is added first,
// then the option, then the stock gets its field
TEST(ShmSymbolRef, IdentityNamesALaterSymbol) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RStockSym> stocks = md->getSymbolTable<RStockSym>();
  const SymbolId aapl = stocks.getIndex(RStockSym{.h = MainSymbol::of("AAPL"), .currency = 840});
  const SymbolId ibm = stocks.getIndex(RStockSym{.h = MainSymbol::of("IBM"), .currency = 840});
  const SymbolId put = option(*md, "IBM P90", ibm);
  md->getSymbolTable<RListedSym>().getIndex(
      RListedSym{.h = {.h = MainSymbol::of("AAPL"), .currency = 840}, .front = SymbolRef<ROptionSym>::of(put)});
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
TEST(ShmSymbolRef, LongChains) {
  for (const bool forward : {false, true}) {
    SCOPED_TRACE(forward ? "each names the next" : "each names the one before");
    nntest::TempDir dir("nnref");
    std::unique_ptr<Engine> md = instance(dir.path());
    std::unique_ptr<Engine> engine = subscriber(dir.path());
    engine->start();
    SymbolTable<RLinkSym> links = md->getSymbolTable<RLinkSym>();
    const auto name = [](uint64_t i) { return "L" + std::to_string(i); };
    SymbolRef<RNodeSym> previous = SymbolRef<RNodeSym>::none(), first = previous;
    for (uint64_t i = 0; i < Links; ++i) {
      const SymbolId id = forward
                              ? md->getSymbolTable<RNodeSym>().getIndex(RNodeSym{.h = MainSymbol::of(name(i).c_str())})
                              : links.getIndex(RLinkSym{.h = {MainSymbol::of(name(i).c_str())}, .next = previous});
      previous = SymbolRef<RNodeSym>::of(id);
      if (i == 0) {
        first = previous;
      }
    }
    for (uint64_t i = 0; forward && i < Links; ++i) {
      links.getIndex(RLinkSym{.h = {MainSymbol::of(name(i).c_str())},
                              .next = i + 1 < Links ? SymbolRef<RNodeSym>::of(i + 1) : SymbolRef<RNodeSym>::none()});
    }
    EXPECT_EQ(feed(*md).hops.publish(UndefinedSymbol, RHopMsg{.at = forward ? first : previous}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }, 20000ms));
    SymbolTable<RLinkSym> ours = engine->getSymbolTable<RLinkSym>();
    SymbolRef<RNodeSym> at = collector(*engine).hopsReceived().at(0);
    uint64_t count = 0;
    for (; at && count <= Links; ++count) {
      ASSERT_EQ(linkName(*engine, at), name(forward ? count : Links - 1 - count));
      at = ours.at(at.id()).next;
    }
    EXPECT_EQ(count, Links);
  }
}

// A message that names a symbol md doesn't have, or one of a table md doesn't have, is dropped
TEST(ShmSymbolRef, Dropped) {
  for (const bool options : {true, false}) {
    SCOPED_TRACE(options ? "md has options" : "md has no options");
    nntest::TempDir dir("nnref");
    std::unique_ptr<Engine> md = instance(dir.path(), tables(options));
    std::unique_ptr<Engine> engine = subscriber(dir.path());
    engine->start();
    const SymbolId aapl = stock(*md, "AAPL");
    RFillMsg fill{};
    fill.qty = 1;
    fill.legs[1] = SymbolRef<RStockSym>::of(50); // beyond the symbols of the table, within its capacity
    EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 2;
    fill.legs[1] = SymbolRef<RStockSym>::of(1000); // beyond its capacity
    EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 3;
    fill.legs[1] = SymbolRef<RStockSym>::of(aapl);
    fill.option = SymbolRef<ROptionSym>::of(0); // an option md doesn't have, or a table
    EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 4;
    fill.option = SymbolRef<ROptionSym>::none();
    EXPECT_EQ(feed(*md).fills.publish(aapl, fill), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return in(*engine).received() + in(*engine).dropped() == 4; }))
        << in(*engine).received() << ", dropped " << in(*engine).dropped();
    EXPECT_EQ(collector(*engine).received(), std::vector<std::string>{"AAPL: 4 - - -,AAPL"});
    EXPECT_EQ(in(*engine).dropped(), 3u);
  }
}

// Without symbols, the fields keep md's IDs
TEST(ShmSymbolRef, WithoutSymbols) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(), "");
  engine->start();
  stock(*md, "AAPL");
  const SymbolId msft = stock(*md, "MSFT");
  RFillMsg fill{};
  fill.legs[1] = SymbolRef<RStockSym>::of(msft);
  EXPECT_EQ(feed(*md).fills.publish(UndefinedSymbol, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  std::lock_guard lock(collector(*engine).mutex);
  EXPECT_EQ(collector(*engine).lastFill.legs[1].id(), msft);
  EXPECT_EQ(engine->getSymbolTable<RStockSym>().size(), 1u) << "OTHER only";
}

// The tables of the fields: one here for each, one there
TEST(ShmSymbolRef, StartErrors) {
  nntest::TempDir dir("nnref");
  {
    std::unique_ptr<Engine> md = instance(dir.path());
    std::unique_ptr<Engine> engine = subscriber(dir.path(), tables(false));
    const std::string error = errorOf([&] { engine->start(); });
    EXPECT_TRUE(error.starts_with("node in, init: test.yaml:7:")) << error << ": at symbols";
    EXPECT_TRUE(error.ends_with(": ShmSubscriber in: the SymbolRef fields of message Fills come from another instance "
                                "by the symbols they name, and symbol type shmref.Option is not activated"))
        << error;
  }
  std::unique_ptr<Engine> md = instance(dir.path(), tables(true, ", { type: shmref.Index, capacity: 4 }"));
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  EXPECT_EQ(errorOf([&] { engine->start(); }), "node in, init: the SymbolRef fields of message Fills name symbols of "
                                               "type shmref.Stock, and instance md has two tables "
                                               "of types derived from it, shmref.Listed and shmref.Index");
}

// An option added with its identity, which names a stock, then filled with another stock that md added after it: the
// fill keeps the identity of our option
TEST(ShmSymbolRef, IdentityThenFill) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  const SymbolId ibm = stock(*md, "IBM");
  const SymbolId weekly = option(*md, "IBM W1", ibm);
  const SymbolId msft = stock(*md, "MSFT");
  md->getSymbolTable<RWeeklySym>().getIndex(
      RWeeklySym{.h = {.h = MainSymbol::of("IBM W1"), .underlying = SymbolRef<RStockSym>::of(ibm), .strike = 150},
                 .hedge = SymbolRef<RStockSym>::of(msft)});
  EXPECT_EQ(feed(*md).fills.publish(ibm, RFillMsg{.qty = 1, .option = SymbolRef<ROptionSym>::of(weekly)}),
            PublishResult::Ok);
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
TEST(ShmSymbolRef, IdentitiesInTurn) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  SymbolTable<RLeftSym> lefts = md->getSymbolTable<RLeftSym>();
  SymbolTable<RRightSym> rights = md->getSymbolTable<RRightSym>();
  const SymbolId l0 = lefts.getIndex(RLeftSym{.h = MainSymbol::of("L0")});
  const SymbolId r0 = rights.getIndex(RRightSym{.h = {MainSymbol::of("R0")}, .left = SymbolRef<RLeftSym>::of(l0)});
  const SymbolId l1 = lefts.getIndex(RLeftSym{.h = MainSymbol::of("L1"), .right = SymbolRef<RBaseSym>::of(r0)});
  const SymbolId r1 = rights.getIndex(RRightSym{.h = {MainSymbol::of("R1")}, .left = SymbolRef<RLeftSym>::of(l1)});
  EXPECT_EQ(feed(*md).pairs.publish(UndefinedSymbol, RPairMsg{.left = SymbolRef<RLeftSym>::of(l1)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  SymbolTable<RLeftSym> ourLefts = engine->getSymbolTable<RLeftSym>();
  SymbolTable<RRightSym> ourRights = engine->getSymbolTable<RRightSym>();
  const SymbolRef<RLeftSym> ourL1 = collector(*engine).pairsReceived().at(0).left;
  ASSERT_TRUE(ourL1);
  EXPECT_EQ(ourLefts.at(ourL1.id()).h.nameView(), "L1");
  const SymbolRef<RBaseSym> ourR0 = ourLefts.at(ourL1.id()).right;
  ASSERT_TRUE(ourR0);
  EXPECT_EQ(ourRights.at(ourR0.id()).h.h.nameView(), "R0");
  const SymbolRef<RLeftSym> ourL0 = ourRights.at(ourR0.id()).left;
  ASSERT_TRUE(ourL0);
  EXPECT_EQ(ourLefts.at(ourL0.id()).h.nameView(), "L0");
  EXPECT_EQ(ourRights.size(), 2u) << "OTHER and R0: R1, added after L1, isn't read yet";

  EXPECT_EQ(feed(*md).pairs.publish(UndefinedSymbol, RPairMsg{.right = SymbolRef<RRightSym>::of(r1)}),
            PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 2; }));
  const SymbolRef<RRightSym> ourR1 = collector(*engine).pairsReceived().at(1).right;
  ASSERT_TRUE(ourR1);
  EXPECT_EQ(ourRights.at(ourR1.id()).h.h.nameView(), "R1");
  EXPECT_EQ(ourRights.at(ourR1.id()).left, ourL1);
  EXPECT_EQ(ourRights.size(), 3u);
}

// The arrays of a symbol name stocks, and bundles: those md added before it, since its arrays come with it
TEST(ShmSymbolRef, SymbolArrays) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path());
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  const SymbolId aapl = stock(*md, "AAPL"), msft = stock(*md, "MSFT");
  SymbolTable<RBundleSym> bundles = md->getSymbolTable<RBundleSym>();
  const SymbolId first = bundles.getIndex(RBundleSym{.h = {MainSymbol::of("A")}});
  const SymbolId bundle = bundles.getIndex(RBundleSym{.h = {MainSymbol::of("B")}});
  const SymbolId last = bundles.getIndex(RBundleSym{.h = {MainSymbol::of("C")}});
  *bundles.at(bundle).legs().push() = {SymbolRef<RStockSym>::of(msft), 10}; // before a message names it
  *bundles.at(bundle).legs().push() = {SymbolRef<RStockSym>::none(), 20};
  *bundles.at(bundle).legs().push() = {SymbolRef<RStockSym>::of(aapl), 30};
  *bundles.at(bundle).parts().push() = {SymbolRef<RGroupSym>::of(first)};
  *bundles.at(bundle).parts().push() = {SymbolRef<RGroupSym>::of(last)}; // written after C was added
  EXPECT_EQ(feed(*md).pairs.publish(UndefinedSymbol, RPairMsg{.bundle = SymbolRef<RBundleSym>::of(bundle)}),
            PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  const SymbolRef<RBundleSym> ours = collector(*engine).pairsReceived().at(0).bundle;
  ASSERT_TRUE(ours);
  std::string text;
  for (const RLeg &leg : engine->getSymbolTable<RBundleSym>().at(ours.id()).legs()) {
    text += " " + collector(*engine).stock(leg.stock) + "x" + std::to_string(leg.qty);
  }
  EXPECT_EQ(text, " MSFTx10 -x20 AAPLx30");
  SymbolTable<RBundleSym> ourBundles = engine->getSymbolTable<RBundleSym>();
  const auto parts = ourBundles.at(ours.id()).parts();
  ASSERT_EQ(parts.size(), 2u);
  ASSERT_TRUE(parts[0].group);
  EXPECT_EQ(ourBundles.at(parts[0].group.id()).h.h.nameView(), "A");
  EXPECT_FALSE(parts[1].group) << "C: after B";
}

// md has a table of stocks and one of a type derived from it: the fields read the one of their type, as md's engine
TEST(ShmSymbolRef, TableOfTheType) {
  nntest::TempDir dir("nnref");
  std::unique_ptr<Engine> md = instance(dir.path(), tables(true, ", { type: shmref.Stock, capacity: 8 }"));
  std::unique_ptr<Engine> engine = subscriber(dir.path());
  engine->start();
  const SymbolId aapl = stock(*md, "AAPL");
  md->getSymbolTable<RStockSym>().getIndex(RStockSym{.h = MainSymbol::of("XYZ")});
  const SymbolId tsla = md->getSymbolTable<RStockSym>().getIndex(RStockSym{.h = MainSymbol::of("TSLA")});
  EXPECT_EQ(feed(*md).fills.publish(aapl, RFillMsg{.qty = 1, .legs = {SymbolRef<RStockSym>::of(tsla)}}),
            PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return in(*engine).received() == 1; }));
  EXPECT_EQ(collector(*engine).received(), (std::vector<std::string>{"AAPL: 1 - - TSLA,-"}));
}
