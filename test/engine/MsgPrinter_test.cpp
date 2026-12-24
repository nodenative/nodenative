#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/Engine.hpp>
#include <native/engine/MsgPrinterNode.hpp>
#include <native/engine/Registry.hpp>

#include <stdexcept>
#include <string>

using namespace native::engine;
using namespace test_msgs;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

ConfigValue node(const char *type, const char *name, ConfigValue params = {}) {
  ConfigValue entry = ConfigValue::map();
  entry.setLocation(std::string("test.yaml:") + name);
  entry.set("type", type);
  entry.set("name", name);
  if (!params.isNull()) {
    entry.set("params", std::move(params)).setLocation(std::string("test.yaml:") + name + ".params");
  }
  return entry;
}

ConfigValue
printer(std::initializer_list<const char *> messages, const char *format = nullptr, const char *symbols = nullptr) {
  ConfigValue params = ConfigValue::map();
  ConfigValue &list = params.set("messages", ConfigValue::list());
  for (const char *message : messages) {
    list.push(message).setLocation(std::string("test.yaml:") + message);
  }
  if (format != nullptr) {
    params.set("format", format).setLocation("test.yaml:format");
  }
  if (symbols != nullptr) {
    params.set("symbols", symbols);
  }
  return node("MsgPrinter", "printer", std::move(params));
}

// Publishes Orders, BookUS and Status (BoolMsg, which has no NN_FIELDS)
class PrintedFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _orders = registerMsg<OrderMsg, MainSymbol>("Orders");
    _book = registerMsg<BookMsg, MainSymbol>("BookUS", {4, 2});
    _status = registerMsg<BoolMsg, NoSymbol>("Status");
  }
  void order(SymbolId symbol, uint64_t id) {
    OrderMsg msg{};
    msg.orderId = id;
    msg.price = int64_t(id) * 10;
    msg.qty = 3;
    EXPECT_EQ(_orders.publish(symbol, msg), PublishResult::Ok);
  }
  void book(SymbolId symbol) {
    MsgBuffer<BookMsg> book(4, 2);
    book->seq = 9;
    *book->levels().push() = {100, 5, 0};
    EXPECT_EQ(_book.publish(symbol, *book), PublishResult::Ok);
  }
  void status() {
    BoolMsg msg{};
    msg.value = 1;
    EXPECT_EQ(_status.publish(UndefinedSymbol, msg), PublishResult::Ok);
  }

private:
  Publisher _orders, _book, _status;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<BookMsg>();
    r.addMessage<BoolMsg>();
    r.addNode("PrintedFeedNode", nodeFactory<PrintedFeedNode>());
    return r;
  }();
  return registry;
}

} // namespace

TEST(EngineMsgPrinter, Pretty) {
  Engine engine(registry());
  engine.addSymbolTable("main", 8);
  const SymbolId aapl = engine.getSymbolTable<MainSymbol>().getIndex(MainSymbol::of("AAPL"));
  engine.addNode(printer({"Orders", "/Book.*/", "Status"}, nullptr, "main"));
  engine.addNode(node("PrintedFeedNode", "feed"));
  engine.start();
  auto &print = *dynamic_cast<MsgPrinterNode *>(engine.findNode("printer"));
  EXPECT_EQ(print.messages(), (std::vector<std::string>{"Orders", "BookUS", "Status"}));

  auto &feed = *dynamic_cast<PrintedFeedNode *>(engine.findNode("feed"));
  feed.order(aapl, 7);
  feed.order(5, 8); // not in the table
  feed.book(aapl);
  feed.status();
  EXPECT_EQ(print.printed(), 4u);

  const Dispatcher &orders = *engine.findDispatcher("Orders");
  OrderMsg order{7, 70, 3, 0};
  EXPECT_EQ(print.format(orders, aapl, &order), "Orders AAPL: trading.Order{orderId: 7, price: 70, qty: 3}");
  EXPECT_EQ(print.format(orders, 5, &order).substr(0, 10), "Orders #5:");
  MsgBuffer<BookMsg> book(4, 2);
  book->seq = 9;
  *book->levels().push() = {100, 5, 0};
  EXPECT_EQ(print.format(*engine.findDispatcher("BookUS"), aapl, book.get()),
            "BookUS AAPL: md.Book{instrumentId: 0, seq: 9, levels: [{price: 100, qty: 5}], trades: []}");
  BoolMsg status{1, {}};
  EXPECT_EQ(print.format(*engine.findDispatcher("Status"), UndefinedSymbol, &status),
            "Status -: bool (8 bytes, no NN_FIELDS)");
  engine.stop();
}

TEST(EngineMsgPrinter, Json) {
  Engine engine(registry());
  engine.addSymbolTable("main", 4); // the IDs the feed publishes
  engine.addNode(printer({"Orders"}, "json"));
  engine.addNode(node("PrintedFeedNode", "feed"));
  engine.start();
  auto &print = *dynamic_cast<MsgPrinterNode *>(engine.findNode("printer"));
  OrderMsg order{7, 70, 3, 0};
  EXPECT_EQ(print.format(*engine.findDispatcher("Orders"), 2, &order),
            R"(Orders #2: {"orderId":7,"price":70,"qty":3})");
  engine.stop();
}

TEST(EngineMsgPrinter, Errors) {
  Engine engine(registry());
  EXPECT_EQ(errorOf([&] { engine.addNode(printer({"Orders"}, "xml")); }), "test.yaml:format: format: pretty or json");
  EXPECT_EQ(errorOf([&] { engine.addNode(printer({"/Orders(/"})); }).rfind("test.yaml:/Orders(/: ", 0), 0u);
  ConfigValue params = ConfigValue::map();
  params.set("messages", ConfigValue::list()).push("Orders");
  params.set("level", "info");
  const std::string unknown = errorOf([&] { engine.addNode(node("MsgPrinter", "printer", params)); });
  EXPECT_NE(unknown.find("unknown key level in the params of a MsgPrinter: messages, format, symbols"),
            std::string::npos)
      << unknown;

  engine.addNode(printer({"Trades"}));
  const std::string start = errorOf([&] { engine.start(); });
  EXPECT_NE(start.find("msg printer printer prints no message: no message name with a publisher matches Trades"),
            std::string::npos)
      << start;
}
