#include <gtest/gtest.h>
#include <native/engine/Msg.hpp>
#include <native/engine/Symbol.hpp>

#include "test_msgs.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>

using namespace native::engine;
using namespace std::chrono_literals;
using namespace test_msgs;

namespace {

enum class Side : uint8_t { Buy = 1, Sell = 2 };

struct Price {
  int64_t mantissa;
  int8_t exponent;
  uint8_t _pad0[7];
  NN_FIELDS(Price, mantissa, exponent)
};

// Every type of field
struct AllTypes {
  bool active;
  int8_t i8;
  uint16_t u16;
  int32_t i32;
  uint64_t u64;
  float f;
  uint32_t _pad2;
  double d;
  char name[8];
  Side side;
  uint8_t _pad0[7];
  NanoTimestamp time;
  NanoDuration ttl;
  Price price;
  int32_t levels[3];
  uint32_t _pad1;
  Price legs[2];
  NN_FIELDS(AllTypes, active, i8, u16, i32, u64, f, d, name, side, time, ttl, price, levels, legs)
};

AllTypes sample() {
  AllTypes all{};
  all.active = true;
  all.i8 = -8;
  all.u16 = 65535;
  all.i32 = -32;
  all.u64 = std::numeric_limits<uint64_t>::max();
  all.f = 0.1f;
  all.d = 0.1;
  std::memcpy(all.name, "a\"b,c", 5);
  all.side = Side::Sell;
  all.time = NanoTimestamp(std::chrono::sys_days(std::chrono::year(2025) / 12 / 20)) + 10h + 500ms;
  all.ttl = 1500ms;
  all.price = {12345, -2, {}};
  all.levels[0] = 1;
  all.levels[1] = -2;
  all.legs[1] = {7, 1, {}};
  return all;
}

struct StockSym {
  NN_SYM("rt.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(StockSym, h, currency, lotSize)
};

std::string errorOf(auto &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

} // namespace

TEST(RecordText, PrettyPrint) {
  OrderMsg order{};
  order.orderId = 7;
  order.price = -70;
  order.qty = 3;
  EXPECT_EQ(OrderMsg::PrettyPrint(order), "trading.Order{orderId: 7, price: -70, qty: 3}");
  EXPECT_EQ(prettyPrint(msgInfo<OrderMsg>(), &order), OrderMsg::PrettyPrint(order)) << "from the RecordInfo alone";
  EXPECT_EQ(AllTypes::PrettyPrint(sample()),
            "AllTypes{active: true, i8: -8, u16: 65535, i32: -32, u64: 18446744073709551615, f: 0.1, d: 0.1, "
            "name: \"a\\\"b,c\", side: 2, time: 2025-12-20T10:00:00.5Z, ttl: 1.5s, "
            "price: {mantissa: 12345, exponent: -2}, levels: [1, -2, 0], "
            "legs: [{mantissa: 0, exponent: 0}, {mantissa: 7, exponent: 1}]}");

  MsgBuffer<BookMsg> book(4, 2);
  book->instrumentId = 1;
  book->seq = 2;
  *book->levels().push() = {100, 5, 0};
  *book->levels().push() = {99, 6, 0};
  EXPECT_EQ(BookMsg::PrettyPrint(*book), "md.Book{instrumentId: 1, seq: 2, levels: [{price: 100, qty: 5}, "
                                         "{price: 99, qty: 6}], trades: []}");

  BoolMsg flag{};
  EXPECT_EQ(errorOf([&] { prettyPrint(msgInfo<BoolMsg>(), &flag); }),
            "record type bool has no NN_FIELDS: it has no text form");
}

TEST(RecordText, Json) {
  const AllTypes all = sample();
  const std::string json = AllTypes::ToJson(all);
  EXPECT_EQ(json, R"({"active":true,"i8":-8,"u16":65535,"i32":-32,"u64":18446744073709551615,"f":0.1,"d":0.1,)"
                  R"("name":"a\"b,c","side":2,"time":"2025-12-20T10:00:00.5Z","ttl":"1.5s",)"
                  R"("price":{"mantissa":12345,"exponent":-2},"levels":[1,-2,0],)"
                  R"("legs":[{"mantissa":0,"exponent":0},{"mantissa":7,"exponent":1}]})");
  AllTypes back;
  std::memset(&back, 0x5A, sizeof(back));
  AllTypes::FromJson(json, back);
  EXPECT_EQ(std::memcmp(&back, &all, sizeof(all)), 0) << "the same bytes, padding included";

  // Missing fields are 0; times and durations also as nanoseconds
  AllTypes::FromJson(R"({"i8":1,"time":1000000000,"ttl":5,"levels":[4],"price":{"exponent":3}})", back);
  EXPECT_EQ(AllTypes::PrettyPrint(back),
            "AllTypes{active: false, i8: 1, u16: 0, i32: 0, u64: 0, f: 0, d: 0, name: \"\", side: 0, "
            "time: 1970-01-01T00:00:01Z, ttl: 5ns, price: {mantissa: 0, exponent: 3}, levels: [4, 0, 0], "
            "legs: [{mantissa: 0, exponent: 0}, {mantissa: 0, exponent: 0}]}");

  AllTypes odd{};
  odd.d = std::numeric_limits<double>::quiet_NaN();
  odd.f = -std::numeric_limits<float>::infinity();
  const std::string oddJson = AllTypes::ToJson(odd);
  EXPECT_NE(oddJson.find(R"("f":"-inf","d":"nan")"), std::string::npos) << oddJson;
  AllTypes::FromJson(oddJson, back);
  EXPECT_TRUE(std::isnan(back.d));
  EXPECT_EQ(back.f, -std::numeric_limits<float>::infinity());

  MsgBuffer<BookMsg> book(4, 2);
  book->instrumentId = 1;
  *book->levels().push() = {100, 5, 0};
  *book->trades().push() = {101, 1, 2};
  const std::string bookJson = BookMsg::ToJson(*book);
  EXPECT_EQ(bookJson, R"({"instrumentId":1,"seq":0,"levels":[{"price":100,"qty":5}],)"
                      R"("trades":[{"price":101,"qty":1,"side":2}]})");
  MsgBuffer<BookMsg> other(4, 2);
  *other->levels().push() = {1, 1, 0};
  *other->levels().push() = {2, 2, 0};
  BookMsg::FromJson(bookJson, *other);
  EXPECT_EQ(BookMsg::ToJson(*other), bookJson) << "the arrays are replaced";
  EXPECT_EQ(other->levels().capacity(), 4u);
}

TEST(RecordText, JsonErrors) {
  AllTypes all{};
  const auto error = [&](const char *json) { return errorOf([&] { AllTypes::FromJson(json, all); }); };
  EXPECT_EQ(error("{"), "wrong JSON at 1: Missing a name for object member.");
  EXPECT_EQ(error("[]"), "an array is not an object");
  EXPECT_EQ(error(R"({"color":1})"), "color: no such field in AllTypes");
  EXPECT_EQ(error(R"({"price":{"cents":1}})"), "price.cents: no such field in Price");
  EXPECT_EQ(error(R"({"i8":128})"), "i8: 128 doesn't fit in 1 byte");
  EXPECT_EQ(error(R"({"u16":-1})"), "u16: -1 is not an unsigned integer");
  EXPECT_EQ(error(R"({"i32":1.5})"), "i32: 1.5 is not an integer");
  EXPECT_EQ(error(R"({"active":1})"), "active: 1 is not true or false");
  EXPECT_EQ(error(R"({"name":"123456789"})"), "name: a text of 9 bytes, at most 8");
  EXPECT_EQ(error(R"({"levels":[1,2,3,4]})"), "levels: 4 values, at most 3");
  EXPECT_EQ(error(R"({"legs":[{},{"exponent":"x"}]})"), "legs[1].exponent: the text \"x\" is not an integer");
  EXPECT_EQ(error(R"({"time":"yesterday"})"), "time: time yesterday: not a time, e.g. 2025-12-20T10:00:00.123456789Z");
  EXPECT_EQ(error(R"({"ttl":true})"), "ttl: a boolean is not a duration");

  MsgBuffer<BookMsg> book(1, 1);
  EXPECT_EQ(errorOf([&] { BookMsg::FromJson(R"({"levels":[{},{}]})", *book); }),
            "levels: 2 elements, the capacity is 1");
  EXPECT_EQ(errorOf([&] { BookMsg::FromJson(R"({"trades":[{"qty":-1}]})", *book); }),
            "trades[0].qty: -1 is not an unsigned integer");
}

TEST(RecordText, Csv) {
  EXPECT_EQ(AllTypes::CsvHeader(), "active,i8,u16,i32,u64,f,d,name,side,time,ttl,price.mantissa,price.exponent,"
                                   "levels.0,levels.1,levels.2,legs.0.mantissa,legs.0.exponent,legs.1.mantissa,"
                                   "legs.1.exponent");
  const AllTypes all = sample();
  const std::string line = AllTypes::ToCsv(all);
  EXPECT_EQ(line, "true,-8,65535,-32,18446744073709551615,0.1,0.1,\"a\"\"b,c\",2,2025-12-20T10:00:00.5Z,1.5s,"
                  "12345,-2,1,-2,0,0,0,7,1");
  AllTypes back;
  std::memset(&back, 0x5A, sizeof(back));
  AllTypes::FromCsv(line + "\r\n", back);
  EXPECT_EQ(std::memcmp(&back, &all, sizeof(all)), 0);
  AllTypes::FromCsv(",,,,,,,,,,,,,,,,,,,", back);
  AllTypes zero{};
  EXPECT_EQ(std::memcmp(&back, &zero, sizeof(zero)), 0) << "empty cells are 0";
  AllTypes::FromCsv(",,,,,-0,-0,,,,,,,,,,,,,", back); // rapidjson reads -0 as the integer 0
  EXPECT_TRUE(std::signbit(back.f));
  EXPECT_TRUE(std::signbit(back.d));
  EXPECT_EQ(AllTypes::ToCsv(back), "false,0,0,0,0,-0,-0,,0,1970-01-01T00:00:00Z,0s,0,0,0,0,0,0,0,0,0");

  EXPECT_EQ(BookMsg::CsvHeader(), "instrumentId,seq,levels,trades");
  MsgBuffer<BookMsg> book(4, 2);
  book->instrumentId = 1;
  *book->levels().push() = {100, 5, 0};
  const std::string bookLine = BookMsg::ToCsv(*book);
  EXPECT_EQ(bookLine, R"(1,0,"[{""price"":100,""qty"":5}]",[])");
  MsgBuffer<BookMsg> other(4, 2);
  BookMsg::FromCsv(bookLine, *other);
  EXPECT_EQ(BookMsg::ToCsv(*other), bookLine);

  const auto error = [&](const char *line) { return errorOf([&] { AllTypes::FromCsv(line, back); }); };
  EXPECT_EQ(error("true,1"), "2 cells, AllTypes has 20 columns: " + AllTypes::CsvHeader());
  EXPECT_EQ(error("yes,,,,,,,,,,,,,,,,,,,"), "active: yes is not true or false");
  EXPECT_EQ(error(",,,,,,,,,,,,,,,,,x,,"), "legs.0.exponent: x is not an integer");
  EXPECT_EQ(error(",,,,,,,\"ab,,,,,,,,,,,,,,,,,,,"), "a quoted cell has no end quote");
  EXPECT_EQ(errorOf([&] { BookMsg::FromCsv("1,2,[{\"price\":1}],x", *other); }),
            "trades: wrong JSON at 0: Invalid value.");
}

TEST(RecordText, Symbols) {
  StockSym stock{};
  stock.h = MainSymbol::of("AAPL");
  stock.currency = 840;
  stock.lotSize = 100;
  EXPECT_EQ(StockSym::PrettyPrint(stock), "rt.Stock{h: {name: \"AAPL\"}, currency: 840, lotSize: 100}");
  EXPECT_EQ(StockSym::ToJson(stock), R"({"h":{"name":"AAPL"},"currency":840,"lotSize":100})");
  EXPECT_EQ(StockSym::CsvHeader(), "h.name,currency,lotSize");
  EXPECT_EQ(MainSymbol::PrettyPrint(MainSymbol::of("MSFT")), "main{name: \"MSFT\"}");
  StockSym back{};
  StockSym::FromCsv(StockSym::ToCsv(stock), back);
  EXPECT_TRUE(back.h == stock.h);
  EXPECT_EQ(back.lotSize, 100u);
}

// fromJson() gives where the fields the JSON names end: of a symbol, the level whose fields it names
TEST(RecordText, JsonNamedEnd) {
  const RecordInfo &stocks = symInfo<StockSym>();
  StockSym stock{};
  EXPECT_EQ(fromJson(stocks, R"({"h": {"name": "AAPL"}})", &stock), sizeof(MainSymbol)) << "the name only";
  EXPECT_EQ(fromJson(stocks, R"({"h": {"name": "AAPL"}, "currency": 840})", &stock), offsetof(StockSym, lotSize));
  EXPECT_EQ(fromJson(stocks, R"({"lotSize": 0, "h": {"name": "AAPL"}})", &stock), sizeof(StockSym)) << "even 0";
  EXPECT_EQ(fromJson(stocks, R"({"h": {}})", &stock), 0u);
  EXPECT_EQ(fromJson(stocks, "{}", &stock), 0u);
  AllTypes all{};
  EXPECT_EQ(fromJson(RecordInfoOf<AllTypes>::get(), R"({"price": {"mantissa": 1}})", &all),
            offsetof(AllTypes, price) + sizeof(int64_t))
      << "in a nested struct, the fields it names";
  EXPECT_EQ(fromJson(RecordInfoOf<AllTypes>::get(), R"({"levels": [1]})", &all), offsetof(AllTypes, _pad1))
      << "an array of values: all of it";
  MsgBuffer<BookMsg> book(4, 2);
  const RecordInfo &books = msgInfo<BookMsg>();
  EXPECT_EQ(fromJson(books, R"({"trades": []})", book.get()), books.dimsOffset + books.dims * sizeof(Dim))
      << "an array of the record: its descriptors";
  EXPECT_EQ(fromJson(books, R"({"seq": 1})", book.get()), offsetof(BookMsg, seq) + sizeof(BookMsg::seq));
}
