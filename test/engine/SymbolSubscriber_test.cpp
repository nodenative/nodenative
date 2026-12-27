// The SymbolSubscriber node: the symbols of a message name added to a table, each filled once
#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/SymbolNodes.hpp>

#include <cstddef>
#include <stdexcept>
#include <string>

using namespace native::engine;
using namespace test_msgs;

namespace sym_sub {

struct FlowSym {
  NN_SYM("ss.Flow", 1)
  MainSymbol h;
  uint32_t desk;
  uint32_t limit;
  NN_FIELDS(FlowSym, h, desk, limit)
};

/// A third level
struct LimitSym {
  NN_SYM("ss.Limit", 1)
  FlowSym h;
  int64_t maxQty;
  NN_FIELDS(LimitSym, h, maxQty)
};

/// Another hierarchy
struct PairSym {
  NN_SYM("ss.Pair", 1)
  uint32_t base;
  uint32_t quote;
  uint64_t hash() const { return (uint64_t(base) << 32) | quote; }
  bool operator==(const PairSym &) const = default;
  NN_FIELDS(PairSym, base, quote)
};

struct Venue {
  uint64_t id;
  NN_FIELDS(Venue, id)
};

/// Arrays after the parent
struct ListedSym {
  MainSymbol h;
  NN_VSYM("ss.Listed", 1, (Venue, venues))
  uint32_t lot;
  uint32_t _pad0;
  NN_FIELDS(ListedSym, h, lot)
};

} // namespace sym_sub

using namespace sym_sub;

namespace {

/// Publishes BoolMsg, which is not a symbol
class StatusNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _status = registerMsg<BoolMsg, NoSymbol>(params()["message"].asString()); }

private:
  Publisher _status;
};

/// Publishes the symbols it is given as messages of type T on the name of its params, like a source of rows would
template <typename T> class FeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    const std::vector<uint32_t> capacities(SymInfo<T>.dims, 2);
    _publisher =
        engine().registerMsg(*this, params()["message"].asString(), SymInfo<T>, MsgSymbols::none(), capacities);
  }
  PublishResult send(const void *symbol) { return _publisher.publish(UndefinedSymbol, symbol); }

private:
  Publisher _publisher;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<LimitSym>();
    r.addSymbol<PairSym>();
    r.addSymbol<ListedSym>();
    r.addMessage<BoolMsg>();
    r.addNode("FlowFeed", nodeFactory<FeedNode<FlowSym>>());
    r.addNode("LimitFeed", nodeFactory<FeedNode<LimitSym>>());
    r.addNode("NameFeed", nodeFactory<FeedNode<MainSymbol>>());
    r.addNode("PairFeed", nodeFactory<FeedNode<PairSym>>());
    r.addNode("ListedFeed", nodeFactory<FeedNode<ListedSym>>());
    r.addNode("StatusFeed", nodeFactory<StatusNode>());
    return r;
  }();
  return registry;
}

const std::string Limits = "symbols: [{ type: ss.Limit, capacity: 4 }]\n";

template <typename T> FeedNode<T> &feed(Engine &engine, const char *name) {
  return dynamic_cast<FeedNode<T> &>(*engine.findNode(name));
}

SymbolSubscriberNode &subscriber(Engine &engine) {
  return dynamic_cast<SymbolSubscriberNode &>(*engine.findNode("limits"));
}

LimitSym limit(const char *name, uint32_t desk, uint32_t max, int64_t maxQty) {
  LimitSym symbol{};
  symbol.h.h = MainSymbol::of(name);
  symbol.h.desk = desk;
  symbol.h.limit = max;
  symbol.maxQty = maxQty;
  return symbol;
}

std::string startError(const std::string &yaml) {
  Engine engine(registry());
  try {
    engine.configure(parseYaml(yaml, "test.yaml"));
    engine.start();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

} // namespace

TEST(SymbolSubscriber, FillsEachSymbolOnce) {
  Engine engine(registry());
  engine.configure(parseYaml(Limits + R"(
nodes:
  - { type: FlowFeed, name: flows, params: { message: Flows } }
  - { type: LimitFeed, name: limitFeed, params: { message: Flows2 } }
  - { type: SymbolSubscriber, name: limits, params: { symbols: ss.Limit, message: Flows } }
  - { type: SymbolSubscriber, name: limits2, params: { symbols: ss.Flow, message: Flows2 } }
)",
                             "test.yaml"));
  engine.start();
  SymbolTable<LimitSym> table = engine.getSymbolTable<LimitSym>();
  const SymbolStore &store = table.store();
  auto &flows = feed<FlowSym>(engine, "flows");
  auto &limits = feed<LimitSym>(engine, "limitFeed");
  SymbolSubscriberNode &node = subscriber(engine);

  const LimitSym a = limit("A", 1, 10, 5);
  EXPECT_EQ(flows.send(&a.h), PublishResult::Ok);
  ASSERT_EQ(store.size(), 1u) << "added";
  EXPECT_EQ(store.filled(0), sizeof(FlowSym)) << "the level of the message";
  EXPECT_EQ(table.at(0).h.limit, 10u);
  EXPECT_EQ(table.at(0).maxQty, 0);
  EXPECT_EQ(limits.send(&a), PublishResult::Ok);
  EXPECT_EQ(store.filled(0), sizeof(LimitSym)) << "the next level, through the other subscriber";
  EXPECT_EQ(table.at(0).maxQty, 5);

  LimitSym changed = limit("A", 2, 10, 5);
  flows.send(&changed.h);
  EXPECT_EQ(table.at(0).h.desk, 1u) << "filled once";
  EXPECT_EQ(node.received(), 2u);
  EXPECT_EQ(node.dropped(), 1u);
  flows.send(&a.h);
  EXPECT_EQ(node.dropped(), 1u) << "the same values";
  EXPECT_EQ(node.refused(), 0u);
  EXPECT_EQ(store.kept(), 1u) << "logged once";
  engine.stop();
}

// A level whose fields are all 0 is not filled: what a SymbolPublisher writes for the levels not filled yet
TEST(SymbolSubscriber, LevelsOfZerosAreNotFilled) {
  Engine engine(registry());
  engine.configure(parseYaml(Limits + R"(
nodes:
  - { type: LimitFeed, name: feed, params: { message: Limits } }
  - { type: SymbolSubscriber, name: limits, params: { symbols: ss.Limit, message: Limits } }
)",
                             "test.yaml"));
  engine.start();
  SymbolTable<LimitSym> table = engine.getSymbolTable<LimitSym>();
  const SymbolStore &store = table.store();
  auto &limits = feed<LimitSym>(engine, "feed");

  const LimitSym named = limit("B", 0, 0, 0);
  limits.send(&named);
  EXPECT_EQ(store.filled(0), sizeof(MainSymbol)) << "the identity only";
  const LimitSym full = limit("B", 3, 4, 5);
  limits.send(&full);
  EXPECT_EQ(store.filled(0), sizeof(LimitSym));
  EXPECT_EQ(table.at(0).h.desk, 3u);
  EXPECT_EQ(subscriber(engine).dropped(), 0u);

  const LimitSym deeper = limit("C", 0, 0, 7);
  limits.send(&deeper);
  EXPECT_EQ(store.filled(1), sizeof(LimitSym)) << "a level of zeros before a level with a value: filled";
  const LimitSym middle = limit("D", 0, 6, 0);
  limits.send(&middle);
  EXPECT_EQ(store.filled(2), sizeof(FlowSym));
  engine.stop();
}

TEST(SymbolSubscriber, LevelsAndFullTable) {
  Engine engine(registry());
  engine.configure(parseYaml(Limits + R"(
nodes:
  - { type: NameFeed, name: names, params: { message: Names } }
  - { type: SymbolSubscriber, name: limits, params: { symbols: ss.Flow, message: Names } }
)",
                             "test.yaml"));
  engine.start();
  auto &names = feed<MainSymbol>(engine, "names");
  for (const char *name : {"A", "B", "C", "D", "E", "A"}) {
    const MainSymbol symbol = MainSymbol::of(name);
    names.send(&symbol);
  }
  const SymbolStore &store = engine.getSymbolTable<LimitSym>().store();
  EXPECT_EQ(store.size(), 4u);
  EXPECT_EQ(store.filled(3), sizeof(MainSymbol)) << "a parent's struct";
  SymbolSubscriberNode &node = subscriber(engine);
  EXPECT_EQ(node.received(), 6u);
  EXPECT_EQ(node.refused(), 1u) << "E: the table is full";
  EXPECT_EQ(node.dropped(), 0u);
  EXPECT_EQ(&node.store(), &store);
  EXPECT_EQ(node.message(), "Names");
  engine.stop();
}

// A new symbol comes with its arrays, up to the capacities of the table
TEST(SymbolSubscriber, Arrays) {
  Engine engine(registry());
  engine.configure(parseYaml(R"(
symbols: [{ type: ss.Listed, capacity: 4, maxDims: [3] }]
nodes:
  - { type: ListedFeed, name: feed, params: { message: Listings } }
  - { type: SymbolSubscriber, name: limits, params: { symbols: ss.Listed, message: Listings } }
)",
                             "test.yaml"));
  engine.start();
  struct Sent {
    ListedSym symbol;
    Venue venues[2];
  } sent{};
  sent.symbol.h = MainSymbol::of("VOD");
  sent.symbol.lot = 5;
  sent.symbol.dims[0] = {uint32_t(offsetof(Sent, venues)), 2, 2, sizeof(Venue)};
  sent.venues[0].id = 7;
  sent.venues[1].id = 8;
  EXPECT_EQ(feed<ListedSym>(engine, "feed").send(&sent), PublishResult::Ok);
  SymbolTable<ListedSym> table = engine.getSymbolTable<ListedSym>();
  ASSERT_EQ(table.size(), 1u);
  EXPECT_EQ(table.at(0).lot, 5u);
  ASSERT_EQ(table.at(0).venues().size(), 2u);
  EXPECT_EQ(table.at(0).venues()[1].id, 8u);
  EXPECT_EQ(table.at(0).venues().capacity(), 3u);
  EXPECT_EQ(subscriber(engine).dropped(), 0u) << "the descriptors of the arrays are not fields";

  sent.symbol.h = MainSymbol::of("BP");
  sent.symbol.lot = 0;
  EXPECT_EQ(feed<ListedSym>(engine, "feed").send(&sent), PublishResult::Ok);
  ASSERT_EQ(table.size(), 2u);
  EXPECT_EQ(table.store().filled(1), sizeof(MainSymbol)) << "a level of zeros: its descriptors are not values";
  EXPECT_EQ(table.at(1).venues().size(), 2u) << "a new symbol's arrays";
  engine.stop();
}

TEST(SymbolSubscriber, Errors) {
  const std::string subscriber =
      "  - { type: SymbolSubscriber, name: limits, params: { symbols: ss.Limit, message: X } }\n";
  EXPECT_EQ(startError(Limits + "nodes:\n" + subscriber),
            "node limits, preStartReceive: symbol subscriber limits: message X has no publisher");
  EXPECT_NE(startError("symbols: [{ type: ss.Limit, capacity: 4 }, { type: ss.Pair, capacity: 4 }]\nnodes:\n" +
                       subscriber + "  - { type: PairFeed, name: pairs, params: { message: X } }\n")
                .find("message X of type ss.Pair version 1 (8 bytes) is not a level of the table ss.Limit of symbol "
                      "subscriber limits, or tells its symbols apart with another type"),
            std::string::npos);
  EXPECT_NE(
      startError(Limits + "nodes:\n" + subscriber + "  - { type: StatusFeed, name: status, params: { message: X } }\n")
          .find("message X of type bool version 1 (8 bytes) is not a symbol type: symbol subscriber limits adds "
                "its messages to the table ss.Limit as symbols"),
      std::string::npos);
  EXPECT_EQ(startError("nodes: [{ type: SymbolSubscriber, name: limits, params: { message: X } }]"),
            "test.yaml:1:57: SymbolSubscriber: symbols is missing, the type of the table it fills");
}
