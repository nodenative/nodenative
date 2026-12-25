// SymbolRef fields between processes: the IDs of the publisher's tables become the subscriber's, in the messages and
// in the symbols that name other symbols
#include "../TestPlatform.hpp"
#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/RecordText.hpp>
#include <native/engine/Registry.hpp>

#include <array>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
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
  SymbolRef<XStockSym> underlying;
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
  SymbolRef<XNodeSym> next; // in the table of links: the only one of a type derived from XNodeSym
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
  SymbolRef<XStockSym> stock;
  SymbolRef<XOptionSym> option;
  SymbolRef<XStockSym> legs[2];
  NN_FIELDS(XFillMsg, qty, stock, option, legs)
};

struct XLeg {
  SymbolRef<XStockSym> stock;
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
  SymbolRef<XNodeSym> at;
  NN_FIELDS(XHopMsg, at)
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
  std::string stock(SymbolRef<XStockSym> ref) { return ref ? stock(ref.id()) : "-"; }
  std::string option(SymbolRef<XOptionSym> ref) {
    if (!ref) {
      return "-";
    }
    const XOptionSym *found = engine().getSymbolTable<XOptionSym>().get(ref.id());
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
  std::vector<SymbolRef<XNodeSym>> hopsReceived() {
    std::lock_guard lock(mutex);
    return hops;
  }

  std::mutex mutex;
  std::vector<std::string> texts;
  std::vector<SymbolRef<XNodeSym>> hops;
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
    const XOptionSym *option = msg.option ? engine().getSymbolTable<XOptionSym>().get(msg.option.id()) : nullptr;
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

/// A publishing process and a subscribing one, connected. The subscriber's tables have another symbol first: the IDs
/// differ.
struct Link {
  explicit Link(bool tcp, bool publisherSymbols = true, bool subscriberSymbols = true) {
    sender.emplace(registry());
    receiver.emplace(registry());
    addTables(*sender, false);
    addTables(*receiver, true);
    receiver->getSymbolTable<XStockSym>().getIndex(XStockSym{.h = MainSymbol::of("OTHER")});
    receiver->getSymbolTable<XOptionSym>().getIndex(XOptionSym{.h = MainSymbol::of("OTHER")});
    receiver->getSymbolTable<XLinkSym>().getIndex(XLinkSym{.h = {MainSymbol::of("OTHER")}});
    sender->addNode(node("FeedNode", "feed", "feed"));
    if (tcp) {
      sender->addNode(node("TcpPublisher", "out", "io", publisherParams("listen", "127.0.0.1:0", publisherSymbols)));
      sender->start();
      auto &publisher = nodeOf<TcpPublisherNode>(*sender, "out");
      receiver->addNode(
          node("TcpSubscriber", "in", "net",
               subscriberParams("connect", "127.0.0.1:" + std::to_string(publisher.port()), subscriberSymbols)));
      receiver->addNode(node("CollectNode", "collector", "net"));
      receiver->start();
      auto &subscriber = nodeOf<TcpSubscriberNode>(*receiver, "in");
      connected = waitFor([&] { return subscriber.connected() && publisher.clients() == 1; });
      received = [&subscriber] { return subscriber.received(); };
      dropped = [&subscriber] { return subscriber.dropped(); };
    } else {
      receiver->addNode(
          node("UdpSubscriber", "in", "net", subscriberParams("address", "127.0.0.1:0", subscriberSymbols)));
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
  std::function<uint64_t()> received, dropped;
  bool connected = false;
};

std::string linkName(Engine &engine, SymbolRef<XNodeSym> ref) {
  const XLinkSym *link = engine.getSymbolTable<XLinkSym>().get(ref.id());
  return link == nullptr ? "?" : std::string(link->h.h.nameView());
}

} // namespace

// The places of the SymbolRef fields: in the struct, in a fixed array, in the elements of an array
TEST(SymbolRefPlaces, OfARecord) {
  const std::vector<detail::SymbolRefPlace> fill = detail::symbolRefPlaces(msgInfo<XFillMsg>());
  ASSERT_EQ(fill.size(), 3u);
  EXPECT_EQ(fill[0].offset, offsetof(XFillMsg, stock));
  EXPECT_EQ(fill[0].count, 1u);
  EXPECT_EQ(fill[0].dim, -1);
  EXPECT_EQ(fill[0].symbols, &symInfo<XStockSym>());
  EXPECT_EQ(fill[1].offset, offsetof(XFillMsg, option));
  EXPECT_EQ(fill[1].symbols, &symInfo<XOptionSym>());
  EXPECT_EQ(fill[2].offset, offsetof(XFillMsg, legs));
  EXPECT_EQ(fill[2].count, 2u);
  const std::vector<detail::SymbolRefPlace> basket = detail::symbolRefPlaces(msgInfo<XBasketMsg>());
  ASSERT_EQ(basket.size(), 1u);
  EXPECT_EQ(basket[0].offset, offsetof(XLeg, stock));
  EXPECT_EQ(basket[0].dim, 0);
  EXPECT_TRUE(detail::symbolRefPlaces(symInfo<XStockSym>()).empty());
  const std::vector<detail::SymbolRefPlace> link = detail::symbolRefPlaces(symInfo<XLinkSym>());
  ASSERT_EQ(link.size(), 1u);
  EXPECT_EQ(link[0].offset, offsetof(XLinkSym, next));
  EXPECT_EQ(link[0].symbols, &symInfo<XNodeSym>());

  // Each value, in the elements too; none beyond the bytes read
  MsgBuffer<XBasketMsg> buffer(4);
  *buffer->legs().push() = {SymbolRef<XStockSym>::of(3), 1};
  *buffer->legs().push() = {SymbolRef<XStockSym>::of(5), 2};
  std::vector<uint64_t> values;
  detail::forEachSymbolRef(msgInfo<XBasketMsg>(), basket, static_cast<void *>(buffer.get()),
                           uint32_t(sizeof(XBasketMsg)), [&](size_t place, uint64_t &value) {
                             EXPECT_EQ(place, 0u);
                             values.push_back(value);
                             value += 10;
                           });
  EXPECT_EQ(values, (std::vector<uint64_t>{4, 6}));
  EXPECT_EQ(buffer->legs()[1].stock.id(), 15u) << "written";
  values.clear();
  detail::forEachSymbolRef(msgInfo<XBasketMsg>(), basket, static_cast<const void *>(buffer.get()), 8,
                           [&](size_t, const uint64_t &value) { values.push_back(value); });
  EXPECT_TRUE(values.empty()) << "the descriptors of the arrays are beyond the bytes read";
  XFillMsg fill2{};
  fill2.legs[1] = SymbolRef<XStockSym>::of(7);
  detail::forEachSymbolRef(msgInfo<XFillMsg>(), fill, static_cast<const void *>(&fill2),
                           uint32_t(offsetof(XFillMsg, legs) + 8),
                           [&](size_t, const uint64_t &value) { values.push_back(value); });
  EXPECT_EQ(values, (std::vector<uint64_t>{0, 0})) << "the legs end beyond the bytes read";
}

// The Name frame says the tables of the SymbolRef fields; one without them reads as before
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
  EXPECT_EQ(error, "Name frame: SymbolRef field 0 has table 2 of 2, array -1 of 0");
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
  EXPECT_EQ(error.substr(0, 31), "Name frame with 4097 SymbolRef ");
  set(offsetof(wire::NameRefs, count), uint32_t(2));
  EXPECT_TRUE(read(0, name, error)) << error;
}

// The fields of a message name the subscriber's symbols: in the struct, in a fixed array, in the elements of an
// array, in the table of the messages' symbols and in another one; a symbol that names another one comes after it.
// Two tables of the subscriber read the publisher's options (options, and weekly options derived from them): the
// option's field decides.
TEST(NetSymbolRef, Translated) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp);
    ASSERT_TRUE(link.connected);
    Engine &sender = *link.sender;
    const SymbolId aapl = link.stock(sender, "AAPL"), msft = link.stock(sender, "MSFT");
    const SymbolId call = sender.getSymbolTable<XOptionSym>().getIndex(
        XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = SymbolRef<XStockSym>::of(aapl), .strike = 150});
    link.stock(sender, "IBM"); // named by the option of the second fill only
    const SymbolId put = sender.getSymbolTable<XOptionSym>().getIndex(
        XOptionSym{.h = MainSymbol::of("IBM P90"), .underlying = SymbolRef<XStockSym>::of(link.stock(sender, "IBM"))});

    XFillMsg fill{};
    fill.qty = 1;
    fill.stock = SymbolRef<XStockSym>::of(msft);
    fill.option = SymbolRef<XOptionSym>::of(call);
    fill.legs[0] = SymbolRef<XStockSym>::of(aapl);
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 2;
    fill.stock = SymbolRef<XStockSym>::none();
    fill.option = SymbolRef<XOptionSym>::of(put);
    fill.legs[1] = SymbolRef<XStockSym>::of(msft);
    EXPECT_EQ(link.feed().fills.publish(msft, fill), PublishResult::Ok);
    MsgBuffer<XBasketMsg> basket(4);
    basket->id = 7;
    *basket->legs().push() = {SymbolRef<XStockSym>::of(msft), 10};
    *basket->legs().push() = {SymbolRef<XStockSym>::none(), 20};
    *basket->legs().push() = {SymbolRef<XStockSym>::of(aapl), 30};
    EXPECT_EQ(link.feed().baskets.publish(aapl, *basket), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 3; })) << link.received() << ", dropped " << link.dropped();
    EXPECT_EQ(link.collector().received(), (std::vector<std::string>{
                                               "AAPL: 1 MSFT AAPL C150/AAPL AAPL,-",
                                               "MSFT: 2 - IBM P90/IBM AAPL,MSFT",
                                               "AAPL: basket 7 MSFTx10 -x20 AAPLx30",
                                           }));
    EXPECT_EQ(link.dropped(), 0u);
    EXPECT_EQ(link.receiver->getSymbolTable<XWeeklySym>().size(), 0u);
    // Our IDs, not the publisher's
    SymbolTable<XStockSym> ours = link.receiver->getSymbolTable<XStockSym>();
    std::lock_guard lock(link.collector().mutex);
    EXPECT_EQ(link.collector().lastFill.legs[1].id(), ours.find(XStockSym{.h = MainSymbol::of("MSFT")}));
    EXPECT_NE(link.collector().lastFill.legs[1].id(), msft);
  }
}

// A symbol sent partly filled, then filled with a SymbolRef: sent again after the symbol it names
TEST(NetSymbolRef, SymbolFilledLater) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp);
    ASSERT_TRUE(link.connected);
    Engine &sender = *link.sender;
    SymbolTable<XLinkSym> links = sender.getSymbolTable<XLinkSym>();
    const SymbolId b = sender.getSymbolTable<XNodeSym>().getIndex(XNodeSym{.h = MainSymbol::of("B")}); // its name only
    EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = SymbolRef<XNodeSym>::of(b)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
    SymbolTable<XLinkSym> ours = link.receiver->getSymbolTable<XLinkSym>();
    const SymbolId ourB = link.collector().hopsReceived().at(0).id();
    EXPECT_EQ(linkName(*link.receiver, SymbolRef<XNodeSym>::of(ourB)), "B");
    EXPECT_FALSE(ours.filled(ourB));

    const SymbolId c = links.getIndex(XLinkSym{.h = {MainSymbol::of("C")}});
    links.getIndex(XLinkSym{.h = {MainSymbol::of("B")}, .next = SymbolRef<XNodeSym>::of(c)}); // fills B
    EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = SymbolRef<XNodeSym>::of(b)}), PublishResult::Ok);
    ASSERT_TRUE(waitFor([&] { return link.received() == 2; }));
    EXPECT_TRUE(ours.filled(ourB));
    EXPECT_EQ(linkName(*link.receiver, ours.at(ourB).next), "C");
    EXPECT_NE(ours.at(ourB).next.id(), c) << "our ID";
  }
}

// Symbols that name each other: the one sent first names none, it can't wait for the other
TEST(NetSymbolRef, Cycle) {
  Link link(true);
  ASSERT_TRUE(link.connected);
  Engine &sender = *link.sender;
  SymbolTable<XLinkSym> links = sender.getSymbolTable<XLinkSym>();
  const SymbolId a = sender.getSymbolTable<XNodeSym>().getIndex(XNodeSym{.h = MainSymbol::of("A")});
  const SymbolId b = links.getIndex(XLinkSym{.h = {MainSymbol::of("B")}, .next = SymbolRef<XNodeSym>::of(a)});
  links.getIndex(XLinkSym{.h = {MainSymbol::of("A")}, .next = SymbolRef<XNodeSym>::of(b)});
  EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = SymbolRef<XNodeSym>::of(a)}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
  SymbolTable<XLinkSym> ours = link.receiver->getSymbolTable<XLinkSym>();
  const SymbolRef<XNodeSym> ourA = link.collector().hopsReceived().at(0);
  EXPECT_EQ(linkName(*link.receiver, ourA), "A");
  EXPECT_EQ(linkName(*link.receiver, ours.at(ourA.id()).next), "B");
  EXPECT_FALSE(ours.at(ours.at(ourA.id()).next.id()).next) << "B was sent before A";
}

// A long chain of symbols, each naming the one before: sent from its end, without recursion
TEST(NetSymbolRef, LongChain) {
  Link link(true);
  ASSERT_TRUE(link.connected);
  SymbolTable<XLinkSym> links = link.sender->getSymbolTable<XLinkSym>();
  SymbolRef<XNodeSym> previous = SymbolRef<XNodeSym>::none();
  for (uint64_t i = 0; i < Links; ++i) {
    const std::string name = "L" + std::to_string(i);
    previous = SymbolRef<XNodeSym>::of(links.getIndex(XLinkSym{.h = {MainSymbol::of(name.c_str())}, .next = previous}));
  }
  EXPECT_EQ(link.feed().hops.publish(UndefinedSymbol, XHopMsg{.at = previous}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return link.received() == 1; }, 20000ms));
  SymbolTable<XLinkSym> ours = link.receiver->getSymbolTable<XLinkSym>();
  SymbolRef<XNodeSym> at = link.collector().hopsReceived().at(0);
  uint64_t count = 0;
  for (; at && count <= Links; ++count) {
    const std::string name = "L" + std::to_string(Links - 1 - count);
    ASSERT_EQ(linkName(*link.receiver, at), name);
    at = ours.at(at.id()).next;
  }
  EXPECT_EQ(count, Links);
}

// A message whose SymbolRef names a symbol the publisher's table doesn't have is dropped; one that the subscriber can't
// map either: a publisher without symbols sends its IDs as they are
TEST(NetSymbolRef, Dropped) {
  for (const bool tcp : {true, false}) {
    SCOPED_TRACE(tcp ? "TCP" : "UDP");
    Link link(tcp);
    ASSERT_TRUE(link.connected);
    const SymbolId aapl = link.stock(*link.sender, "AAPL");
    XFillMsg fill{};
    fill.qty = 1;
    fill.legs[1] = SymbolRef<XStockSym>::of(50); // beyond the symbols of the table, within its capacity
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 2;
    fill.legs[1] = SymbolRef<XStockSym>::of(1000); // beyond its capacity
    EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
    fill.qty = 3;
    fill.legs[1] = SymbolRef<XStockSym>::of(aapl);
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
  fill.stock = SymbolRef<XStockSym>::of(without.stock(*without.sender, "AAPL"));
  EXPECT_EQ(without.feed().fills.publish(UndefinedSymbol, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return without.received() == 1 && without.dropped() == 1; }))
      << without.received() << ", dropped " << without.dropped();
  EXPECT_EQ(without.collector().received(), (std::vector<std::string>{"?: 1 - - -,-"}));
}

// A subscriber without symbols gets the publisher's IDs, as for the symbols of the messages
TEST(NetSymbolRef, SubscriberWithoutSymbols) {
  Link link(true, true, false);
  ASSERT_TRUE(link.connected);
  const SymbolId aapl = link.stock(*link.sender, "AAPL");
  XFillMsg fill{};
  fill.stock = SymbolRef<XStockSym>::of(aapl);
  EXPECT_EQ(link.feed().fills.publish(aapl, fill), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return link.received() == 1; }));
  std::lock_guard lock(link.collector().mutex);
  EXPECT_EQ(link.collector().lastFill.stock.id(), aapl);
}

// A UDP subscriber that starts later gets the tables and their symbols in the next announcement
TEST(NetSymbolRef, UdpLateSubscriber) {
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
      XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = SymbolRef<XStockSym>::of(aapl)});
  XFillMsg fill{};
  fill.option = SymbolRef<XOptionSym>::of(call);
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

// The tables that SymbolRef fields name, of the messages and of the symbols, are there at the start
TEST(NetSymbolRef, StartErrors) {
  const auto has = [](const std::string &text, std::string_view part) {
    return text.find(part) != std::string::npos ? testing::AssertionSuccess() : testing::AssertionFailure() << text;
  };
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Stock", 4);
    engine.addNode(node("FeedNode", "feed", "feed"));
    engine.addNode(node("TcpPublisher", "out", "io", publisherParams("listen", "127.0.0.1:0", true)));
    EXPECT_TRUE(has(errorOf([&] { engine.start(); }),
                    "tcp publisher out: the SymbolRef fields of message Fills go to other processes by the symbols "
                    "they name, and symbol type xref.Option is not activated"));
  }
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Option", 4); // its symbols name stocks
    ConfigValue params = publisherParams("listen", "127.0.0.1:0", true);
    params.set("symbols", "xref.Option");
    EXPECT_TRUE(has(errorOf([&] { engine.addNode(node("TcpPublisher", "out", "io", params)); }),
                    "tcp publisher out: the SymbolRef fields of symbol type xref.Option go to other processes by the "
                    "symbols they name, and symbol type xref.Stock is not activated"));
  }
  {
    Engine engine(registry());
    engine.addSymbolTable("xref.Stock", 4);
    engine.addSymbolTable("xref.Option", 4);
    engine.addNode(node("TcpSubscriber", "in", "net", subscriberParams("connect", "127.0.0.1:9", true)));
    EXPECT_TRUE(has(errorOf([&] { engine.start(); }),
                    "tcp subscriber in: the SymbolRef fields of message Hops come from other processes by the "
                    "symbols they name, and symbol type xref.Node is not activated"));
  }
}

// Before a Hello, nothing says the table of a Symbol frame: it is not read. A UDP subscriber that starts later gets it
// again after the Hello of the next announcement.
TEST(NetSymbolRef, SymbolBeforeHello) {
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
TEST(NetSymbolRef, MessageSymbolsWithRefs) {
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
      XOptionSym{.h = MainSymbol::of("AAPL C150"), .underlying = SymbolRef<XStockSym>::of(aapl), .strike = 150});
  EXPECT_EQ(nodeOf<FeedNode>(sender, "feed").quotes.publish(call, XQuoteMsg{.price = 7}), PublishResult::Ok);
  ASSERT_TRUE(waitFor([&] { return subscriber.received() == 1; }));
  SymbolTable<XOptionSym> options = receiver.getSymbolTable<XOptionSym>();
  const SymbolId ours = options.find(XOptionSym{.h = MainSymbol::of("AAPL C150")});
  ASSERT_NE(ours, UndefinedSymbol);
  const XStockSym *underlying = receiver.getSymbolTable<XStockSym>().get(options.at(ours).underlying.id());
  ASSERT_NE(underlying, nullptr);
  EXPECT_EQ(underlying->h.nameView(), "AAPL");
  EXPECT_EQ(underlying->currency, 840u);
  EXPECT_NE(options.at(ours).underlying.id(), aapl) << "our ID";
}

// The messages' symbols are weekly options, their fields name options: a type the table of the messages' symbols is
// derived from. The options don't go into the weekly options. An older subscriber reads every Symbol frame as one of
// the messages' symbols, if its type is ours or one of our parents: the options come in Symbol frames of another type,
// that it skips.
TEST(NetSymbolRef, MessageSymbolsOfADerivedType) {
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
  EXPECT_EQ(feed.fills.publish(w1, XFillMsg{.qty = 1, .option = SymbolRef<XOptionSym>::of(o0)}), PublishResult::Ok);
  EXPECT_EQ(feed.fills.publish(w0, XFillMsg{.qty = 2, .option = SymbolRef<XOptionSym>::of(o1)}), PublishResult::Ok);
  auto &collector = nodeOf<WeeklyCollectNode>(receiver, "collector");
  ASSERT_TRUE(waitFor([&] { return collector.received().size() == 2; }));
  EXPECT_EQ(collector.received(), (std::vector<std::string>{"W1 O0", "W0 O1"}));
  EXPECT_EQ(receiver.getSymbolTable<XWeeklySym>().size(), 3u) << "OTHER, W1, W0";
  EXPECT_EQ(subscriber.dropped(), 0u);
}
