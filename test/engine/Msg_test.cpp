#include "test_msgs.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <string_view>

using namespace native::engine;
using namespace test_msgs;

static_assert(IsMessage<OrderMsg>);
static_assert(IsMessage<BookV2Msg>);
static_assert(OrderMsg::MSG_ID == typeIdOf("trading.Order") && BookMsg::MSG_ID == typeIdOf("md.Book"),
              "the ID comes from the name");
// FNV-1a: the same IDs in every build and process, since they are sent with the data
static_assert(typeIdOf("a") == 0xaf63dc4c8601ec8cULL && typeIdOf("trading.Order") != typeIdOf("trading.order"));
static_assert(OrderV2Msg::MSG_ID == OrderMsg::MSG_ID);
static_assert(OrderMsg::MSG_TYPE == "trading.Order");
static_assert(OrderV2Msg::MSG_VERSION == 2);
static_assert(OrderMsg::MSG_DIMS == 0 && BookMsg::MSG_DIMS == 2);
static_assert(sizeof(OrderMsg) == 24, "the constants don't change the layout");
static_assert(requiredSize<BookMsg>(3, 1) == 48 + 48 + 16);

TEST(EngineMsg, Info) {
  const MsgInfo &info = msgInfo<BookV2Msg>();
  EXPECT_EQ(info.id, typeIdOf("md.Book"));
  EXPECT_EQ(info.type, "md.Book");
  EXPECT_EQ(info.version, 2u);
  EXPECT_EQ(info.size, sizeof(BookV2Msg));
  EXPECT_EQ(info.dims, 2u);
  EXPECT_EQ(info.elemSize[0], sizeof(BookLevelV2));
  EXPECT_EQ(info.elemSize[1], sizeof(TradeItem));
  EXPECT_EQ(msgInfo<OrderMsg>().dims, 0u);
}

TEST(EngineMsg, RequiredSize) {
  // 2 descriptors + 2 fields = 48, levels 3 * 16 = 48, trades 1 * 16 = 16
  EXPECT_EQ(requiredSize<BookMsg>(0, 0), 48u);
  EXPECT_EQ(requiredSize<OrderMsg>(), sizeof(OrderMsg));
  // Arrays start at 8 bytes: 3 elements of 4 bytes take 16
  const MsgInfo info{1, "t", 1, 4, 1, {4}, {"a"}};
  const uint32_t capacities[] = {3};
  EXPECT_EQ(requiredSize(info, capacities), 8u + 16u);
}

TEST(EngineMsg, Methods) {
  OrderMsg order{};
  order.price = 3;
  order.qty = 4;
  EXPECT_EQ(order.notional(), 12);
}

TEST(EngineMsg, WriteAndRead) {
  MsgBuffer<BookMsg> book(3, 1);
  EXPECT_EQ(book.size(), requiredSize<BookMsg>(3, 1));
  book->instrumentId = 7;
  EXPECT_EQ(book->levels().capacity(), 3u);
  for (int i = 1; i <= 3; ++i) {
    book->levels().push()->price = i;
  }
  EXPECT_EQ(book->levels().push(), nullptr) << "the array is full";
  EXPECT_TRUE(book->trades().empty());

  const BookMsg &read = *book;
  int64_t sum = 0;
  for (const BookLevel &level : read.levels()) {
    sum += level.price;
  }
  EXPECT_EQ(sum, 6);
  EXPECT_EQ(read.levels()[2].price, 3);

  book.clear();
  EXPECT_EQ(read.levels().size(), 0u);
  EXPECT_EQ(read.levels().capacity(), 3u);
}

TEST(EngineMsg, OldReaderOfNewElements) {
  // A reader of version 1 steps through elements of version 2 with their size
  MsgBuffer<BookV2Msg> book(2, 0);
  for (int i = 1; i <= 2; ++i) {
    BookLevelV2 *level = book->levels().push();
    level->price = i * 10;
    level->orders = 99;
  }
  const BookMsg &old = *reinterpret_cast<const BookMsg *>(book.get());
  EXPECT_EQ(old.levels()[0].price, 10);
  EXPECT_EQ(old.levels()[1].price, 20);
}

TEST(EngineMsg, ValidReceivedBytes) {
  // As if received from the network: copied into an aligned buffer, checked, then cast
  MsgBuffer<BookMsg> sent(2, 1);
  sent->levels().push()->price = 5;
  sent->trades().push()->side = 1;
  alignas(8) std::byte received[256];
  std::memcpy(received, sent.get(), sent.size());
  const uint32_t fixed = sizeof(BookMsg);

  EXPECT_TRUE(validRecord(2, 0, fixed, received, sent.size()));
  EXPECT_EQ(reinterpret_cast<const BookMsg *>(received)->levels()[0].price, 5);

  EXPECT_FALSE(validRecord(2, 0, fixed, received, sent.size() - 8)) << "the last array is cut";
  EXPECT_FALSE(validRecord(2, 0, fixed, received, fixed - 1)) << "shorter than the struct";
  EXPECT_FALSE(validRecord(2, 0, fixed, received + 4, sent.size())) << "not aligned";
  EXPECT_FALSE(validRecord(9, 0, fixed, received, sent.size())) << "too many arrays";

  auto *dims = reinterpret_cast<Dim *>(received);
  dims[0].count = 3;
  EXPECT_FALSE(validRecord(2, 0, fixed, received, sent.size())) << "more than the capacity";
  dims[0].count = 1;
  dims[1].offset = 0xfffffff8;
  EXPECT_FALSE(validRecord(2, 0, fixed, received, sent.size())) << "outside the message";
  dims[1].offset = 8;
  EXPECT_FALSE(validRecord(2, 0, fixed, received, sent.size())) << "inside the struct";
}

TEST(EngineMsg, TimeField) {
  EXPECT_EQ(msgInfo<QuoteMsg>().timeOffset, offsetof(QuoteMsg, time));
  EXPECT_EQ(msgInfo<OrderMsg>().timeOffset, NoTimeField) << "no field time";
  EXPECT_EQ(msgInfo<WrongTimeMsg>().timeOffset, NoTimeField) << "time is not a NanoTimestamp";
}
