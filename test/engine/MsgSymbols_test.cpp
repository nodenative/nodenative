// The symbol type that each publisher, subscriber and reader of a message names, checked at the start
#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/LvcNode.hpp>
#include <native/engine/Node.hpp>

#include <stdexcept>
#include <string>

using namespace native::engine;
using namespace test_msgs;

namespace msg_syms {

struct StockSym {
  NN_SYM("ms.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

struct StockV2Sym {
  NN_SYM("ms.Stock", 2)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  double tickSize;
};

/// A third level
struct OptionSym {
  NN_SYM("ms.Option", 1)
  StockSym h;
  int64_t strike;
};

/// A sibling of StockSym
struct FutureSym {
  NN_SYM("ms.Future", 1)
  MainSymbol h;
  uint64_t expiry;
};

} // namespace msg_syms

using namespace msg_syms;

namespace {

/// Publishes Book about symbols of type S
template <typename S> class BookFeed : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _book = registerMsg<BoolMsg, S>(publishName("book", "Book")); }

private:
  Publisher _book;
};

/// Subscribes to Book with symbols of type S
template <typename S> class BookWatch : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { subscribeMsg<BoolMsg, S, &BookWatch::onBook>(subscribeName("book", "Book")); }
  void onBook(SymbolId, const BoolMsg &) {}
};

/// Reads Book from the Disruptor node bus, with symbols of type S
template <typename S> class BusReader : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, "bus");
    _bus.template subscribeMsg<BoolMsg, S, &BusReader::onBook>("Book");
  }
  void onBook(SymbolId, const BoolMsg &) {}

private:
  DisruptorSubscriber _bus;
};

/// Reads Book from an LVC node, with symbols of type S
template <typename S> class LvcReader : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _book = engine().template addLvcSubscriber<S>(this, "Book"); }

private:
  LvcSubscriber _book;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<StockSym>();
    r.addSymbol<StockV2Sym>();
    r.addSymbol<OptionSym>();
    r.addSymbol<FutureSym>();
    r.addMessage<BoolMsg>();
    r.addNode("FeedStock", nodeFactory<BookFeed<StockSym>>());
    r.addNode("FeedFuture", nodeFactory<BookFeed<FutureSym>>());
    r.addNode("FeedMain", nodeFactory<BookFeed<MainSymbol>>());
    r.addNode("FeedNone", nodeFactory<BookFeed<NoSymbol>>());
    r.addNode("WatchStock", nodeFactory<BookWatch<StockSym>>());
    r.addNode("WatchStockV2", nodeFactory<BookWatch<StockV2Sym>>());
    r.addNode("WatchOption", nodeFactory<BookWatch<OptionSym>>());
    r.addNode("WatchFuture", nodeFactory<BookWatch<FutureSym>>());
    r.addNode("WatchMain", nodeFactory<BookWatch<MainSymbol>>());
    r.addNode("WatchNone", nodeFactory<BookWatch<NoSymbol>>());
    r.addNode("BusStock", nodeFactory<BusReader<StockSym>>());
    r.addNode("BusFuture", nodeFactory<BusReader<FutureSym>>());
    r.addNode("LvcFuture", nodeFactory<LvcReader<FutureSym>>());
    return r;
  }();
  return registry;
}

/// Configures an engine with a YAML config and starts it: the error, or "no error"
std::string startError(const std::string &yaml) {
  Engine engine(registry());
  engine.configure(parseYaml(yaml, "test.yaml"));
  try {
    engine.start();
  } catch (const std::invalid_argument &e) {
    return e.what();
  } catch (const std::exception &e) {
    return std::string("another error: ") + e.what();
  }
  return "no error";
}

const std::string Header = "the publishers, subscribers and readers of these messages name symbols that don't fit "
                           "together, one table (any of its levels and versions) or NoSymbol:";

} // namespace

TEST(EngineMsgSymbols, LevelsAndVersionsFit) {
  EXPECT_EQ(startError("symbols: [{ type: ms.Option, capacity: 4 }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedStock }\n"
                       "  - { name: main, type: WatchMain }\n"
                       "  - { name: v2, type: WatchStockV2 }\n"
                       "  - { name: option, type: WatchOption }\n"),
            "no error")
      << "the table of the most derived type, Option: its levels Stock and Main, any version";
  EXPECT_EQ(startError("nodes:\n"
                       "  - { name: feed, type: FeedNone }\n"
                       "  - { name: watch, type: WatchNone }\n"),
            "no error")
      << "about no symbol, without tables";
}

TEST(EngineMsgSymbols, Conflicts) {
  EXPECT_EQ(startError("symbols: [{ type: ms.Stock, capacity: 4 }, { type: ms.Future, capacity: 4 }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedStock }\n"
                       "  - { name: a, type: WatchFuture }\n"
                       "  - { name: b, type: WatchStock }\n"
                       "  - { name: c, type: WatchMain }\n"),
            Header + "\n  Book: ms.Stock for publisher feed, subscriber b; ms.Future for subscriber a; main for "
                     "subscriber c")
      << "Future is not a level of Stock";
  EXPECT_EQ(startError("symbols: [{ type: ms.Stock, capacity: 4 }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedNone }\n"
                       "  - { name: watch, type: WatchStock }\n"),
            Header + "\n  Book: none for publisher feed; ms.Stock for subscriber watch");
  EXPECT_EQ(startError("nodes:\n"
                       "  - { name: feed, type: FeedStock }\n"
                       "  - { name: watch, type: WatchMain }\n"),
            Header + "\n  Book: symbol type ms.Stock is not activated");
  EXPECT_EQ(startError("symbols: [{ type: ms.Stock, capacity: 4 }, { type: ms.Future, capacity: 4 }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedMain }\n"
                       "  - { name: watch, type: WatchMain }\n"),
            Header + "\n  Book: symbol type main is the parent of two tables, ms.Stock and ms.Future: use their types");
  EXPECT_EQ(startError("symbols: [{ type: main, capacity: 4 }, { type: ms.Stock, capacity: 4 }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedStock }\n"
                       "  - { name: watch, type: WatchMain }\n"),
            Header + "\n  Book: the table ms.Stock; main for subscriber watch")
      << "main has a table of its own";
}

TEST(EngineMsgSymbols, EveryNameInOneError) {
  EXPECT_EQ(startError("symbols: [{ type: ms.Stock, capacity: 4 }, { type: ms.Future, capacity: 4 }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedStock }\n"
                       "  - { name: watch, type: WatchFuture }\n"
                       "  - { name: status, type: FeedNone, publish: { book: Status } }\n"
                       "  - { name: statusWatch, type: WatchStock, subscribe: { book: Status } }\n"),
            Header + "\n  Book: ms.Stock for publisher feed; ms.Future for subscriber watch"
                     "\n  Status: none for publisher status; ms.Stock for subscriber statusWatch");
}

TEST(EngineMsgSymbols, Readers) {
  const std::string tables = "symbols: [{ type: ms.Stock, capacity: 4 }, { type: ms.Future, capacity: 4 }]\n";
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: bus, type: Disruptor, params: { capacity: 8, messages: [Book] } }\n"
                                "  - { name: feed, type: FeedStock }\n"
                                "  - { name: reader, type: BusStock }\n"),
            "no error")
      << "the Disruptor carries any symbols";
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: bus, type: Disruptor, params: { capacity: 8, messages: [Book] } }\n"
                                "  - { name: feed, type: FeedStock }\n"
                                "  - { name: reader, type: BusFuture }\n"),
            Header + "\n  Book: ms.Stock for publisher feed; ms.Future for reader reader");
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: lvc, type: LVC, params: { symbols: ms.Stock, messages: [Book] } }\n"
                                "  - { name: feed, type: FeedStock }\n"
                                "  - { name: reader, type: LvcFuture }\n"),
            Header + "\n  Book: ms.Stock for publisher feed; ms.Stock or none for subscriber lvc; ms.Future for "
                     "reader reader");
  EXPECT_EQ(startError(tables + "messages: [{ name: Book, type: bool, symbols: ms.Future }]\n"
                                "nodes:\n"
                                "  - { name: feed, type: FeedStock }\n"),
            Header + "\n  Book: ms.Stock for publisher feed; ms.Future for the config");
  EXPECT_EQ(startError("messages: [{ name: Book, type: bool, symbols: none }]\n"
                       "nodes:\n"
                       "  - { name: feed, type: FeedNone }\n"),
            "no error");
  EXPECT_THROW(startError("messages: [{ name: Book, type: bool, symbols: ms.Nope }]\n"), ConfigError);
}

TEST(EngineMsgSymbols, CarriersOfTheConfig) {
  // A node with the symbols of a table takes the names about no symbol too, and refuses another table
  const std::string tables = "symbols: [{ type: main, capacity: 4 }, { type: ms.Future, capacity: 4 }]\n";
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: printer, type: MsgPrinter, params: { symbols: main, messages: [Book, "
                                "Status] } }\n"
                                "  - { name: feed, type: FeedMain }\n"
                                "  - { name: status, type: FeedNone, publish: { book: Status } }\n"
                                "  - { name: watch, type: WatchNone, subscribe: { book: Status } }\n"),
            "no error");
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: lvc, type: LVC, params: { symbols: main, messages: [Book] } }\n"
                                "  - { name: feed, type: FeedFuture }\n"),
            Header + "\n  Book: the table ms.Future; main for subscriber lvc");
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: printer, type: MsgPrinter, params: { messages: [Book], symbols: main } }\n"
                                "  - { name: feed, type: FeedFuture }\n"),
            Header + "\n  Book: the table ms.Future; main for subscriber printer");
  EXPECT_EQ(startError(tables + "nodes:\n"
                                "  - { name: printer, type: MsgPrinter, params: { messages: [Book] } }\n"
                                "  - { name: feed, type: FeedFuture }\n"),
            "no error")
      << "without symbols: any";
}

TEST(EngineMsgSymbols, Dispatcher) {
  Dispatcher book("Book", msgInfo<BoolMsg>());
  book.publisher<BoolMsg, StockSym>();
  book.publisher<BoolMsg, StockSym>();
  EXPECT_EQ(book.publishers().size(), 1u) << "kept once";
  int received = 0;
  auto onBook = [&](SymbolId, const BoolMsg &) { ++received; };
  book.subscribe<BoolMsg, MainSymbol>(onBook);
  book.subscribe<BoolMsg, StockV2Sym>(onBook);
  std::string conflict = "x";
  const MsgSymbols symbols = book.symbols({}, &conflict);
  EXPECT_EQ(conflict, "");
  EXPECT_EQ(symbols.kind, MsgSymbols::Type);
  EXPECT_EQ(symbols.type, &symInfo<StockV2Sym>()) << "the newest version of the most derived type";
  EXPECT_EQ(symbols.text(), "ms.Stock");

  const Dispatcher::Endpoint reader{nullptr, nullptr, msgSymbols<FutureSym>()};
  book.symbols({&reader, 1}, &conflict);
  EXPECT_EQ(conflict, "ms.Stock for publisher (no node), subscriber (no node); main for subscriber (no node); "
                      "ms.Future for the config");

  book.subscribe<BoolMsg, NoSymbol>(onBook);
  try {
    book.start();
    FAIL() << "no error";
  } catch (const std::invalid_argument &e) {
    EXPECT_STREQ(e.what(), "message Book: symbols that don't fit together, ms.Stock for publisher (no node), "
                           "subscriber (no node); main for subscriber (no node); none for subscriber (no node)");
  }

  Dispatcher status("Status", msgInfo<BoolMsg>());
  status.publisher<BoolMsg, NoSymbol>();
  status.subscribe(msgInfo<BoolMsg>(), MsgSymbols::any(), [](void *, SymbolId, const void *) {}, nullptr);
  EXPECT_EQ(status.symbols().kind, MsgSymbols::None);
  status.start();
}
