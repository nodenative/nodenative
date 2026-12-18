#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/Dispatcher.hpp>

#include <stdexcept>
#include <vector>

using namespace native::engine;
using namespace test_msgs;

namespace {

/// Keeps what a subscriber received
template <typename T> struct Received {
  std::vector<T> messages;
  std::vector<const void *> pointers;
  void operator()(const T &msg) {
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

} // namespace

TEST(EngineDispatcher, PublishById) {
  Dispatcher dispatcher;
  Received<OrderMsg> first;
  Received<OrderMsg> second;
  dispatcher.addMessage<OrderMsg>();
  dispatcher.subscribe<OrderMsg>(first);
  dispatcher.subscribe<OrderMsg>(second);
  OrderMsg order{};
  order.orderId = 5;
  EXPECT_EQ(dispatcher.publish(1, &order), PublishResult::NotStarted);
  dispatcher.start();

  EXPECT_EQ(dispatcher.publish(1, &order), PublishResult::Ok);
  EXPECT_EQ(dispatcher.publish(order), PublishResult::Ok);
  EXPECT_EQ(dispatcher.publish(0x9999, &order), PublishResult::UnknownId);
  ASSERT_EQ(first.messages.size(), 2u);
  EXPECT_EQ(first.messages[0].orderId, 5u);
  EXPECT_EQ(first.pointers[0], &order) << "same version: no copy";
  EXPECT_EQ(second.messages.size(), 2u);
}

TEST(EngineDispatcher, MemberHandler) {
  struct Node {
    uint64_t last = 0;
    void onOrder(const OrderMsg &order) { last = order.orderId; }
  } node;
  Dispatcher dispatcher;
  dispatcher.subscribe<OrderMsg, &Node::onOrder>(node);
  Publisher publisher = dispatcher.publisher<OrderMsg>();
  dispatcher.start();
  OrderMsg order{};
  order.orderId = 9;
  EXPECT_EQ(publisher.publish(order), PublishResult::Ok);
  EXPECT_EQ(node.last, 9u);
  EXPECT_EQ(dispatcher.publish(order), PublishResult::Ok) << "the first publisher is used for publish by ID";
}

TEST(EngineDispatcher, NewerPublisherOlderSubscriber) {
  Dispatcher dispatcher;
  Received<OrderMsg> v1;
  Received<OrderV2Msg> v2;
  dispatcher.subscribe<OrderMsg>(v1);
  dispatcher.subscribe<OrderV2Msg>(v2);
  Publisher publisher = dispatcher.publisher<OrderV2Msg>();
  dispatcher.start();
  OrderV2Msg order{};
  order.orderId = 1;
  order.flags = 3;
  EXPECT_EQ(publisher.publish(order), PublishResult::Ok);
  EXPECT_EQ(v1.pointers.at(0), &order) << "a newer message is read as it is";
  EXPECT_EQ(v1.messages[0].orderId, 1u);
  EXPECT_EQ(v2.messages.at(0).flags, 3u);
}

TEST(EngineDispatcher, OlderPublisherNewerSubscriber) {
  Dispatcher dispatcher;
  Received<OrderV2Msg> v2;
  dispatcher.subscribe<OrderV2Msg>(v2);
  Publisher publisher = dispatcher.publisher<OrderMsg>();
  dispatcher.start();
  // The bytes after the v1 message are not 0: the new field must not come from them
  struct {
    OrderMsg order;
    uint64_t after = ~0ULL;
  } memory{};
  memory.order.orderId = 4;
  memory.order.price = -2;
  EXPECT_EQ(publisher.publish(memory.order), PublishResult::Ok);
  ASSERT_EQ(v2.messages.size(), 1u);
  EXPECT_NE(v2.pointers[0], &memory.order) << "converted";
  EXPECT_EQ(v2.messages[0].orderId, 4u);
  EXPECT_EQ(v2.messages[0].price, -2);
  EXPECT_EQ(v2.messages[0].flags, 0u);
}

TEST(EngineDispatcher, VectorMessageVersions) {
  Dispatcher dispatcher;
  BookCopy v1;
  BookCopy v2;
  auto onV1 = [&v1](const BookMsg &book) {
    for (const BookLevel &level : book.levels()) {
      v1.prices.push_back(level.price);
    }
    for (const TradeItem &trade : book.trades()) {
      v1.sides.push_back(trade.side);
    }
  };
  auto onV2 = [&v2](const BookV2Msg &book) {
    v2.flags = book.flags;
    for (const BookLevelV2 &level : book.levels()) {
      v2.prices.push_back(level.price);
      v2.orders.push_back(level.orders);
    }
    for (const TradeItem &trade : book.trades()) {
      v2.sides.push_back(trade.side);
    }
  };
  dispatcher.subscribe<BookMsg>(onV1);
  dispatcher.subscribe<BookV2Msg>(onV2);
  Publisher oldPublisher = dispatcher.publisher<BookMsg>();
  Publisher newPublisher = dispatcher.publisher<BookV2Msg>();
  const uint32_t capacities[] = {4, 2};
  dispatcher.setCapacities(2, capacities);
  dispatcher.start();

  MsgBuffer<BookMsg> old(4, 2);
  for (int i = 1; i <= 3; ++i) {
    old->levels().push()->price = i;
  }
  old->trades().push()->side = 2;
  EXPECT_EQ(oldPublisher.publish(*old), PublishResult::Ok);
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
  EXPECT_EQ(newPublisher.publish(*book), PublishResult::Ok);
  EXPECT_EQ(v1.prices, (std::vector<int64_t>{50}));
  EXPECT_EQ(v2.flags, 8u);
  EXPECT_EQ(v2.orders, (std::vector<uint32_t>{6}));
}

TEST(EngineDispatcher, RejectsTooLargeArrays) {
  Dispatcher dispatcher;
  int calls = 0;
  auto onBook = [&calls](const BookMsg &) { ++calls; };
  dispatcher.subscribe<BookMsg>(onBook);
  Publisher publisher = dispatcher.publisher<BookMsg>();
  const uint32_t capacities[] = {2, 1};
  dispatcher.setCapacities(2, capacities);
  dispatcher.start();

  MsgBuffer<BookMsg> book(3, 1); // larger than the capacity of the ID
  for (int i = 0; i < 3; ++i) {
    book->levels().push();
  }
  EXPECT_EQ(publisher.publish(*book), PublishResult::Invalid);
  book->dims[0].count = 2;
  EXPECT_EQ(publisher.publish(*book), PublishResult::Ok);
  book->dims[1].count = 5; // more than the message has
  EXPECT_EQ(publisher.publish(*book), PublishResult::Invalid);
  EXPECT_EQ(calls, 1);
}

TEST(EngineDispatcher, NestedConversions) {
  // A handler publishes again: each converted message keeps its own memory
  Dispatcher dispatcher;
  Publisher publisher;
  std::vector<uint64_t> seen;
  struct Handler {
    Publisher *publisher;
    std::vector<uint64_t> *seen;
    void operator()(const OrderV2Msg &order) {
      const uint64_t id = order.orderId;
      if (id > 1) {
        OrderMsg next{};
        next.orderId = id - 1;
        publisher->publish(next);
      }
      seen->push_back(order.orderId);
      EXPECT_EQ(order.orderId, id) << "overwritten by the nested message";
    }
  } handler{&publisher, &seen};
  dispatcher.subscribe<OrderV2Msg>(handler);
  publisher = dispatcher.publisher<OrderMsg>();
  dispatcher.start();

  OrderMsg order{};
  order.orderId = 3;
  EXPECT_EQ(publisher.publish(order), PublishResult::Ok);
  EXPECT_EQ(seen, (std::vector<uint64_t>{1, 2, 3}));

  order.orderId = 10; // deeper than the limit
  seen.clear();
  EXPECT_EQ(publisher.publish(order), PublishResult::Ok);
  EXPECT_EQ(seen.size(), 4u);
}

// Messages that don't fit with the ones of test_msgs.hpp. Another list that starts at the same ID:
#define CLASHING_MSG_TYPES(X)                                                                                          \
  X(OtherType, "other.Type")                                                                                           \
  X(SameType, "trading.Order")
NN_MSG_TYPES(ClashingMsg, 1, CLASHING_MSG_TYPES)

struct OtherTypeMsg { // ID 1 like trading.Order
  NN_MSG(ClashingMsg::OtherType, 1)
  uint64_t a;
};
struct SameTypeOtherIdMsg { // trading.Order with ID 2
  NN_MSG(ClashingMsg::SameType, 1)
  uint64_t a;
};
struct ShrunkOrderMsg { // a newer version that is smaller
  NN_MSG(TestMsg::Order, 3)
  uint32_t a;
};

TEST(EngineDispatcher, StartChecksVersions) {
  auto start = [](auto setup) {
    Dispatcher dispatcher;
    setup(dispatcher);
    dispatcher.start();
  };
  EXPECT_THROW(start([](Dispatcher &d) {
                 d.addMessage<OrderMsg>();
                 d.addMessage<OtherTypeMsg>();
               }),
               std::invalid_argument);
  EXPECT_THROW(start([](Dispatcher &d) {
                 d.addMessage<OrderMsg>();
                 d.publisher<SameTypeOtherIdMsg>();
               }),
               std::invalid_argument);
  EXPECT_THROW(start([](Dispatcher &d) {
                 d.addMessage<OrderMsg>();
                 d.publisher<ShrunkOrderMsg>();
               }),
               std::invalid_argument);
  EXPECT_THROW(start([](Dispatcher &d) { d.publisher<BookMsg>(); }), std::invalid_argument) << "no capacities";
  EXPECT_NO_THROW(start([](Dispatcher &d) {
    d.addMessage<OrderMsg>();
    d.publisher<OrderV2Msg>();
  }));
}
