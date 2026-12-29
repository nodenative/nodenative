#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/RecordText.hpp>

#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

using namespace native::engine;
using namespace test_msgs;

namespace {

/// Keeps what a subscriber received
template <typename T> struct Received {
  std::vector<SymbolId> symbols;
  std::vector<T> messages;
  std::vector<const void *> pointers;
  void operator()(SymbolId symbol, const T &msg) {
    symbols.push_back(symbol);
    messages.push_back(msg);
    pointers.push_back(&msg);
  }
};

struct BookCopy {
  uint64_t flags = 0;
  std::vector<int64_t> prices;
  std::vector<uint32_t> orders;
  std::vector<uint32_t> sides;
};

struct DepthLevel {
  int64_t price;
};
struct DepthLevelV2 {
  int64_t price;
  uint32_t orders;
  uint32_t _pad0;
};
struct DepthMsg {
  NN_VMSG("test.Depth", 1, (DepthLevel, levels))
  uint64_t seq;
};
/// Sets its new fields, those of its elements too, when it is converted from version 1
struct DepthV2Msg {
  NN_VMSG("test.Depth", 2, (DepthLevelV2, levels))
  uint64_t seq;
  uint32_t source;
  uint32_t upgradedFrom;

  void upgrade(uint32_t fromVersion) {
    source = 1;
    upgradedFrom = fromVersion;
    for (DepthLevelV2 &level : levels()) {
      level.orders = 1;
    }
  }
};

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

} // namespace

TEST(EngineDispatcher, NamesOfOneType) {
  Dispatcher trading("TradingStatus", msgInfo<BoolMsg>());
  Dispatcher connection("ConnectionStatus", msgInfo<BoolMsg>());
  EXPECT_EQ(trading.name(), "TradingStatus");
  EXPECT_EQ(trading.info().type, "bool");

  Received<BoolMsg> tradingReceived;
  Received<BoolMsg> connectionReceived;
  trading.subscribe<BoolMsg, NoSymbol>(tradingReceived);
  connection.subscribe<BoolMsg, NoSymbol>(connectionReceived);
  BoolMsg on{};
  on.value = 1;
  EXPECT_EQ(trading.publish(0, on), PublishResult::NotStarted);
  trading.start();
  connection.start();

  EXPECT_EQ(trading.publish(5, on), PublishResult::Ok);
  EXPECT_EQ(trading.publish(UndefinedSymbol, on), PublishResult::Ok);
  EXPECT_EQ(connection.publish(2, BoolMsg{}), PublishResult::Ok);
  ASSERT_EQ(tradingReceived.messages.size(), 2u) << "only the messages of its name";
  EXPECT_EQ(tradingReceived.symbols, (std::vector<SymbolId>{5, UndefinedSymbol}));
  EXPECT_EQ(tradingReceived.messages[0].value, 1);
  EXPECT_EQ(tradingReceived.pointers[0], &on) << "same version: no copy";
  EXPECT_EQ(connectionReceived.symbols, (std::vector<SymbolId>{2}));

  OrderMsg order{};
  EXPECT_EQ(trading.publish(0, order), PublishResult::WrongType);
}

TEST(EngineDispatcher, MemberHandler) {
  struct Node {
    SymbolId symbol = UndefinedSymbol;
    uint64_t last = 0;
    void onOrder(SymbolId s, const OrderMsg &order) {
      symbol = s;
      last = order.orderId;
    }
  } node;
  Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
  orders.subscribe<OrderMsg, NoSymbol, &Node::onOrder>(node);
  Publisher publisher = orders.publisher<OrderMsg, NoSymbol>();
  orders.start();
  OrderMsg order{};
  order.orderId = 9;
  EXPECT_EQ(publisher.publish(3, order), PublishResult::Ok);
  EXPECT_EQ(node.last, 9u);
  EXPECT_EQ(node.symbol, 3u);
}

TEST(EngineDispatcher, NewerPublisherOlderSubscriber) {
  Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
  Received<OrderMsg> v1;
  Received<OrderV2Msg> v2;
  orders.subscribe<OrderMsg, NoSymbol>(v1);
  orders.subscribe<OrderV2Msg, NoSymbol>(v2);
  Publisher publisher = orders.publisher<OrderV2Msg, NoSymbol>();
  orders.start();
  OrderV2Msg order{};
  order.orderId = 1;
  order.flags = 3;
  EXPECT_EQ(publisher.publish(0, order), PublishResult::Ok);
  EXPECT_EQ(v1.pointers.at(0), &order) << "a newer message is read as it is";
  EXPECT_EQ(v1.messages[0].orderId, 1u);
  EXPECT_EQ(v2.messages.at(0).flags, 3u);
}

TEST(EngineDispatcher, OlderPublisherNewerSubscriber) {
  Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
  Received<OrderV2Msg> v2;
  orders.subscribe<OrderV2Msg, NoSymbol>(v2);
  // A bridge, e.g. of another process, publishes the older version (the runtime form): its messages are converted
  Publisher old = orders.publisher(msgInfo<OrderMsg>(), MsgSymbols::none());
  orders.start();
  // The bytes after the v1 message are not 0: the new field must not come from them
  struct {
    OrderMsg order;
    uint64_t after = ~0ULL;
  } memory{};
  memory.order.orderId = 4;
  memory.order.price = -2;
  EXPECT_EQ(old.publish(7, memory.order), PublishResult::Ok);
  ASSERT_EQ(v2.messages.size(), 1u);
  EXPECT_NE(v2.pointers[0], &memory.order) << "converted";
  EXPECT_EQ(v2.symbols[0], 7u);
  EXPECT_EQ(v2.messages[0].orderId, 4u);
  EXPECT_EQ(v2.messages[0].price, -2);
  EXPECT_EQ(v2.messages[0].flags, 7u) << "0, then set by upgrade()";
}

TEST(EngineDispatcher, VectorMessageVersions) {
  const uint32_t capacities[] = {4, 2};
  Dispatcher books("Book", msgInfo<BookV2Msg>(), capacities);
  BookCopy v1;
  BookCopy v2;
  auto onV1 = [&v1](SymbolId, const BookMsg &book) {
    for (const BookLevel &level : book.levels()) {
      v1.prices.push_back(level.price);
    }
    for (const TradeItem &trade : book.trades()) {
      v1.sides.push_back(trade.side);
    }
  };
  auto onV2 = [&v2](SymbolId, const BookV2Msg &book) {
    v2.flags = book.flags;
    for (const BookLevelV2 &level : book.levels()) {
      v2.prices.push_back(level.price);
      v2.orders.push_back(level.orders);
    }
    for (const TradeItem &trade : book.trades()) {
      v2.sides.push_back(trade.side);
    }
  };
  books.subscribe<BookMsg, NoSymbol>(onV1);
  books.subscribe<BookV2Msg, NoSymbol>(onV2);
  Publisher newPublisher = books.publisher<BookV2Msg, NoSymbol>();
  Publisher oldPublisher = books.publisher(msgInfo<BookMsg>(), MsgSymbols::none()); // a bridge
  books.start();

  MsgBuffer<BookMsg> old(4, 2);
  for (int i = 1; i <= 3; ++i) {
    old->levels().push()->price = i;
  }
  old->trades().push()->side = 2;
  EXPECT_EQ(oldPublisher.publish(0, *old), PublishResult::Ok);
  EXPECT_EQ(v1.prices, (std::vector<int64_t>{1, 2, 3}));
  EXPECT_EQ(v2.prices, (std::vector<int64_t>{1, 2, 3}));
  EXPECT_EQ(v2.orders, (std::vector<uint32_t>{0, 0, 0})) << "new element fields are 0";
  EXPECT_EQ(v2.sides, (std::vector<uint32_t>{2}));

  v1 = {};
  v2 = {};
  MsgBuffer<BookV2Msg> book(4, 2);
  book->flags = 8;
  BookLevelV2 *level = book->levels().push();
  level->price = 50;
  level->orders = 6;
  EXPECT_EQ(newPublisher.publish(0, *book), PublishResult::Ok);
  EXPECT_EQ(v1.prices, (std::vector<int64_t>{50}));
  EXPECT_EQ(v2.flags, 8u);
  EXPECT_EQ(v2.orders, (std::vector<uint32_t>{6}));
}

// A node built with a newer struct than a node of the process publishes would read fields that nothing sets
TEST(EngineDispatcher, NewerThanADirectPublisher) {
  {
    Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
    Received<OrderV2Msg> v2;
    orders.subscribe<OrderV2Msg, NoSymbol>(v2);
    orders.publisher<OrderMsg, NoSymbol>();
    EXPECT_EQ(errorOf([&] { orders.start(); }),
              "message Orders: subscriber (no node) reads trading.Order version 2 (32 bytes), newer than publisher "
              "(no node), trading.Order version 1 (24 bytes): nothing would set its new fields");
  }
  {
    // A node that carries the messages for others (the runtime form) gets them converted, with upgrade()
    Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
    Received<OrderV2Msg> carried;
    orders.subscribe(
        msgInfo<OrderV2Msg>(), MsgSymbols::any(),
        [](void *context, SymbolId symbol, const void *msg) {
          (*static_cast<Received<OrderV2Msg> *>(context))(symbol, *static_cast<const OrderV2Msg *>(msg));
        },
        &carried);
    const Publisher old = orders.publisher<OrderMsg, NoSymbol>();
    orders.start();
    OrderMsg order{};
    order.orderId = 5;
    EXPECT_EQ(old.publish(1, order), PublishResult::Ok);
    ASSERT_EQ(carried.messages.size(), 1u);
    EXPECT_EQ(carried.messages[0].orderId, 5u);
    EXPECT_EQ(carried.messages[0].flags, 7u) << "upgrade()";
  }
  {
    // An older subscriber reads a newer message as it is
    Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
    Received<OrderMsg> v1;
    orders.subscribe<OrderMsg, NoSymbol>(v1);
    orders.publisher<OrderV2Msg, NoSymbol>();
    EXPECT_EQ(errorOf([&] { orders.start(); }), "no error");
  }
}

TEST(EngineDispatcher, Upgrade) {
  const uint32_t capacities[] = {4};
  Dispatcher depth("Depth", msgInfo<DepthV2Msg>(), capacities);
  std::vector<std::tuple<uint32_t, uint32_t, std::vector<uint32_t>>> seen; // source, upgradedFrom, orders
  auto onDepth = [&](SymbolId, const DepthV2Msg &msg) {
    std::vector<uint32_t> orders;
    for (const DepthLevelV2 &level : msg.levels()) {
      orders.push_back(level.orders);
    }
    seen.emplace_back(msg.source, msg.upgradedFrom, orders);
  };
  depth.subscribe<DepthV2Msg, NoSymbol>(onDepth);
  const Publisher bridge = depth.publisher(msgInfo<DepthMsg>(), MsgSymbols::none()); // e.g. of another process
  const Publisher direct = depth.publisher<DepthV2Msg, NoSymbol>();
  depth.start();

  MsgBuffer<DepthMsg> old(4);
  old->levels().push()->price = 10;
  old->levels().push()->price = 11;
  EXPECT_EQ(bridge.publish(0, *old), PublishResult::Ok);
  MsgBuffer<DepthV2Msg> current(4);
  current->source = 5;
  current->levels().push()->orders = 3;
  EXPECT_EQ(direct.publish(0, *current), PublishResult::Ok);
  EXPECT_EQ(seen, (std::vector<std::tuple<uint32_t, uint32_t, std::vector<uint32_t>>>{{1, 1, {1, 1}}, {5, 0, {3}}}))
      << "upgrade() of a converted message only";

  // convertRecord() calls it only from an older version
  std::vector<uint64_t> buffer(64);
  convertRecord(msgInfo<DepthV2Msg>().size, 2, msgInfo<DepthV2Msg>(), current.get(), buffer.data());
  EXPECT_EQ(reinterpret_cast<const DepthV2Msg *>(buffer.data())->source, 5u);
  convertRecord(msgInfo<DepthMsg>().size, 1, msgInfo<DepthV2Msg>(), old.get(), buffer.data());
  EXPECT_EQ(reinterpret_cast<const DepthV2Msg *>(buffer.data())->upgradedFrom, 1u);
  EXPECT_EQ(msgInfo<DepthMsg>().upgrade, nullptr) << "no upgrade() in version 1";
}

namespace defaults {
struct Leg {
  int64_t price;
};
struct LegV2 {
  int64_t price;
  uint32_t ratio = 1;
  uint32_t _pad = 0;
  NN_FIELDS(LegV2, price, ratio)
};
struct SpreadMsg {
  NN_VMSG("test.Spread", 1, (Leg, legs))
  uint64_t id;
};
struct SpreadV2Msg {
  NN_VMSG("test.Spread", 2, (LegV2, legs))
  uint64_t id;
  uint32_t flags = 7;
  uint32_t touched = 0;
  void upgrade(uint32_t) { touched = flags + 1; } // after the defaults
  NN_FIELDS(SpreadV2Msg, id, flags, touched)
};
struct LimitSym {
  NN_SYM("test.Limit", 1)
  MainSymbol h;
  int64_t maxQty = 1000; // not given to the symbols: their unfilled levels are 0
  NN_FIELDS(LimitSym, h, maxQty)
};
} // namespace defaults

TEST(EngineDispatcher, DefaultsOfNewFields) {
  using namespace defaults;
  MsgBuffer<SpreadMsg> old(2);
  old->id = 9;
  old->legs().push()->price = 10;
  old->legs().push()->price = 11;
  std::vector<uint64_t> buffer(16);
  convertRecord(msgInfo<SpreadMsg>().size, 1, msgInfo<SpreadV2Msg>(), old.get(), buffer.data());
  const auto &spread = *reinterpret_cast<const SpreadV2Msg *>(buffer.data());
  EXPECT_EQ(spread.id, 9u);
  EXPECT_EQ(spread.flags, 7u) << "its member initializer, not 0";
  EXPECT_EQ(spread.touched, 8u) << "then upgrade()";
  ASSERT_EQ(spread.legs().size(), 2u);
  EXPECT_EQ(spread.legs()[1].price, 11);
  EXPECT_EQ(spread.legs()[1].ratio, 1u) << "in the elements too";

  // From a newer version: as it came
  MsgBuffer<SpreadV2Msg> current(2);
  current->flags = 0;
  current->legs().push()->ratio = 0;
  convertRecord(msgInfo<SpreadV2Msg>().size, 2, msgInfo<SpreadV2Msg>(), current.get(), buffer.data());
  EXPECT_EQ(spread.flags, 0u);
  EXPECT_EQ(spread.legs()[0].ratio, 0u);
}

namespace defaults {
struct TextMsg {
  NN_MSG("test.Text", 1)
  int32_t n = 7;
  char text[6] = "dflt";
  NN_FIELDS(TextMsg, n, text)
};
} // namespace defaults

// The defaults of a record have the text of a char array's initializer, as T{} has it (not MSVC's constant: zeros)
TEST(EngineDispatcher, DefaultsOfText) {
  using namespace defaults;
  const TextMsg made{};
  EXPECT_STREQ(made.text, "dflt");
  EXPECT_STREQ(detail::DefaultOf<TextMsg>.text, "dflt");
  EXPECT_EQ(detail::DefaultOf<TextMsg>.n, 7);
  const RecordInfo &info = msgInfo<TextMsg>();
  ASSERT_NE(info.defaults, nullptr);
  EXPECT_STREQ(static_cast<const TextMsg *>(info.defaults)->text, "dflt");
  MsgBuffer<TextMsg> buffer;
  EXPECT_STREQ(buffer->text, "dflt") << "MsgBuffer";
}

// A record that the engine makes has the defaults of its fields: a MsgBuffer, push(), JSON. A symbol has none.
TEST(EngineDispatcher, DefaultsOfMadeRecords) {
  using namespace defaults;
  MsgBuffer<SpreadV2Msg> spread(3);
  EXPECT_EQ(spread->flags, 7u) << "MsgBuffer";
  EXPECT_EQ(spread->touched, 0u);
  LegV2 *leg = spread->legs().push();
  EXPECT_EQ(leg->ratio, 1u) << "push()";
  leg->ratio = 9;
  spread.clear();
  EXPECT_EQ(spread->legs().push()->ratio, 1u) << "push() after clear(): not the value that was there";

  // A view of version 1 on a record of version 2: elements larger than those it knows, the rest 0
  spread.clear();
  spread->legs().push()->ratio = 9;
  spread.clear();
  Leg *older = reinterpret_cast<SpreadMsg *>(spread.get())->legs().push();
  ASSERT_NE(older, nullptr);
  EXPECT_EQ(older->price, 0);
  EXPECT_EQ(spread->legs()[0].ratio, 0u) << "a field that version 1 doesn't know: 0";

  // JSON: the keys that it doesn't have, in the struct and in the elements, even over other values
  MsgBuffer<SpreadV2Msg> json(3);
  json->flags = 3;
  fromJson(msgInfo<SpreadV2Msg>(), R"({"id": 4, "legs": [{"price": 10}, {"price": 11, "ratio": 2}]})", json.get());
  EXPECT_EQ(json->id, 4u);
  EXPECT_EQ(json->flags, 7u) << "a key that the JSON doesn't have";
  ASSERT_EQ(json->legs().size(), 2u);
  EXPECT_EQ(json->legs()[0].ratio, 1u) << "in an element too";
  EXPECT_EQ(json->legs()[1].ratio, 2u);

  // A symbol: 0 in the fields that a table hasn't filled
  const RecordInfo &limits = SymInfo<LimitSym>;
  EXPECT_EQ(limits.defaults, nullptr);
  RecordBuffer slot(limits, nullptr);
  EXPECT_EQ(static_cast<const LimitSym *>(slot.data())->maxQty, 0);
  LimitSym limit{};
  ASSERT_EQ(limit.maxQty, 1000);
  fromJson(limits, R"({"h": {"name": "L1"}})", &limit);
  EXPECT_EQ(limit.maxQty, 0) << "a key that the JSON doesn't have";
}

TEST(EngineDispatcher, Capacities) {
  const uint32_t two[] = {2, 1};
  const uint32_t three[] = {3, 1};
  Dispatcher small("Book.Small", msgInfo<BookMsg>(), two);
  Dispatcher large("Book.Large", msgInfo<BookMsg>(), three);
  int calls = 0;
  auto onBook = [&calls](SymbolId, const BookMsg &) { ++calls; };
  small.subscribe<BookMsg, NoSymbol>(onBook);
  large.subscribe<BookMsg, NoSymbol>(onBook);
  small.start();
  large.start();

  MsgBuffer<BookMsg> book(3, 1);
  for (int i = 0; i < 3; ++i) {
    book->levels().push();
  }
  EXPECT_EQ(small.publish(0, *book), PublishResult::Invalid) << "3 levels, the name has 2";
  EXPECT_EQ(large.publish(0, *book), PublishResult::Ok);
  book->dims[0].count = 2;
  EXPECT_EQ(small.publish(0, *book), PublishResult::Ok);
  book->dims[1].count = 5; // more than the message has
  EXPECT_EQ(large.publish(0, *book), PublishResult::Invalid);
  EXPECT_EQ(calls, 2);
}

TEST(EngineDispatcher, NestedConversions) {
  // A handler publishes again: each converted message keeps its own memory
  Dispatcher orders("Orders", msgInfo<OrderV2Msg>());
  std::vector<uint64_t> seen;
  struct Handler {
    const Publisher *old;
    std::vector<uint64_t> *seen;
    void operator()(SymbolId, const OrderV2Msg &order) {
      const uint64_t id = order.orderId;
      if (id > 1) {
        OrderMsg next{};
        next.orderId = id - 1;
        old->publish(0, next);
      }
      seen->push_back(order.orderId);
      EXPECT_EQ(order.orderId, id) << "overwritten by the nested message";
    }
  } handler{nullptr, &seen};
  orders.subscribe<OrderV2Msg, NoSymbol>(handler);
  const Publisher old = orders.publisher(msgInfo<OrderMsg>(), MsgSymbols::none()); // a bridge
  handler.old = &old;
  orders.start();

  OrderMsg order{};
  order.orderId = 3;
  EXPECT_EQ(old.publish(0, order), PublishResult::Ok);
  EXPECT_EQ(seen, (std::vector<uint64_t>{1, 2, 3}));

  order.orderId = 10; // deeper than the limit
  seen.clear();
  EXPECT_EQ(old.publish(0, order), PublishResult::Ok);
  EXPECT_EQ(seen.size(), 4u);
}

struct ShrunkOrderMsg { // a newer version that is smaller
  NN_MSG("trading.Order", 3)
  uint32_t a;
};

TEST(EngineDispatcher, Errors) {
  const uint32_t three[] = {1, 2, 3};
  EXPECT_THROW(Dispatcher("Books", msgInfo<BookMsg>(), three), std::invalid_argument) << "3 capacities, 2 arrays";
  Dispatcher orders("Orders", msgInfo<OrderMsg>());
  Received<BoolMsg> received;
  EXPECT_THROW((orders.subscribe<BoolMsg, NoSymbol>(received)), std::invalid_argument) << "another type";
  try {
    orders.publisher<OrderV2Msg, NoSymbol>();
    FAIL() << "no error";
  } catch (const std::invalid_argument &e) {
    EXPECT_STREQ(e.what(), "a publisher or subscriber uses trading.Order version 2 (32 bytes), newer than message "
                           "Orders, trading.Order version 1 (24 bytes)");
  }
  Received<OrderV2Msg> newer;
  EXPECT_THROW((orders.subscribe<OrderV2Msg, NoSymbol>(newer)), std::invalid_argument) << "newer";

  Dispatcher shrunk("Orders", msgInfo<ShrunkOrderMsg>());
  shrunk.publisher<OrderMsg, NoSymbol>();
  EXPECT_THROW(shrunk.start(), std::invalid_argument) << "a newer version that doesn't only add fields";

  Dispatcher ok("Orders", msgInfo<OrderV2Msg>());
  ok.publisher<OrderMsg, NoSymbol>();
  EXPECT_NO_THROW(ok.start());
  EXPECT_THROW((ok.publisher<OrderMsg, NoSymbol>()), std::logic_error) << "started";
}

TEST(EngineDispatcher, MessagesOfTheEngine) {
  Registry registry;
  registry.addMessage<BoolMsg>();
  registry.addMessage<OrderMsg>();
  registry.addMessage<OrderV2Msg>();
  registry.addMessage<BookMsg>();
  Engine engine(registry);
  engine.addMessage("TradingStatus", "bool");
  engine.addMessage("ConnectionStatus", "bool");
  const uint32_t capacities[] = {64, 256};
  engine.addMessage("Book", "md.Book", capacities);
  Dispatcher &orders = engine.addMessage("Orders", "trading.Order");
  EXPECT_EQ(orders.info().version, 2u) << "the newest version";

  Dispatcher &trading = engine.addMessage("TradingStatus", "bool");
  EXPECT_EQ(&engine.addMessage("TradingStatus", "bool"), &trading) << "the same name: the same dispatcher";
  EXPECT_EQ(&engine.addMessage<BoolMsg>("TradingStatus"), &trading);
  EXPECT_EQ(trading.id(), BoolMsg::MSG_ID);
  EXPECT_EQ(trading.type(), "bool");
  EXPECT_THROW(engine.addMessage("TradingStatus", "trading.Order"), std::invalid_argument) << "one type per name";
  EXPECT_THROW(engine.addMessage<OrderMsg>("TradingStatus"), std::invalid_argument);
  EXPECT_THROW(engine.addMessage("Quotes", "md.Quote"), std::invalid_argument) << "unknown type";
  EXPECT_EQ(engine.findDispatcher("Quotes"), nullptr);
  const uint32_t wrong[] = {1};
  EXPECT_THROW(engine.addMessage("Book2", "md.Book", wrong), std::invalid_argument) << "wrong capacities";
  EXPECT_EQ(engine.findDispatcher("Book2"), nullptr);
  const uint32_t more[] = {32, 512};
  Dispatcher &book = engine.addMessage<BookMsg>("Book", more);
  EXPECT_EQ(std::vector<uint32_t>(book.capacities().begin(), book.capacities().end()),
            (std::vector<uint32_t>{64, 512}))
      << "the largest of each array";
  EXPECT_THROW(engine.getDispatcher<OrderMsg>("TradingStatus"), std::logic_error) << "another type";
  EXPECT_THROW(engine.getDispatcher<BoolMsg>("Unknown"), std::logic_error);

  Received<BoolMsg> received;
  engine.getDispatcher<BoolMsg>("TradingStatus").subscribe<BoolMsg, NoSymbol>(received);
  Publisher old = engine.getDispatcher<OrderMsg>("Orders").publisher<OrderMsg, NoSymbol>();
  trading.publisher<BoolMsg, NoSymbol>(); // every name needs a publisher
  engine.getDispatcher<BoolMsg>("ConnectionStatus").publisher<BoolMsg, NoSymbol>();
  book.publisher<BookMsg, NoSymbol>();
  engine.start();
  EXPECT_EQ(engine.getDispatcher<BoolMsg>("ConnectionStatus").publish(1, BoolMsg{}), PublishResult::Ok);
  EXPECT_EQ(engine.getDispatcher<BoolMsg>("TradingStatus").publish(1, BoolMsg{}), PublishResult::Ok);
  EXPECT_EQ(received.messages.size(), 1u);
  EXPECT_EQ(old.publish(0, OrderMsg{}), PublishResult::Ok);
  EXPECT_THROW(engine.addMessage("Late", "bool"), std::logic_error) << "after start()";
  EXPECT_EQ(&engine.addMessage("TradingStatus", "bool"), &trading);
}

TEST(EngineDispatcher, CapacitiesFromPublishers) {
  Dispatcher book("Book", msgInfo<BookMsg>());
  EXPECT_EQ(std::vector<uint32_t>(book.capacities().begin(), book.capacities().end()), (std::vector<uint32_t>{0, 0}));
  try {
    book.start();
    FAIL() << "no error";
  } catch (const std::invalid_argument &e) {
    EXPECT_STREQ(e.what(), "message Book has no capacity for its array levels: give it in the config or registerMsg");
  }
  const uint32_t first[] = {10, 1};
  const uint32_t second[] = {4, 8};
  book.addCapacities(first);
  book.addCapacities(second);
  book.addCapacities({});
  EXPECT_EQ(std::vector<uint32_t>(book.capacities().begin(), book.capacities().end()), (std::vector<uint32_t>{10, 8}));
  book.start();
  EXPECT_THROW(book.addCapacities(first), std::logic_error);
}
