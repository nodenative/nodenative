// Symbol ID fields between processes: the IDs of the publisher's tables become the subscriber's, in the messages and
// in the symbols that name other symbols
#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/RecordText.hpp>
#include <native/engine/Registry.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using namespace std::chrono_literals;

namespace {

struct XStockSym {
  NN_SYM("xref.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(XStockSym, h, currency, lotSize)
};

/// Its symbols name a stock
struct XOptionSym {
  NN_SYM("xref.Option", 1)
  MainSymbol h;
  XStockSym::Id underlying;
  int64_t strike;
  NN_FIELDS(XOptionSym, h, underlying, strike)
};

/// Two levels: a link added by name gets its next one in a fill, later, so that links can name each other
struct XNodeSym {
  NN_SYM("xref.Node", 1)
  MainSymbol h;
  NN_FIELDS(XNodeSym, h)
};
struct XLinkSym {
  NN_SYM("xref.Link", 1)
  XNodeSym h;
  XNodeSym::Id next; // in the table of links: the only one of a type derived from XNodeSym
  NN_FIELDS(XLinkSym, h, next)
};

/// Two tables of a subscriber read the publisher's options, the field's type decides. The table of the messages'
/// symbols of a publisher whose fields name options.
struct XWeeklySym {
  NN_SYM("xref.Weekly", 1)
  XOptionSym h;
  uint32_t expiry;
  uint32_t _pad0;
  NN_FIELDS(XWeeklySym, h, expiry)
};

struct XFillMsg {
  NN_MSG("xref.Fill", 1)
  uint64_t qty;
  XStockSym::Id stock;
  XOptionSym::Id option;
  XStockSym::Id legs[2];
  NN_FIELDS(XFillMsg, qty, stock, option, legs)
};

struct XLeg {
  XStockSym::Id stock;
  int64_t qty;
  NN_FIELDS(XLeg, stock, qty)
};
struct XBasketMsg {
  NN_VMSG("xref.Basket", 1, (XLeg, legs))
  uint64_t id;
  NN_FIELDS(XBasketMsg, id)
};

/// On options, whose symbols name a stock
struct XQuoteMsg {
  NN_MSG("xref.Quote", 1)
  int64_t price;
  NN_FIELDS(XQuoteMsg, price)
};

struct XHopMsg {
  NN_MSG("xref.Hop", 1)
  XNodeSym::Id at;
  NN_FIELDS(XHopMsg, at)
};

/// Version 1 at the publisher, 2 at the subscriber, whose tables have the publisher's IDs: converted all the same. Its
/// struct grows.
struct XSizedMsg {
  NN_MSG("xref.Sized", 1)
  XStockSym::Id stock;
  int64_t qty;
  NN_FIELDS(XSizedMsg, stock, qty)
};
struct XSizedV2Msg {
  NN_MSG("xref.Sized", 2)
  XStockSym::Id stock;
  int64_t qty;
  int64_t lots;
  NN_FIELDS(XSizedV2Msg, stock, qty, lots)

  void upgrade(uint32_t) { lots = qty / 100; }
};
/// Only its elements grow
struct XSizedLeg {
  XStockSym::Id stock;
  int64_t qty;
  NN_FIELDS(XSizedLeg, stock, qty)
};
struct XSizedLegV2 {
  XStockSym::Id stock;
  int64_t qty;
  int64_t lots;
  NN_FIELDS(XSizedLegV2, stock, qty, lots)
};
struct XLegsMsg {
  NN_VMSG("xref.Legs", 1, (XSizedLeg, legs))
  uint64_t id;
  NN_FIELDS(XLegsMsg, id)
};
struct XLegsV2Msg {
  NN_VMSG("xref.Legs", 2, (XSizedLegV2, legs))
  uint64_t id;
  NN_FIELDS(XLegsV2Msg, id)

  void upgrade(uint32_t) {
    for (XSizedLegV2 &leg : legs()) {
      leg.lots = leg.qty / 100;
    }
  }
};

/// Two arrays whose elements name stocks, and a struct whose fields do too
struct XTwoLegsMsg {
  NN_VMSG("xref.TwoLegs", 1, (XLeg, buys), (XSizedLeg, sells))
  XStockSym::Id stock;
  uint64_t id;
  XStockSym::Id pair[2];
  NN_FIELDS(XTwoLegsMsg, stock, id, pair)
};

class SizedFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    sized = registerMsg<XSizedMsg, XStockSym>("Sized");
    legs = registerMsg<XLegsMsg, XStockSym>("Legs", std::array<uint32_t, 1>{4});
  }
  Publisher sized, legs;
};

/// Writes the stock, the quantity and the lots of each
class SizedCollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<XSizedV2Msg, XStockSym, &SizedCollectNode::onSized>(*this, "Sized");
    engine().subscribeMsg<XLegsV2Msg, XStockSym, &SizedCollectNode::onLegs>(*this, "Legs");
  }
  std::string text(XStockSym::Id stock, int64_t qty, int64_t lots) {
    const XStockSym *found = engine().getSymbolTable<XStockSym>().get(stock.id);
    return std::string(found == nullptr ? "?" : found->h.nameView()) + "/" + std::to_string(stock.id) + " " +
           std::to_string(qty) + " " + std::to_string(lots);
  }
  void onSized(SymbolId, const XSizedV2Msg &msg) { add(text(msg.stock, msg.qty, msg.lots)); }
  void onLegs(SymbolId, const XLegsV2Msg &msg) {
    std::string all = "legs";
    for (const XSizedLegV2 &leg : msg.legs()) {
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

/// Publishes Fills and Baskets on stocks, and Hops without symbol, from the test's thread
class FeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    fills = registerMsg<XFillMsg, XStockSym>("Fills");
    baskets = registerMsg<XBasketMsg, XStockSym>("Baskets", std::array<uint32_t, 1>{4});
    hops = registerMsg<XHopMsg, NoSymbol>("Hops");
    quotes = registerMsg<XQuoteMsg, XOptionSym>("Quotes");
  }
  Publisher fills, baskets, hops, quotes;
};

/// Writes what it receives with the names of the symbols, as its tables have them
class CollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<XFillMsg, XStockSym, &CollectNode::onFill>(*this, "Fills");
    engine().subscribeMsg<XBasketMsg, XStockSym, &CollectNode::onBasket>(*this, "Baskets");
    engine().subscribeMsg<XHopMsg, NoSymbol, &CollectNode::onHop>(*this, "Hops");
  }
  std::string stock(SymbolId id) {
    const XStockSym *found = engine().getSymbolTable<XStockSym>().get(id);
    return found == nullptr ? "?" : std::string(found->h.nameView());
  }
  std::string stock(XStockSym::Id ref) { return ref.id == UndefinedSymbol ? "-" : stock(ref.id); }
  std::string option(XOptionSym::Id ref) {
    if (ref.id == UndefinedSymbol) {
      return "-";
    }
    const XOptionSym *found = engine().getSymbolTable<XOptionSym>().get(ref.id);
    return found == nullptr ? "?" : std::string(found->h.nameView()) + "/" + stock(found->underlying);
  }
  void onFill(SymbolId symbol, const XFillMsg &msg) {
    add(stock(symbol) + ": " + std::to_string(msg.qty) + " " + stock(msg.stock) + " " + option(msg.option) + " " +
        stock(msg.legs[0]) + "," + stock(msg.legs[1]));
    std::lock_guard lock(mutex);
    lastFill = msg;
  }
  void onBasket(SymbolId symbol, const XBasketMsg &msg) {
    std::string text = stock(symbol) + ": basket " + std::to_string(msg.id);
    for (const XLeg &leg : msg.legs()) {
      text += " " + stock(leg.stock) + "x" + std::to_string(leg.qty);
    }
    add(text);
  }
  void onHop(SymbolId, const XHopMsg &msg) {
    std::lock_guard lock(mutex);
    hops.push_back(msg.at);
  }
  void add(std::string text) {
    std::lock_guard lock(mutex);
    texts.push_back(std::move(text));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(mutex);
    return texts;
  }
  std::vector<XNodeSym::Id> hopsReceived() {
    std::lock_guard lock(mutex);
    return hops;
  }

  std::mutex mutex;
  std::vector<std::string> texts;
  std::vector<XNodeSym::Id> hops;
  XFillMsg lastFill{};
};

/// Publishes Fills on weekly options, which name options, from the test's thread
class WeeklyFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { fills = registerMsg<XFillMsg, XWeeklySym>("WeeklyFills"); }
  Publisher fills;
};

/// Writes the names of the symbols of the Fills on weekly options it receives
class WeeklyCollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<XFillMsg, XWeeklySym, &WeeklyCollectNode::onFill>(*this, "WeeklyFills");
  }
  void onFill(SymbolId symbol, const XFillMsg &msg) {
    const XWeeklySym *weekly = engine().getSymbolTable<XWeeklySym>().get(symbol);
    const XOptionSym *option = engine().getSymbolTable<XOptionSym>().get(msg.option.id);
    std::lock_guard lock(mutex);
    texts.push_back(std::string(weekly == nullptr ? "?" : weekly->h.h.nameView()) + " " +
                    std::string(option == nullptr ? "?" : option->h.nameView()));
  }
  std::vector<std::string> received() {
    std::lock_guard lock(mutex);
    return texts;
  }

  std::mutex mutex;
  std::vector<std::string> texts;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<XStockSym>();
    r.addSymbol<XOptionSym>();
    r.addSymbol<XLinkSym>(); // and XNodeSym
    r.addSymbol<XWeeklySym>();
    r.addMessage<XFillMsg>();
    r.addMessage<XBasketMsg>();
    r.addMessage<XHopMsg>();
    r.addMessage<XQuoteMsg>();
    r.addNode("FeedNode", nodeFactory<FeedNode>());
    r.addNode("CollectNode", nodeFactory<CollectNode>());
    r.addNode("WeeklyFeedNode", nodeFactory<WeeklyFeedNode>());
    r.addNode("WeeklyCollectNode", nodeFactory<WeeklyCollectNode>());
    return r;
  }();
  return registry;
}

/// Sized and Legs in version 1 for the publisher, 2 for the subscriber
Registry &sizedRegistry(bool newer) {
  static Registry older = [] {
    Registry r;
    r.addSymbol<XStockSym>();
    r.addMessage<XSizedMsg>();
    r.addMessage<XLegsMsg>();
    r.addNode("SizedFeedNode", nodeFactory<SizedFeedNode>());
    return r;
  }();
  static Registry newest = [] {
    Registry r;
    r.addSymbol<XStockSym>();
    r.addMessage<XSizedV2Msg>();
    r.addMessage<XLegsV2Msg>();
    r.addNode("SizedCollectNode", nodeFactory<SizedCollectNode>());
    return r;
  }();
  return newer ? newest : older;
}

ConfigValue strings(std::initializer_list<const char *> items) {
  ConfigValue list = ConfigValue::list();
  for (const char *item : items) {
    list.push(item);
  }
  return list;
}

ConfigValue node(const char *type, const char *name, const char *thread, ConfigValue params = {}) {
  ConfigValue entry = ConfigValue::map();
  entry.setLocation(std::string("test.yaml:") + name);
  entry.set("type", type);
  entry.set("name", name);
  entry.set("thread", thread);
  if (!params.isNull()) {
    entry.set("params", std::move(params)).setLocation(std::string("test.yaml:") + name + ".params");
  }
  return entry;
}

ConfigValue publisherParams(const char *addressKey, const std::string &address, bool symbols) {
  ConfigValue params = ConfigValue::map();
  params.set(addressKey, address);
  params.set("messages", strings({"Fills", "Baskets", "Hops"}));
  if (symbols) {
    params.set("symbols", "xref.Stock");
  }
  return params;
}

ConfigValue subscriberParams(const char *addressKey, const std::string &address, bool symbols) {
  ConfigValue params = ConfigValue::map();
  params.set(addressKey, address);
  ConfigValue &messages = params.set("messages", ConfigValue::map());
  messages.set("Fills", "xref.Fill");
  ConfigValue &basket = messages.set("Baskets", ConfigValue::map());
  basket.set("type", "xref.Basket");
  basket.set("capacities", ConfigValue::list()).push(int64_t(4));
  messages.set("Hops", "xref.Hop");
  if (symbols) {
    params.set("symbols", "xref.Stock");
  }
  return params;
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

template <typename T> T &nodeOf(Engine &engine, const char *name) { return *dynamic_cast<T *>(engine.findNode(name)); }

constexpr uint64_t Links = 20000;

void addTables(Engine &engine, bool subscriber) {
  engine.addSymbolTable("xref.Stock", 64);
  engine.addSymbolTable("xref.Option", 64);
  engine.addSymbolTable("xref.Link", Links + 16);
  if (subscriber) {
    engine.addSymbolTable("xref.Weekly", 16);
  }
}

/// A publishing process and a subscribing one, connected. With otherFirst, the subscriber's tables have another symbol
/// first: the IDs differ. unknownSymbols: the subscriber's param, if not nullptr.
struct Link {
  explicit Link(bool tcp,
                bool publisherSymbols = true,
                bool subscriberSymbols = true,
                bool otherFirst = true,
                const char *unknownSymbols = nullptr) {
    sender.emplace(registry());
    receiver.emplace(registry());
    receiver->onFail([this] { failures.fetch_add(1); });
    addTables(*sender, false);
    addTables(*receiver, true);
    const auto paramsOf = [&](const char *addressKey, const std::string &address) {
      ConfigValue params = subscriberParams(addressKey, address, subscriberSymbols);
      if (unknownSymbols != nullptr) {
        params.set("unknownSymbols", unknownSymbols);
      }
      return params;
    };
    if (otherFirst) {
      receiver->getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("OTHER")});
      receiver->getSymbolTable<XOptionSym>().getIndex(XOptionSym{.h = MainSymbol::of("OTHER")});
      receiver->getSymbolTable<XLinkSym>().getIndex(XLinkSym{.h = {MainSymbol::of("OTHER")}});
    }
    sender->addNode(node("FeedNode", "feed", "feed"));
    if (tcp) {
      sender->addNode(node("TcpPublisher", "out", "io", publisherParams("listen", "127.0.0.1:0", publisherSymbols)));
      sender->start();
      auto &publisher = nodeOf<TcpPublisherNode>(*sender, "out");
      receiver->addNode(
          node("TcpSubscriber", "in", "net", paramsOf("connect", "127.0.0.1:" + std::to_string(publisher.port()))));
      receiver->addNode(node("CollectNode", "collector", "net"));
      receiver->start();
      auto &subscriber = nodeOf<TcpSubscriberNode>(*receiver, "in");
      connected = waitFor([&] { return subscriber.connected() && publisher.clients() == 1; });
      received = [&subscriber] { return subscriber.received(); };
      dropped = [&subscriber] { return subscriber.dropped(); };
      translated = [&subscriber] { return subscriber.translated(); };
      unknown = [&subscriber] { return subscriber.unknownSymbols(); };
    } else {
      receiver->addNode(node("UdpSubscriber", "in", "net", paramsOf("address", "127.0.0.1:0")));
      receiver->addNode(node("CollectNode", "collector", "net"));
      receiver->start();
      auto &subscriber = nodeOf<UdpSubscriberNode>(*receiver, "in");
      ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(subscriber.port()), publisherSymbols);
      out.set("announce", "1h"); // the frames before the messages, not an announcement
      sender->addNode(node("UdpPublisher", "out", "io", std::move(out)));
      sender->start();
      connected = true;
      received = [&subscriber] { return subscriber.received(); };
      dropped = [&subscriber] { return subscriber.dropped(); };
      translated = [&subscriber] { return subscriber.translated(); };
      unknown = [&subscriber] { return subscriber.unknownSymbols(); };
    }
  }
  ~Link() {
    receiver.reset();
    sender.reset();
  }

  FeedNode &feed() { return nodeOf<FeedNode>(*sender, "feed"); }
  CollectNode &collector() { return nodeOf<CollectNode>(*receiver, "collector"); }
  SymbolId stock(Engine &engine, const char *name) {
    return engine.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of(name), .currency = 840});
  }

  std::optional<Engine> sender, receiver;
  std::function<uint64_t()> received, dropped, translated, unknown;
  std::atomic<int> failures{0}; // calls of the receiver's onFail()
  bool connected = false;
};

std::string linkName(Engine &engine, XNodeSym::Id ref) {
  const XLinkSym *link = engine.getSymbolTable<XLinkSym>().get(ref.id);
  return link == nullptr ? "?" : std::string(link->h.h.nameView());
}

} // namespace

// The places of the symbol ID fields: in the struct, in a fixed array, in the elements of an array
TEST(SymbolIdPlaces, OfARecord) {
  const std::vector<detail::SymbolIdPlace> fill = detail::symbolIdPlaces(msgInfo<XFillMsg>());
  ASSERT_EQ(fill.size(), 3u);
  EXPECT_EQ(fill[0].offset, offsetof(XFillMsg, stock));
  EXPECT_EQ(fill[0].count, 1u);
  EXPECT_EQ(fill[0].dim, -1);
  EXPECT_EQ(fill[0].symbols, &symInfo<XStockSym>());
  EXPECT_EQ(fill[1].offset, offsetof(XFillMsg, option));
  EXPECT_EQ(fill[1].symbols, &symInfo<XOptionSym>());
  EXPECT_EQ(fill[2].offset, offsetof(XFillMsg, legs));
  EXPECT_EQ(fill[2].count, 2u);
  const std::vector<detail::SymbolIdPlace> basket = detail::symbolIdPlaces(msgInfo<XBasketMsg>());
  ASSERT_EQ(basket.size(), 1u);
  EXPECT_EQ(basket[0].offset, offsetof(XLeg, stock));
  EXPECT_EQ(basket[0].dim, 0);
  EXPECT_TRUE(detail::symbolIdPlaces(symInfo<XStockSym>()).empty());
  const std::vector<detail::SymbolIdPlace> link = detail::symbolIdPlaces(symInfo<XLinkSym>());
  ASSERT_EQ(link.size(), 1u);
  EXPECT_EQ(link[0].offset, offsetof(XLinkSym, next));
  EXPECT_EQ(link[0].symbols, &symInfo<XNodeSym>());

  // Each value, in the elements too; none beyond the bytes read
  MsgBuffer<XBasketMsg> buffer(4);
  *buffer->legs().push() = {XStockSym::Id(3), 1};
  *buffer->legs().push() = {XStockSym::Id(5), 2};
  std::vector<uint64_t> values;
  detail::forEachSymbolId(msgInfo<XBasketMsg>(), basket, static_cast<void *>(buffer.get()),
                          uint32_t(sizeof(XBasketMsg)), [&](size_t place, uint64_t &value) {
                            EXPECT_EQ(place, 0u);
                            values.push_back(value);
                            value += 10;
                          });
  EXPECT_EQ(values, (std::vector<uint64_t>{3, 5}));
  EXPECT_EQ(buffer->legs()[1].stock.id, 15u) << "written";
  values.clear();
  detail::forEachSymbolId(msgInfo<XBasketMsg>(), basket, static_cast<const void *>(buffer.get()), 8,
                          [&](size_t, const uint64_t &value) { values.push_back(value); });
  EXPECT_TRUE(values.empty()) << "the descriptors of the arrays are beyond the bytes read";
  XFillMsg fill2{};
  fill2.legs[1] = XStockSym::Id(7);
  detail::forEachSymbolId(msgInfo<XFillMsg>(), fill, static_cast<const void *>(&fill2),
                          uint32_t(offsetof(XFillMsg, legs) + 8),
                          [&](size_t, const uint64_t &value) { values.push_back(value); });
  EXPECT_EQ(values, (std::vector<uint64_t>{UndefinedSymbol, UndefinedSymbol})) << "the legs end beyond the bytes read";
}

// The values of the places one by one: those of the struct, then those of the elements of each array
TEST(SymbolIdFields, OfARecord) {
  const detail::SymbolIdFields fields = detail::symbolIdFields(detail::symbolIdPlaces(msgInfo<XTwoLegsMsg>()));
  ASSERT_EQ(fields.fixed.size(), 3u);
  EXPECT_EQ(fields.fixed[0].offset, offsetof(XTwoLegsMsg, stock));
  EXPECT_EQ(fields.fixed[0].place, 0u);
  EXPECT_EQ(fields.fixed[1].offset, offsetof(XTwoLegsMsg, pair));
  EXPECT_EQ(fields.fixed[1].place, 1u);
  EXPECT_EQ(fields.fixed[2].offset, offsetof(XTwoLegsMsg, pair) + 8);
  EXPECT_EQ(fields.fixed[2].place, 1u);
  ASSERT_EQ(fields.arrays.size(), 2u);
  EXPECT_EQ(fields.arrays[0].dim, 0u);
  ASSERT_EQ(fields.arrays[0].values.size(), 1u);
  EXPECT_EQ(fields.arrays[0].values[0].offset, offsetof(XLeg, stock));
  EXPECT_EQ(fields.arrays[0].values[0].place, 2u);
  EXPECT_EQ(fields.arrays[1].dim, 1u);
  EXPECT_EQ(fields.arrays[1].values[0].place, 3u);
  EXPECT_FALSE(fields.empty());
  EXPECT_TRUE(detail::symbolIdFields(detail::symbolIdPlaces(symInfo<XStockSym>())).empty());

  MsgBuffer<XTwoLegsMsg> buffer(4, 4);
  buffer->stock = XStockSym::Id(1);
  buffer->pair[0] = XStockSym::Id(2);
  buffer->pair[1] = XStockSym::Id(3);
  *buffer->buys().push() = {XStockSym::Id(4), 10};
  *buffer->buys().push() = {XStockSym::Id(5), 20};
  *buffer->sells().push() = {XStockSym::Id(6), 30};
  std::vector<std::pair<uint32_t, uint64_t>> seen;
  detail::forEachSymbolIdField(msgInfo<XTwoLegsMsg>(), fields, static_cast<void *>(buffer.get()),
                               [&](uint32_t place, uint64_t &value) {
                                 seen.emplace_back(place, value);
                                 value += 10;
                               });
  EXPECT_EQ(seen, (std::vector<std::pair<uint32_t, uint64_t>>{{0, 1}, {1, 2}, {1, 3}, {2, 4}, {2, 5}, {3, 6}}));
  EXPECT_EQ(buffer->buys()[1].stock.id, 15u) << "written";
  EXPECT_EQ(buffer->sells()[0].stock.id, 16u);

  // All, or up to the first that isn't
  seen.clear();
  const auto upTo = [&](uint64_t limit) {
    return detail::allSymbolIdFields(msgInfo<XTwoLegsMsg>(), fields, static_cast<const void *>(buffer.get()),
                                     [&](uint32_t place, uint64_t value) {
                                       seen.emplace_back(place, value);
                                       return value < limit;
                                     });
  };
  EXPECT_TRUE(upTo(100));
  EXPECT_EQ(seen.size(), 6u);
  seen.clear();
  EXPECT_FALSE(upTo(15));
  EXPECT_EQ(seen, (std::vector<std::pair<uint32_t, uint64_t>>{{0, 11}, {1, 12}, {1, 13}, {2, 14}, {2, 15}}));
  seen.clear();
  EXPECT_FALSE(upTo(16));
  EXPECT_EQ(seen.back(), (std::pair<uint32_t, uint64_t>{3, 16})) << "the second array";
}

// The Name frame says the tables of the symbol ID fields; one without them reads as before
TEST(Wire, NameRefs) {
  wire::NameRefsOut refs;
  refs.refs = {{8, 1, -1, 0}, {24, 2, -1, 1}};
  const std::vector<SymbolLevel> stock = symbolLevels(symInfo<XStockSym>());
  const std::vector<SymbolLevel> link = symbolLevels(symInfo<XLinkSym>());
  refs.tables = {{XStockSym::SYM_ID, 0, uint16_t(stock.size()), 0, 0, 0},
                 {wire::refFramesType(XLinkSym::SYM_ID), uint32_t(stock.size()), uint16_t(link.size()), 1, 0, 1}};
  refs.tableRefs = {{uint32_t(offsetof(XLinkSym, next)), 1, -1, 1}};
  refs.levels = stock;
  refs.levels.insert(refs.levels.end(), link.begin(), link.end());
  std::string out;
  wire::appendName(out, 3, "Fills", msgInfo<XFillMsg>(), &refs);
  wire::appendName(out, 4, "Fills", msgInfo<XFillMsg>());
  std::vector<uint64_t> aligned(out.size() / 8);
  const auto read = [&](size_t at, wire::NameView &name, std::string &error) {
    std::memcpy(aligned.data(), out.data(), out.size());
    const std::span<const std::byte> data(reinterpret_cast<const std::byte *>(aligned.data()), out.size());
    wire::Frame frame;
    EXPECT_EQ(wire::readFrame(data, at, frame, error), wire::ReadResult::Ok);
    return wire::readName(frame, name, error);
  };
  wire::NameView name;
  std::string error;
  ASSERT_TRUE(read(0, name, error)) << error;
  EXPECT_EQ(name.text, "Fills");
  EXPECT_EQ(name.type, "xref.Fill");
  ASSERT_EQ(name.refCount, 2u);
  ASSERT_EQ(name.tableCount, 2u);
  ASSERT_EQ(name.tableRefCount, 1u);
  EXPECT_EQ(name.levelCount, stock.size() + link.size());
  EXPECT_EQ(name.ref(1).offset, 24u);
  EXPECT_EQ(name.ref(1).count, 2u);
  EXPECT_EQ(name.ref(1).table, 1u);
  EXPECT_EQ(name.table(0).frames, XStockSym::SYM_ID);
  EXPECT_EQ(name.table(1).frames, wire::refFramesType(XLinkSym::SYM_ID));
  EXPECT_EQ(name.table(1).identity, 1u);
  EXPECT_EQ(name.table(1).refCount, 1u);
  EXPECT_EQ(name.tableRef(0).offset, offsetof(XLinkSym, next));
  EXPECT_EQ(name.level(name.table(1).firstLevel).type, XLinkSym::SYM_ID);
  EXPECT_EQ(name.level(name.table(1).firstLevel + 1).type, XNodeSym::SYM_ID);
  const size_t second = out.size() - (16 + 32 + 16); // the Name without refs: 5 + 9 bytes of texts
  ASSERT_TRUE(read(second, name, error)) << error;
  EXPECT_EQ(name.name.nameId, 4u);
  EXPECT_EQ(name.refCount, 0u);
  EXPECT_EQ(name.tableCount, 0u);

  // Not valid: a ref to a table that isn't there, a table without levels, fields of a table past the end, more
  // levels than the frame has, too many fields
  const size_t at = 16 + 32 + 16; // the header, the Name, the texts aligned to 8: NameRefs
  const uint32_t levels = uint32_t(stock.size() + link.size());
  const auto set = [&](size_t offset, auto value) { std::memcpy(out.data() + at + offset, &value, sizeof(value)); };
  set(16 + offsetof(wire::NameRef, table), uint32_t(2));
  EXPECT_FALSE(read(0, name, error));
  EXPECT_EQ(error, "Name frame: symbol ID field 0 has table 2 of 2, array -1 of 0");
  set(16 + offsetof(wire::NameRef, table), uint32_t(0));
  const size_t tables = 16 + 2 * sizeof(wire::NameRef);
  set(tables + offsetof(wire::NameTable, levelCount), uint16_t(0));
  EXPECT_FALSE(read(0, name, error));
  EXPECT_EQ(error, "Name frame: table 0 has levels 0 to 0 of " + std::to_string(levels) +
                       ", identity 0, fields 0 to 0 of 1: from 1 to 16 levels, the identity one of them");
  set(tables + offsetof(wire::NameTable, levelCount), uint16_t(stock.size()));
  set(tables + sizeof(wire::NameTable) + offsetof(wire::NameTable, refCount), uint32_t(2));
  EXPECT_FALSE(read(0, name, error));
  EXPECT_NE(error.find("fields 0 to 2 of 1"), std::string::npos) << error;
  set(tables + sizeof(wire::NameTable) + offsetof(wire::NameTable, refCount), uint32_t(1));
  set(offsetof(wire::NameRefs, levels), levels + 1);
  EXPECT_FALSE(read(0, name, error));
  EXPECT_EQ(error, "Name frame of " + std::to_string(second) + " bytes, it needs " + std::to_string(second + 16));
  set(offsetof(wire::NameRefs, levels), levels);
  set(offsetof(wire::NameRefs, count), uint32_t(wire::MaxNameRefs + 1));
  EXPECT_FALSE(read(0, name, error));
  EXPECT_EQ(error.substr(0, 38), "Name frame with 4097 symbol ID fields,");
  set(offsetof(wire::NameRefs, count), uint32_t(2));
  EXPECT_TRUE(read(0, name, error)) << error;
}

// The fields of a message name the subscriber's symbols: in the struct, in a fixed array, in the elements of an
// array, in the table of the messages' symbols and in another one; a symbol that names another one comes after it.
// Two tables of the subscriber read the publisher's options (options, and weekly options derived from them): the
// option's field decides.
TEST(NetSymbolId, Translated) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp);
    ASSERT_TRUE(link.connected);
    Engine &sender = *link.sender;
    const SymbolId aapl = link.stock(sender, "AAPL"), msft = link.stock(sender, "MSFT");
    const SymbolId call = sender.getSymbolTable<XOptionSym>().getIndex(
        XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = XStockSym::Id(aapl), .strike = 150});
    link.stock(sender, "IBM"); // named by the option of the second fill only
    const SymbolId put = sender.getSymbolTable<XOptionSym>().getIndex(
        XOptionSym{.h = MainSymbol::of("IBM P90"), .underlying = XStockSym::Id(link.stock(sender, "IBM"))});

    XFillMsg fill{};
    fill.qty = 1;
    fill.stock = XStockSym::Id(msft);
    fill.option = XOptionSym::Id(call);
    fill.legs[0] = XStockSym::Id(aapl);
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 2;
    fill.stock = XStockSym::Id();
    fill.option = XOptionSym::Id(put);
    fill.legs[1] = XStockSym::Id(msft);
    EXPECT_EQ(link.feed().fills.publish(msft, fill), PublishResult::Ok);
    MsgBuffer<XBasketMsg> basket(4);
    basket->id = 7;
    *basket->legs().push() = {XStockSym::Id(msft), 10};
    *basket->legs().push() = {XStockSym::Id(), 20};
    *basket->legs().push() = {XStockSym::Id(aapl), 30};
    EXPECT_EQ(link.feed().baskets.publish(aapl, *basket), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 3; })) << link.received() << ", dropped " << link.dropped();
    EXPECT_EQ(link.collector().received(), (std::vector<std::string>{
                                               "AAPL: 1 MSFT AAPL C150/AAPL AAPL,-",
                                               "MSFT: 2 - IBM P90/IBM AAPL,MSFT",
                                               "AAPL: basket 7 MSFTx10 -x20 AAPLx30",
                                           }));
    EXPECT_EQ(link.dropped(), 0u);
    EXPECT_EQ(link.translated(), 3u) << "copied: our IDs differ";
    EXPECT_EQ(link.receiver->getSymbolTable<XWeeklySym>().size(), 0u);
    // Our IDs, not the publisher's
    SymbolTable<XStockSym> ours = link.receiver->getSymbolTable<XStockSym>();
    std::lock_guard lock(link.collector().mutex);
    EXPECT_EQ(link.collector().lastFill.legs[1].id, ours.find(XStockSym{.h = MainSymbol::of("MSFT")}));
    EXPECT_NE(link.collector().lastFill.legs[1].id, msft);
  }
}

// Tables that only the subscriber fills, which get the publisher's symbols in the order of their IDs: the same IDs. Its
// messages are published as they came, but those that name a symbol with another ID here, or none.
TEST(NetSymbolId, SameIds) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp, true, true, false);
    ASSERT_TRUE(link.connected);
    Engine &sender = *link.sender;
    const SymbolId aapl = link.stock(sender, "AAPL"), msft = link.stock(sender, "MSFT");
    const SymbolId call = sender.getSymbolTable<XOptionSym>().getIndex(
        XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = XStockSym::Id(aapl), .strike = 150});
    XFillMsg fill{};
    fill.qty = 1;
    fill.stock = XStockSym::Id(msft);
    fill.option = XOptionSym::Id(call);
    fill.legs[0] = XStockSym::Id(aapl);
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    MsgBuffer<XBasketMsg> basket(4);
    basket->id = 7;
    *basket->legs().push() = {XStockSym::Id(msft), 10};
    *basket->legs().push() = {XStockSym::Id(), 20};
    *basket->legs().push() = {XStockSym::Id(aapl), 30};
    EXPECT_EQ(link.feed().baskets.publish(aapl, *basket), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 2; })) << link.received() << ", dropped " << link.dropped();
    EXPECT_EQ(link.translated(), 0u);
    {
      std::lock_guard lock(link.collector().mutex);
      EXPECT_EQ(link.collector().lastFill.stock.id, msft) << "the publisher's ID, ours too";
    }

    // A symbol of the subscriber's own: the publisher's next one has another ID there
    const SymbolId local = link.stock(*link.receiver, "LOCAL"), ibm = link.stock(sender, "IBM");
    ASSERT_EQ(local, ibm);
    fill.qty = 2;
    fill.stock = XStockSym::Id(ibm);
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 3;
    fill.stock = XStockSym::Id(msft); // only symbols with the same IDs again
    EXPECT_EQ(link.feed().fills.publish(msft, fill), PublishResult::Ok);
    fill.qty = 4;
    fill.legs[1] = XStockSym::Id(50); // none of the publisher's: dropped, not published with its ID
    EXPECT_EQ(link.feed().fills.publish(msft, fill), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 4 && link.dropped() == 1; }))
        << link.received() << ", dropped " << link.dropped();
    EXPECT_EQ(link.collector().received(), (std::vector<std::string>{
                                               "AAPL: 1 MSFT AAPL C150/AAPL AAPL,-",
                                               "AAPL: basket 7 MSFTx10 -x20 AAPLx30",
                                               "AAPL: 2 IBM AAPL C150/AAPL AAPL,-",
                                               "MSFT: 3 MSFT AAPL C150/AAPL AAPL,-",
                                           }));
    EXPECT_EQ(link.translated(), 2u) << "the message of IBM, and the one dropped";
    std::lock_guard lock(link.collector().mutex);
    EXPECT_EQ(link.collector().lastFill.stock.id, msft);
  }
}

// The same IDs, but a message of an older version: converted, its struct or its elements
TEST(NetSymbolId, SameIdsOfAnOlderVersion) {
  Engine sender(sizedRegistry(false)), receiver(sizedRegistry(true));
  sender.addSymbolTable("xref.Stock", 64);
  receiver.addSymbolTable("xref.Stock", 64);
  sender.addNode(node("SizedFeedNode", "feed", "feed"));
  ConfigValue out = ConfigValue::map();
  out.set("listen", "127.0.0.1:0");
  out.set("messages", strings({"Sized", "Legs"}));
  out.set("symbols", "xref.Stock");
  sender.addNode(node("TcpPublisher", "out", "io", std::move(out)));
  sender.start();
  auto &publisher = nodeOf<TcpPublisherNode>(sender, "out");
  ConfigValue in = ConfigValue::map();
  in.set("connect", "127.0.0.1:" + std::to_string(publisher.port()));
  ConfigValue &messages = in.set("messages", ConfigValue::map());
  messages.set("Sized", "xref.Sized");
  ConfigValue &legs = messages.set("Legs", ConfigValue::map());
  legs.set("type", "xref.Legs");
  legs.set("capacities", ConfigValue::list()).push(int64_t(4));
  in.set("symbols", "xref.Stock");
  receiver.addNode(node("TcpSubscriber", "in", "net", std::move(in)));
  receiver.addNode(node("SizedCollectNode", "collector", "net"));
  receiver.start();
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver, "in");
  ASSERT_TRUE(waitFor([&] { return subscriber.connected() && publisher.clients() == 1; }));

  SizedFeedNode &feed = nodeOf<SizedFeedNode>(sender, "feed");
  const SymbolId aapl = sender.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("AAPL")});
  const SymbolId msft = sender.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("MSFT")});
  EXPECT_EQ(feed.sized.publish(aapl, XSizedMsg{.stock = XStockSym::Id(aapl), .qty = 500}), PublishResult::Ok);
  MsgBuffer<XLegsMsg> basket(4);
  *basket->legs().push() = {XStockSym::Id(aapl), 200};
  *basket->legs().push() = {XStockSym::Id(msft), 300};
  EXPECT_EQ(feed.legs.publish(msft, *basket), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 2; }))
      << subscriber.received() << ", dropped " << subscriber.dropped();
  EXPECT_EQ(nodeOf<SizedCollectNode>(receiver, "collector").received(),
            (std::vector<std::string>{"AAPL/0 500 5", "legs AAPL/0 200 2 MSFT/1 300 3"}));
  EXPECT_EQ(subscriber.translated(), 2u);
}

// A symbol sent partly filled, then filled with a SymbolIdOf: sent again after the symbol it names
TEST(NetSymbolId, SymbolFilledLater) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp);
    ASSERT_TRUE(link.connected);
    Engine &sender = *link.sender;
    SymbolTable<XLinkSym> links = sender.getSymbolTable<XLinkSym>();
    const SymbolId b = sender.getSymbolTable<XNodeSym>().getIndex(XNodeSym{.h = MainSymbol::of("B")}); // its name only
    EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = XNodeSym::Id(b)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
    SymbolTable<XLinkSym> ours = link.receiver->getSymbolTable<XLinkSym>();
    const SymbolId ourB = link.collector().hopsReceived().at(0).id;
    EXPECT_EQ(linkName(*link.receiver, XNodeSym::Id(ourB)), "B");
    EXPECT_FALSE(ours.filled(ourB));

    const SymbolId c = links.getIndex(XLinkSym{.h = {MainSymbol::of("C")}});
    links.getIndex(XLinkSym{.h = {MainSymbol::of("B")}, .next = XNodeSym::Id(c)}); // fills B
    EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = XNodeSym::Id(b)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 2; }));
    EXPECT_TRUE(ours.filled(ourB));
    EXPECT_EQ(linkName(*link.receiver, ours.at(ourB).next), "C");
    EXPECT_NE(ours.at(ourB).next.id, c) << "our ID";
  }
}

// Symbols that name each other: the one sent first names none, it can't wait for the other
TEST(NetSymbolId, Cycle) {
  Link link(true);
  ASSERT_TRUE(link.connected);
  Engine &sender = *link.sender;
  SymbolTable<XLinkSym> links = sender.getSymbolTable<XLinkSym>();
  const SymbolId a = sender.getSymbolTable<XNodeSym>().getIndex(XNodeSym{.h = MainSymbol::of("A")});
  const SymbolId b = links.getIndex(XLinkSym{.h = {MainSymbol::of("B")}, .next = XNodeSym::Id(a)});
  links.getIndex(XLinkSym{.h = {MainSymbol::of("A")}, .next = XNodeSym::Id(b)});
  EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = XNodeSym::Id(a)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
  SymbolTable<XLinkSym> ours = link.receiver->getSymbolTable<XLinkSym>();
  const XNodeSym::Id ourA = link.collector().hopsReceived().at(0);
  EXPECT_EQ(linkName(*link.receiver, ourA), "A");
  EXPECT_EQ(linkName(*link.receiver, ours.at(ourA.id).next), "B");
  EXPECT_EQ(ours.at(ours.at(ourA.id).next.id).next.id, UndefinedSymbol) << "B was sent before A";
}

// A long chain of symbols, each naming the one before: sent from its end, without recursion
TEST(NetSymbolId, LongChain) {
  Link link(true);
  ASSERT_TRUE(link.connected);
  SymbolTable<XLinkSym> links = link.sender->getSymbolTable<XLinkSym>();
  XNodeSym::Id previous = XNodeSym::Id();
  for (uint64_t i = 0; i < Links; ++i) {
    const std::string name = "L" + std::to_string(i);
    previous = XNodeSym::Id(links.getIndex(XLinkSym{.h = {MainSymbol::of(name.c_str())}, .next = previous}));
  }
  EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = previous}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return link.received() == 1; }, 20000ms));
  SymbolTable<XLinkSym> ours = link.receiver->getSymbolTable<XLinkSym>();
  XNodeSym::Id at = link.collector().hopsReceived().at(0);
  uint64_t count = 0;
  for (; at.id != UndefinedSymbol && count <= Links; ++count) {
    const std::string name = "L" + std::to_string(Links - 1 - count);
    ASSERT_EQ(linkName(*link.receiver, at), name);
    at = ours.at(at.id).next;
  }
  EXPECT_EQ(count, Links);
}

// A message whose SymbolIdOf names a symbol the publisher's table doesn't have is dropped; one that the subscriber
// can't map either: a publisher without symbols sends its IDs as they are
TEST(NetSymbolId, Dropped) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp);
    ASSERT_TRUE(link.connected);
    const SymbolId aapl = link.stock(*link.sender, "AAPL");
    XFillMsg fill{};
    fill.qty = 1;
    fill.legs[1] = XStockSym::Id(50); // beyond the symbols of the table, within its capacity
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 2;
    fill.legs[1] = XStockSym::Id(1000); // beyond its capacity
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 3;
    fill.legs[1] = XStockSym::Id(aapl);
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 1 && link.dropped() == 2; }))
        << link.received() << ", dropped " << link.dropped();
    EXPECT_EQ(link.collector().received(), (std::vector<std::string>{"AAPL: 3 - - -,AAPL"}));
  }
  Link without(true, false, true);
  ASSERT_TRUE(without.connected);
  XFillMsg fill{};
  fill.qty = 1;
  EXPECT_EQ(without.feed().fills.publish(UndefinedSymbol, fill), PublishResult::Ok);
  fill.qty = 2;
  fill.stock = XStockSym::Id(without.stock(*without.sender, "AAPL"));
  EXPECT_EQ(without.feed().fills.publish(UndefinedSymbol, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return without.received() == 1 && without.dropped() == 1; }))
      << without.received() << ", dropped " << without.dropped();
  EXPECT_EQ(without.collector().received(), (std::vector<std::string>{"?: 1 - - -,-"}));
}

namespace {

/// For unknownSymbols: the publisher has the stocks AAPL, MSFT and IBM, and the options AAPL C150 and IBM P90 on them;
/// the subscriber has AAPL, and IBM P90 by its name only
struct Unknowns {
  explicit Unknowns(Link &link) : link(link) {
    Engine &sender = *link.sender, &receiver = *link.receiver;
    link.stock(receiver, "AAPL");
    const XOptionSym named{.h = MainSymbol::of("IBM P90")};
    XOptionSym key{};
    EXPECT_NE(
        receiver.getSymbolTable<XOptionSym>().store().internRecord(&named, sizeof(named), &key, sizeof(MainSymbol)),
        UndefinedSymbol);
    aapl = link.stock(sender, "AAPL");
    msft = link.stock(sender, "MSFT");
    SymbolTable<XOptionSym> options = sender.getSymbolTable<XOptionSym>();
    call = XOptionSym::Id(options.getIndex(
        XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = XStockSym::Id(aapl), .strike = 150}));
    put = XOptionSym::Id(options.getIndex(XOptionSym{
        .h = MainSymbol::of("IBM P90"), .underlying = XStockSym::Id(link.stock(sender, "IBM")), .strike = 90}));
  }
  void fill(SymbolId symbol, uint64_t qty, XOptionSym::Id option, SymbolId leg = UndefinedSymbol) {
    XFillMsg msg{};
    msg.qty = qty;
    msg.option = option;
    msg.legs[1] = XStockSym::Id(leg);
    EXPECT_EQ(link.feed().fills.publish(symbol, msg), PublishResult::Ok);
  }
  /// Waits for the subscriber to have read them: published, or dropped for an unknown symbol
  bool read(uint64_t messages) {
    return waitFor([&] { return link.received() + link.unknown() == messages; });
  }

  Link &link;
  SymbolId aapl, msft;
  XOptionSym::Id call, put;
};

} // namespace

// unknownSymbols, of a subscriber whose tables don't have all the symbols of the publisher: add (the default) adds
// them. ignore drops the messages that name one, by their symbol or by a symbol ID field, and fail fails the engine at
// the first. A symbol that names one has UndefinedSymbol there: its message passes.
TEST(NetSymbolId, UnknownSymbols) {
  for (const bool tcp : {true, false}) {
    for (const char *mode : {"add", "ignore", "fail"}) {
      SCOPED_TRACE(std::string(tcp ? "TCP, " : "UDP, ") + mode);
      const bool add = mode == std::string_view("add");
      Link link(tcp, true, true, true, mode);
      ASSERT_TRUE(link.connected);
      Unknowns symbols(link);
      symbols.fill(symbols.aapl, 1, symbols.put); // IBM P90 is known, the stock it names is not
      symbols.fill(symbols.msft, 2, {});
      symbols.fill(symbols.aapl, 3, symbols.call);
      symbols.fill(symbols.aapl, 4, {}, symbols.msft);
      symbols.fill(symbols.aapl, 5, {}, symbols.aapl);
      ASSERT_TRUE(symbols.read(5)) << link.received() << ", unknown " << link.unknown();
      if (add) {
        EXPECT_EQ(link.collector().received(), (std::vector<std::string>{
                                                   "AAPL: 1 - IBM P90/IBM -,-",
                                                   "MSFT: 2 - - -,-",
                                                   "AAPL: 3 - AAPL C150/AAPL -,-",
                                                   "AAPL: 4 - - -,MSFT",
                                                   "AAPL: 5 - - -,AAPL",
                                               }));
      } else {
        EXPECT_EQ(link.collector().received(), (std::vector<std::string>{
                                                   "AAPL: 1 - IBM P90/- -,-",
                                                   "AAPL: 5 - - -,AAPL",
                                               }));
        Engine &ours = *link.receiver;
        EXPECT_EQ(ours.getSymbolTable<XStockSym>().find(XStockSym{.h = MainSymbol::of("MSFT")}), UndefinedSymbol);
        EXPECT_EQ(ours.getSymbolTable<XOptionSym>().find(XOptionSym{.h = MainSymbol::of("AAPL C150")}),
                  UndefinedSymbol);
      }
      EXPECT_EQ(link.unknown(), add ? 0u : 3u);
      EXPECT_EQ(link.dropped(), 0u) << "counted apart";
      if (mode == std::string_view("fail")) {
        EXPECT_EQ(link.failures.load(), 1) << "once";
        EXPECT_EQ(link.receiver->failure(),
                  "node in: message Fills of publisher out names the symbol xref.Stock MSFT, which our table "
                  "doesn't have (unknownSymbols: fail)");
      } else {
        EXPECT_EQ(link.failures.load(), 0);
        EXPECT_EQ(link.receiver->failure(), "");
      }
    }
  }
}

// unknownSymbols: fail, at a symbol ID field of the message: the error names it, of its own table
TEST(NetSymbolId, UnknownSymbolOfAField) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp, true, true, true, "fail");
    ASSERT_TRUE(link.connected);
    Unknowns symbols(link);
    symbols.fill(symbols.aapl, 1, symbols.call);
    ASSERT_TRUE(symbols.read(1)) << link.received() << ", unknown " << link.unknown();
    ASSERT_TRUE(waitFor([&] { return link.failures == 1; })) << "counted, then failed";
    EXPECT_EQ(link.receiver->failure(),
              "node in: message Fills of publisher out names the symbol xref.Option AAPL C150, which our table "
              "doesn't have (unknownSymbols: fail)");
  }
}

// A subscriber without symbols gets the publisher's IDs, as for the symbols of the messages
TEST(NetSymbolId, SubscriberWithoutSymbols) {
  Link link(true, true, false);
  ASSERT_TRUE(link.connected);
  const SymbolId aapl = link.stock(*link.sender, "AAPL");
  XFillMsg fill{};
  fill.stock = XStockSym::Id(aapl);
  EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
  std::lock_guard lock(link.collector().mutex);
  EXPECT_EQ(link.collector().lastFill.stock.id, aapl);
}

// A UDP subscriber that starts later gets the tables and their symbols in the next announcement
TEST(NetSymbolId, UdpLateSubscriber) {
  uint16_t port;
  {
    Engine first(registry());
    addTables(first, true);
    first.addNode(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", true)));
    first.start();
    port = nodeOf<UdpSubscriberNode>(first, "in").port();
  }
  Engine sender(registry());
  addTables(sender, false);
  sender.addNode(node("FeedNode", "feed", "feed"));
  ConfigValue out = publisherParams("address", "127.0.0.1:" + std::to_string(port), true);
  out.set("announce", "20ms");
  sender.addNode(node("UdpPublisher", "out", "io", std::move(out)));
  sender.start();
  FeedNode &feed = nodeOf<FeedNode>(sender, "feed");
  const SymbolId aapl =
      sender.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("AAPL"), .currency = 840});
  const SymbolId call = sender.getSymbolTable<XOptionSym>().getIndex(
      XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = XStockSym::Id(aapl)});
  XFillMsg fill{};
  fill.option = XOptionSym::Id(call);
  EXPECT_EQ(feed.fills.publish(UndefinedSymbol, fill), PublishResult::Ok); // nobody receives it
  ASSERT_TRUE(waitFor([&] { return nodeOf<UdpPublisherNode>(sender, "out").sent() == 1; }));

  Engine late(registry());
  addTables(late, true);
  late.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("OTHER")});
  late.addNode(
      node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:" + std::to_string(port), true)));
  late.addNode(node("CollectNode", "collector", "net"));
  late.start();
  auto &in = nodeOf<UdpSubscriberNode>(late, "in");
  ASSERT_TRUE(waitFor([&] {
    EXPECT_EQ(feed.fills.publish(UndefinedSymbol, fill), PublishResult::Ok);
    std::this_thread::sleep_for(5ms);
    return in.received() >= 1;
  }));
  EXPECT_EQ(nodeOf<CollectNode>(late, "collector").received().front(), "?: 0 - AAPL C150/AAPL -,-");
}

// The tables that symbol ID fields name, of the messages and of the symbols, are there at the start
TEST(NetSymbolId, StartErrors) {
  const auto has = [](const std::string &text, std::string_view part) {
    return text.find(part) != std::string::npos ? testing::AssertionSuccess() : testing::AssertionFailure() << text;
  };
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Stock", 4);
    engine.addNode(node("FeedNode", "feed", "feed"));
    engine.addNode(node("TcpPublisher", "out", "io", publisherParams("listen", "127.0.0.1:0", true)));
    EXPECT_TRUE(has(errorOf([&] { engine.start(); }),
                    "tcp publisher out: the symbol ID fields of message Fills go to other processes by the symbols "
                    "they name, and symbol type xref.Option is not activated"));
  }
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Option", 4); // its symbols name stocks
    ConfigValue params = publisherParams("listen", "127.0.0.1:0", true);
    params.set("symbols", "xref.Option");
    EXPECT_TRUE(has(errorOf([&] { engine.addNode(node("TcpPublisher", "out", "io", params)); }),
                    "tcp publisher out: the symbol ID fields of symbol type xref.Option go to other processes by the "
                    "symbols they name, and symbol type xref.Stock is not activated"));
  }
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Stock", 4);
    engine.addSymbolTable("xref.Option", 4);
    engine.addNode(node("TcpSubscriber", "in", "net", subscriberParams("connect", "127.0.0.1:9", true)));
    EXPECT_TRUE(has(errorOf([&] { engine.start(); }),
                    "tcp subscriber in: the symbol ID fields of message Hops come from other processes by the "
                    "symbols they name, and symbol type xref.Node is not activated"));
  }
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Stock", 4);
    for (const char *type : {"TcpSubscriber", "UdpSubscriber"}) {
      SCOPED_TRACE(type);
      const char *addressKey = type == std::string_view("TcpSubscriber") ? "connect" : "address";
      ConfigValue params = subscriberParams(addressKey, "127.0.0.1:9", true);
      params.set("unknownSymbols", "maybe");
      EXPECT_TRUE(has(errorOf([&] { engine.addNode(node(type, "in", "net", params)); }),
                      "unknownSymbols: add (the default), ignore or fail"));
      params.set("unknownSymbols", true);
      EXPECT_TRUE(has(errorOf([&] { engine.addNode(node(type, "in", "net", params)); }),
                      "unknownSymbols: add (the default), ignore or fail"));
      params = subscriberParams(addressKey, "127.0.0.1:9", false);
      params.set("unknownSymbols", "ignore");
      EXPECT_TRUE(has(errorOf([&] { engine.addNode(node(type, "in", "net", params)); }),
                      "unknownSymbols needs symbols: without, the IDs of the publisher's symbols go as they are"));
    }
  }
}

// Before a Hello, nothing says the table of a Symbol frame: it is not read. A UDP subscriber that starts later gets it
// again after the Hello of the next announcement.
TEST(NetSymbolId, SymbolBeforeHello) {
  Engine engine(registry());
  addTables(engine, true);
  engine.addNode(node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", true)));
  engine.start();
  const uint16_t port = nodeOf<UdpSubscriberNode>(engine, "in").port();
  const nntest::TestSocket udp = nntest::TestSocket::udp();
  const RecordInfo &info = symInfo<XStockSym>();
  const XStockSym early{.h = MainSymbol::of("EARLY")}, late{.h = MainSymbol::of("LATE")};
  std::string datagram;
  wire::appendSymbol(datagram, 0, info, &early, sizeof(early));
  udp.sendTo(datagram, port);
  datagram.clear();
  wire::appendHello(datagram, 7, "test", 0, symbolLevels(info), identityLevel(info));
  wire::appendSymbol(datagram, 1, info, &late, sizeof(late));
  udp.sendTo(datagram, port);
  SymbolTable<XStockSym> stocks = engine.getSymbolTable<XStockSym>();
  ASSERT_TRUE(waitFor([&] { return stocks.find(XStockSym{.h = late.h}) != UndefinedSymbol; }));
  EXPECT_EQ(stocks.find(XStockSym{.h = early.h}), UndefinedSymbol) << "read in order: before LATE";
}

// The symbols of the messages name symbols of another table: the Name frame gives the fields of their table too
TEST(NetSymbolId, MessageSymbolsWithRefs) {
  Engine sender(registry()), receiver(registry());
  addTables(sender, false);
  addTables(receiver, true);
  receiver.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("OTHER")});
  sender.addNode(node("FeedNode", "feed", "feed"));
  ConfigValue out = ConfigValue::map();
  out.set("listen", "127.0.0.1:0");
  out.set("messages", strings({"Quotes"}));
  out.set("symbols", "xref.Option");
  sender.addNode(node("TcpPublisher", "out", "io", std::move(out)));
  sender.start();
  auto &publisher = nodeOf<TcpPublisherNode>(sender, "out");
  ConfigValue in = ConfigValue::map();
  in.set("connect", "127.0.0.1:" + std::to_string(publisher.port()));
  in.set("messages", ConfigValue::map()).set("Quotes", "xref.Quote");
  in.set("symbols", "xref.Option");
  receiver.addNode(node("TcpSubscriber", "in", "net", std::move(in)));
  receiver.start();
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver, "in");
  ASSERT_TRUE(waitFor([&] { return subscriber.connected() && publisher.clients() == 1; }));

  const SymbolId aapl =
      sender.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("AAPL"), .currency = 840});
  const SymbolId call = sender.getSymbolTable<XOptionSym>().getIndex(
      XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = XStockSym::Id(aapl), .strike = 150});
  EXPECT_EQ(nodeOf<FeedNode>(sender, "feed").quotes.publish(call, XQuoteMsg{.price = 7}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 1; }));
  SymbolTable<XOptionSym> options = receiver.getSymbolTable<XOptionSym>();
  const SymbolId ours = options.find(XOptionSym{.h = MainSymbol::of("AAPL C150")});
  ASSERT_NE(ours, UndefinedSymbol);
  const XStockSym *underlying = receiver.getSymbolTable<XStockSym>().get(options.at(ours).underlying.id);
  ASSERT_NE(underlying, nullptr);
  EXPECT_EQ(underlying->h.nameView(), "AAPL");
  EXPECT_EQ(underlying->currency, 840u);
  EXPECT_NE(options.at(ours).underlying.id, aapl) << "our ID";
}

// The messages' symbols are weekly options, their fields name options: a type the table of the messages' symbols is
// derived from. The options don't go into the weekly options. An older subscriber reads every Symbol frame as one of
// the messages' symbols, if its type is ours or one of our parents: the options come in Symbol frames of another type,
// that it skips.
TEST(NetSymbolId, MessageSymbolsOfADerivedType) {
  Engine sender(registry()), receiver(registry());
  addTables(sender, true);
  addTables(receiver, true);
  receiver.getSymbolTable<XWeeklySym>().getIndex(XWeeklySym{.h = {.h = MainSymbol::of("OTHER")}});
  receiver.getSymbolTable<XOptionSym>().getIndex(XOptionSym{.h = MainSymbol::of("OTHER")});
  sender.addNode(node("WeeklyFeedNode", "feed", "feed"));
  ConfigValue out = ConfigValue::map();
  out.set("listen", "127.0.0.1:0");
  out.set("messages", strings({"WeeklyFills"}));
  out.set("symbols", "xref.Weekly");
  sender.addNode(node("TcpPublisher", "out", "io", std::move(out)));
  sender.start();
  auto &publisher = nodeOf<TcpPublisherNode>(sender, "out");
  ConfigValue in = ConfigValue::map();
  in.set("connect", "127.0.0.1:" + std::to_string(publisher.port()));
  in.set("messages", ConfigValue::map()).set("WeeklyFills", "xref.Fill");
  in.set("symbols", "xref.Weekly");
  receiver.addNode(node("TcpSubscriber", "in", "net", std::move(in)));
  receiver.addNode(node("WeeklyCollectNode", "collector", "net"));
  receiver.start();
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver, "in");
  ASSERT_TRUE(waitFor([&] { return subscriber.connected() && publisher.clients() == 1; }));

  // The same indexes in the publisher's two tables
  SymbolTable<XWeeklySym> weekly = sender.getSymbolTable<XWeeklySym>();
  SymbolTable<XOptionSym> options = sender.getSymbolTable<XOptionSym>();
  const SymbolId w0 = weekly.getIndex(XWeeklySym{.h = {.h = MainSymbol::of("W0")}, .expiry = 1});
  const SymbolId w1 = weekly.getIndex(XWeeklySym{.h = {.h = MainSymbol::of("W1")}, .expiry = 2});
  const SymbolId o0 = options.getIndex(XOptionSym{.h = MainSymbol::of("O0"), .strike = 10});
  const SymbolId o1 = options.getIndex(XOptionSym{.h = MainSymbol::of("O1"), .strike = 11});
  ASSERT_EQ(w0, o0);
  WeeklyFeedNode &feed = nodeOf<WeeklyFeedNode>(sender, "feed");
  EXPECT_EQ(feed.fills.publish(w1, XFillMsg{.qty = 1, .option = XOptionSym::Id(o0)}), PublishResult::Ok);
  EXPECT_EQ(feed.fills.publish(w0, XFillMsg{.qty = 2, .option = XOptionSym::Id(o1)}), PublishResult::Ok);
  auto &collector = nodeOf<WeeklyCollectNode>(receiver, "collector");
  ASSERT_TRUE(waitFor([&] { return collector.received().size() == 2; }));
  EXPECT_EQ(collector.received(), (std::vector<std::string>{"W1 O0", "W0 O1"}));
  EXPECT_EQ(receiver.getSymbolTable<XWeeklySym>().size(), 3u) << "OTHER, W1, W0";
  EXPECT_EQ(subscriber.dropped(), 0u);
}

namespace {

/// The publisher's version of a tick names no symbol, the subscriber's a stock
struct XTickMsg {
  NN_MSG("xref.Tick", 1)
  uint64_t qty;
  NN_FIELDS(XTickMsg, qty)
};
struct XTickV2Msg {
  NN_MSG("xref.Tick", 2)
  uint64_t qty;
  XStockSym::Id stock;
  NN_FIELDS(XTickV2Msg, qty, stock)
};
/// The publisher's version of an order names a stock. The subscriber's names a hedge too, and the stock quoted, which
/// upgrade() copies.
struct XOrderMsg {
  NN_MSG("xref.Order", 1)
  uint64_t qty;
  XStockSym::Id stock;
  NN_FIELDS(XOrderMsg, qty, stock)
};
struct XOrderV2Msg {
  NN_MSG("xref.Order", 2)
  uint64_t qty;
  XStockSym::Id stock;
  XStockSym::Id hedge;
  XStockSym::Id quoted;
  NN_FIELDS(XOrderV2Msg, qty, stock, hedge, quoted)

  void upgrade(uint32_t) { quoted = stock; }
};

/// The element of the subscriber's version 2 of a basket: one more field
struct XLegV2 {
  XStockSym::Id stock;
  int64_t qty;
  XStockSym::Id hedge;
  NN_FIELDS(XLegV2, stock, qty, hedge)
};
struct XBasketV2Msg {
  NN_VMSG("xref.Basket", 2, (XLegV2, legs))
  uint64_t id;
  NN_FIELDS(XBasketV2Msg, id)
};

/// Publishes Ticks, Orders and Baskets in the older versions. One version of each type: an engine publishes the newest
/// that its registry has.
class OrderFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    ticks = registerMsg<XTickMsg, NoSymbol>("Ticks");
    orders = registerMsg<XOrderMsg, XStockSym>("Orders");
    baskets = registerMsg<XBasketMsg, XStockSym>("Baskets", std::array<uint32_t, 1>{4});
  }
  Publisher ticks, orders, baskets;
};

/// Receives them in the newer versions
class OrderCollectNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<XTickV2Msg, NoSymbol, &OrderCollectNode::onTick>(*this, "Ticks");
    engine().subscribeMsg<XOrderV2Msg, XStockSym, &OrderCollectNode::onOrder>(*this, "Orders");
    engine().subscribeMsg<XBasketV2Msg, XStockSym, &OrderCollectNode::onBasket>(*this, "Baskets");
  }
  void onTick(SymbolId, const XTickV2Msg &msg) {
    std::lock_guard lock(mutex);
    ticks.push_back(msg);
  }
  void onOrder(SymbolId, const XOrderV2Msg &msg) {
    std::lock_guard lock(mutex);
    orders.push_back(msg);
  }
  void onBasket(SymbolId, const XBasketV2Msg &msg) {
    std::lock_guard lock(mutex);
    legs.clear();
    for (const XLegV2 &leg : msg.legs()) {
      legs.push_back(leg);
    }
  }
  std::mutex mutex;
  std::vector<XTickV2Msg> ticks;
  std::vector<XOrderV2Msg> orders;
  std::vector<XLegV2> legs;
};

/// The publisher's versions, or the subscriber's
Registry versionRegistry(bool newer) {
  Registry r;
  r.addSymbol<XStockSym>();
  r.addSymbol<XOptionSym>();
  r.addSymbol<XLinkSym>();
  r.addSymbol<XWeeklySym>();
  if (newer) {
    r.addMessage<XTickV2Msg>();
    r.addMessage<XOrderV2Msg>();
    r.addMessage<XBasketV2Msg>();
  } else {
    r.addMessage<XTickMsg>();
    r.addMessage<XOrderMsg>();
    r.addMessage<XBasketMsg>();
  }
  r.addNode("OrderFeedNode", nodeFactory<OrderFeedNode>());
  r.addNode("OrderCollectNode", nodeFactory<OrderCollectNode>());
  return r;
}

} // namespace

// The fields of a record converted from an older version: only those that version has
TEST(SymbolIdPlaces, OfAnOlderVersion) {
  const std::vector<detail::SymbolIdPlace> tick = detail::symbolIdPlaces(msgInfo<XTickV2Msg>());
  EXPECT_FALSE(detail::hasSymbolIds(msgInfo<XTickV2Msg>(), tick, sizeof(XTickMsg)));
  EXPECT_TRUE(detail::hasSymbolIds(msgInfo<XTickV2Msg>(), tick, sizeof(XTickV2Msg)));
  const std::vector<detail::SymbolIdPlace> order = detail::symbolIdPlaces(msgInfo<XOrderV2Msg>());
  EXPECT_TRUE(detail::hasSymbolIds(msgInfo<XOrderV2Msg>(), order, sizeof(XOrderMsg)));
  const std::vector<detail::SymbolIdPlace> basket = detail::symbolIdPlaces(msgInfo<XBasketV2Msg>());
  ASSERT_EQ(basket.size(), 2u);
  EXPECT_TRUE(detail::hasSymbolIds(msgInfo<XBasketV2Msg>(), basket, sizeof(XBasketMsg))) << "its elements may";
  const uint32_t dimsEnd = msgInfo<XBasketV2Msg>().dimsOffset + uint32_t(sizeof(Dim));
  EXPECT_TRUE(detail::hasSymbolIds(msgInfo<XBasketV2Msg>(), basket, dimsEnd));
  EXPECT_FALSE(detail::hasSymbolIds(msgInfo<XBasketV2Msg>(), basket, dimsEnd - 1)) << "it ends in the descriptors";

  MsgBuffer<XBasketMsg> older(4);
  *older->legs().push() = {XStockSym::Id(3), 1};
  *older->legs().push() = {XStockSym::Id(5), 2};
  MsgBuffer<XBasketV2Msg> converted(4);
  convertRecord(sizeof(XBasketMsg), msgInfo<XBasketV2Msg>(), older.get(), converted.get());
  std::vector<std::pair<size_t, uint64_t>> values;
  detail::forEachConvertedSymbolId(msgInfo<XBasketV2Msg>(), basket, converted.get(), older.get(),
                                    uint32_t(sizeof(XBasketMsg)),
                                    [&](size_t place, uint64_t &value) { values.emplace_back(place, value); });
  EXPECT_EQ(values, (std::vector<std::pair<size_t, uint64_t>>{{0, 3}, {0, 5}})) << "not the hedges";
  values.clear();
  detail::forEachConvertedSymbolId(msgInfo<XBasketV2Msg>(), basket, converted.get(), older.get(), dimsEnd,
                                    [&](size_t place, uint64_t &value) { values.emplace_back(place, value); });
  EXPECT_EQ(values, (std::vector<std::pair<size_t, uint64_t>>{{0, 3}, {0, 5}})) << "a struct that ends with them";
  values.clear();
  std::vector<std::byte> cut(dimsEnd - 1); // a struct that ends in the descriptors: they are not read (ASan)
  std::memcpy(cut.data(), older.get(), cut.size());
  detail::forEachConvertedSymbolId(msgInfo<XBasketV2Msg>(), basket, converted.get(), cut.data(), dimsEnd - 1,
                                    [&](size_t place, uint64_t &value) { values.emplace_back(place, value); });
  EXPECT_TRUE(values.empty()) << "no descriptors, no elements";

  // Elements that have all the fields (a record of the same version): all of them
  converted->legs()[1].hedge = XStockSym::Id(7);
  MsgBuffer<XBasketV2Msg> same(4);
  convertRecord(sizeof(XBasketV2Msg), msgInfo<XBasketV2Msg>(), converted.get(), same.get());
  values.clear();
  detail::forEachConvertedSymbolId(msgInfo<XBasketV2Msg>(), basket, same.get(), converted.get(),
                                    uint32_t(sizeof(XBasketV2Msg)),
                                    [&](size_t place, uint64_t &value) { values.emplace_back(place, value); });
  EXPECT_EQ(values, (std::vector<std::pair<size_t, uint64_t>>{{0, 3}, {0, 5}, {1, UndefinedSymbol}, {1, 7}}))
      << "the default of the hedge that the older version didn't have";
}

// Fields of our version of a message that the publisher's older version doesn't have, in its struct and in the elements
// of its arrays: they get their defaults (UndefinedSymbol), or the value of upgrade(), which sees our IDs (issue #87).
// A version without any of the fields is no error.
TEST(NetSymbolId, FieldsOfANewerVersion) {
  // The subscriber's logger writes to a file
  const std::filesystem::path file =
      std::filesystem::temp_directory_path() / ("nn_older_" + std::to_string(nntest::processId()) + ".log");
  native::log::Options options;
  options.file = file.string();
  native::log::setup(options);
  native::log::Logger *logger = native::log::logger("older");
  native::log::setup(native::log::Options{});
  static Registry older = versionRegistry(false);
  static Registry newer = versionRegistry(true);
  Engine sender(older);
  addTables(sender, false);
  sender.addNode(node("OrderFeedNode", "feed", "feed"));
  ConfigValue out = ConfigValue::map();
  out.set("listen", "127.0.0.1:0");
  out.set("messages", strings({"Ticks", "Orders", "Baskets"}));
  out.set("symbols", "xref.Stock");
  sender.addNode(node("TcpPublisher", "out", "io", std::move(out)));
  sender.start();
  auto &publisher = nodeOf<TcpPublisherNode>(sender, "out");
  Engine receiver(newer);
  addTables(receiver, true);
  receiver.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("OTHER")}); // our IDs differ
  ConfigValue in = ConfigValue::map();
  in.set("connect", "127.0.0.1:" + std::to_string(publisher.port()));
  ConfigValue &messages = in.set("messages", ConfigValue::map());
  messages.set("Ticks", "xref.Tick");
  messages.set("Orders", "xref.Order");
  ConfigValue &basket = messages.set("Baskets", ConfigValue::map());
  basket.set("type", "xref.Basket");
  basket.set("capacities", ConfigValue::list()).push(int64_t(4));
  in.set("symbols", "xref.Stock");
  receiver.addNode(node("TcpSubscriber", "older", "net", std::move(in)));
  receiver.addNode(node("OrderCollectNode", "collector", "net"));
  receiver.start();
  auto &subscriber = nodeOf<TcpSubscriberNode>(receiver, "older");
  ASSERT_TRUE(waitFor([&] { return subscriber.connected() && publisher.clients() == 1; }));

  const SymbolId aapl = sender.getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("AAPL")});
  ASSERT_EQ(aapl, 0u) << "0, as the fields that the conversion adds";
  auto &feed = nodeOf<OrderFeedNode>(sender, "feed");
  EXPECT_EQ(feed.ticks.publish(UndefinedSymbol, XTickMsg{.qty = 5}), PublishResult::Ok);
  EXPECT_EQ(feed.orders.publish(aapl, XOrderMsg{.qty = 6, .stock = XStockSym::Id(aapl)}), PublishResult::Ok);
  MsgBuffer<XBasketMsg> legs(4);
  legs->id = 7;
  *legs->legs().push() = {XStockSym::Id(aapl), 10};
  EXPECT_EQ(feed.baskets.publish(aapl, *legs), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() + subscriber.dropped() == 3; }));
  EXPECT_EQ(subscriber.dropped(), 0u);
  EXPECT_EQ(subscriber.received(), 3u);
  const SymbolId ours = receiver.getSymbolTable<XStockSym>().find(XStockSym{.h = MainSymbol::of("AAPL")});
  ASSERT_NE(ours, 0u);
  auto &collector = nodeOf<OrderCollectNode>(receiver, "collector");
  std::lock_guard lock(collector.mutex);
  // The publisher's tick has none of the fields
  ASSERT_EQ(collector.ticks.size(), 1u);
  EXPECT_EQ(collector.ticks[0].qty, 5u);
  EXPECT_EQ(collector.ticks[0].stock.id, UndefinedSymbol);
  // Its order: the stock is ours, which upgrade() copies; the hedge gets its default, not the ID 0
  ASSERT_EQ(collector.orders.size(), 1u);
  EXPECT_EQ(collector.orders[0].stock.id, ours);
  EXPECT_EQ(collector.orders[0].quoted.id, ours);
  EXPECT_EQ(collector.orders[0].hedge.id, UndefinedSymbol);
  ASSERT_EQ(collector.legs.size(), 1u);
  EXPECT_EQ(collector.legs[0].stock.id, ours);
  EXPECT_EQ(collector.legs[0].qty, 10);
  EXPECT_EQ(collector.legs[0].hedge.id, UndefinedSymbol);

  native::log::flush(logger);
  std::stringstream text;
  text << std::ifstream(file).rdbuf();
  EXPECT_NE(text.str().find("tcp subscriber older: publisher out"), std::string::npos) << text.str();
  EXPECT_EQ(text.str().find("comes without the tables"), std::string::npos) << text.str();
  std::filesystem::remove(file);
}
