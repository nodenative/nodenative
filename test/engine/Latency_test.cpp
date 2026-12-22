#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/LatencyMonitorNode.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/Registry.hpp>

#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

using namespace native::engine;
namespace util = native::util;
using namespace std::chrono_literals;

namespace {

/// Measures a stage "work" (params: latency as a network node reads it is not needed: it asks the engine itself)
class TimedNode : public NodeBase {
public:
  TimedNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
    LatencyOptions options;
    options.log = params()["log"].isNull() || params()["log"].asBool();
    options.publish = !params()["publish"].isNull() && params()["publish"].asBool();
    latency = &engine.addLatency(*this, "work", options);
  }
  util::LatencyReporter *latency;
};

/// Keeps the LatencyMsg of the name it is given
class LatencySink : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { subscribeMsg<LatencyMsg, &LatencySink::onLatency>(subscribeName("latency", "Latency")); }
  void onLatency(SymbolId, const LatencyMsg &msg) {
    std::lock_guard lock(mutex);
    messages.push_back(msg);
  }
  std::mutex mutex;
  std::vector<LatencyMsg> messages;
};

Registry &registry() {
  static Registry r = [] {
    Registry made;
    made.addNode("TimedNode", nodeFactory<TimedNode>());
    made.addNode("LatencySink", nodeFactory<LatencySink>());
    return made;
  }();
  return r;
}

std::string errorOf(auto &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

ConfigValue yaml(std::string_view text) { return parseYaml(text, "test.yaml"); }

} // namespace

TEST(Latency, NoMonitorWithoutLatency) {
  Engine engine(registry());
  engine.configure(yaml("nodes:\n  - {type: LatencySink, thread: a}\n"));
  EXPECT_EQ(engine.nodeCount(), 1u);
  EXPECT_EQ(engine.findNode("latency"), nullptr);
}

TEST(Latency, Errors) {
  Engine engine(registry());
  engine.addNode(yaml("{type: TimedNode, name: t}"));
  const NodeBase &node = *engine.findNode("t");
  EXPECT_EQ(errorOf([&] { engine.addLatency(node, "work", {true, false}); }), "node t has the latency work twice");
  EXPECT_EQ(errorOf([&] { engine.addLatency(node, "other", {}); }),
            "node t: a latency other that is neither logged nor published");
  EXPECT_EQ(errorOf([&] { engine.addLatency(node, "a stage too long", {true, false}); }),
            "node t: a latency stage of 1 to 15 characters, not \"a stage too long\"");
  EXPECT_EQ(errorOf([&] { engine.setLatencyConfig({.interval = 0s}); }), "the latency interval must be positive");
  EXPECT_EQ(errorOf([&] { engine.setLatencyConfig({.thread = ""}); }), "the latency monitor needs a thread of its own");
  EXPECT_EQ(errorOf([&] { engine.setLatencyConfig({.message = ""}); }), "the latency message needs a name");
  engine.start();
  EXPECT_NE(engine.findNode("latency"), nullptr) << "added at the start";
  EXPECT_EQ(errorOf([&] { engine.addLatency(node, "late", {true, false}); }),
            "node t adds a latency after the start: in its constructor or init()");
  EXPECT_EQ(errorOf([&] { engine.setLatencyConfig({}); }), "the latency config is set before start()");
  engine.stop();

  // The config's section
  Engine configured(registry());
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {every: 1s}\n")); }),
            "test.yaml:1:18: unknown key every in latency: interval, thread, message");
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {interval: 100us}\n")); }),
            "test.yaml:1:21: interval: 1ms at least");
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {message: ''}\n")); }),
            "test.yaml:1:10: the latency message needs a name");
  EXPECT_EQ(errorOf([&] {
              configured.configure(yaml("nodes:\n  - {type: LatencyMonitor, thread: x, params: {interval: 1s}}\n"));
            }),
            "test.yaml:2:47: a LatencyMonitor has no params: the latency section of the config has them");
}

// The section alone adds the monitor, on a thread of the threads section; it logs and publishes what the nodes ask
TEST(Latency, Monitor) {
  Engine engine(registry());
  engine.configure(yaml(R"(
threads:
  - {name: stats, io: busy}
latency: {interval: 1h, thread: stats, message: Lat}
nodes:
  - {type: TimedNode, name: logged}
  - {type: TimedNode, name: published, params: {log: false, publish: true}}
  - {type: TimedNode, name: both, params: {publish: true}}
  - {type: LatencySink, subscribe: {latency: Lat}}
)"));
  auto &monitor = dynamic_cast<LatencyMonitorNode &>(*engine.findNode("latency"));
  EXPECT_EQ(monitor.thread(), "stats");
  EXPECT_EQ(engine.findThread("stats")->options().mode, ThreadMode::Busy);
  engine.start();
  auto *logged = dynamic_cast<TimedNode &>(*engine.findNode("logged")).latency;
  auto *published = dynamic_cast<TimedNode &>(*engine.findNode("published")).latency;
  auto *both = dynamic_cast<TimedNode &>(*engine.findNode("both")).latency;
  for (uint64_t ticks = 1; ticks <= 100; ++ticks) {
    logged->record(ticks);
    published->record(ticks * 1000);
  }
  both->record(5);
  engine.findThread("stats")->call([&] { monitor.collect(); });
  EXPECT_EQ(monitor.logged(), 2u);
  EXPECT_EQ(monitor.published(), 2u);
  engine.findThread("stats")->call([&] { monitor.collect(); });
  EXPECT_EQ(monitor.logged(), 2u) << "nothing measured: nothing logged";

  auto &sink = dynamic_cast<LatencySink &>(*engine.findNode("LatencySink"));
  {
    std::lock_guard lock(sink.mutex);
    ASSERT_EQ(sink.messages.size(), 2u);
    const LatencyMsg &first = sink.messages[0];
    EXPECT_STREQ(first.node, "published");
    EXPECT_STREQ(first.stage, "work");
    EXPECT_EQ(first.count, 100u);
    EXPECT_EQ(first.min, util::ticksToDuration(1000));
    EXPECT_EQ(first.max, util::ticksToDuration(100'000));
    EXPECT_EQ(first.mean, util::ticksToDuration(50'500));
    EXPECT_NEAR(double(first.p50.count()), double(util::ticksToDuration(50'000).count()),
                double(util::ticksToDuration(50'000).count()) / 64);
    EXPECT_STREQ(sink.messages[1].node, "both");
    EXPECT_EQ(sink.messages[1].count, 1u);
  }
  // What is measured before the stop is reported at the stop
  both->record(7);
  engine.stop();
  EXPECT_EQ(monitor.published(), 3u);
  std::lock_guard lock(sink.mutex);
  EXPECT_EQ(sink.messages.back().count, 1u);
  EXPECT_EQ(sink.messages.back().min, util::ticksToDuration(7));
}

// A long node name is cut in the message, and the message has a text form
TEST(Latency, Message) {
  LatencyMsg msg{};
  msg.count = 3;
  msg.p50 = 1500ns;
  std::strcpy(msg.node, "out");
  std::strcpy(msg.stage, "send");
  const std::string json = LatencyMsg::ToJson(msg);
  EXPECT_NE(json.find("\"p50\":"), std::string::npos) << json;
  EXPECT_NE(json.find("\"stage\":\"send\""), std::string::npos) << json;

  Engine engine(registry());
  const std::string name(60, 'n');
  engine.addNode(yaml("{type: TimedNode, name: " + name + ", params: {publish: true}}"));
  engine.addNode(yaml("{type: LatencySink}"));
  engine.start();
  dynamic_cast<TimedNode &>(*engine.findNode(name)).latency->record(1);
  auto &monitor = dynamic_cast<LatencyMonitorNode &>(*engine.findNode("latency"));
  EXPECT_EQ(monitor.thread(), "latency");
  engine.findThread("latency")->call([&] { monitor.collect(); });
  auto &sink = dynamic_cast<LatencySink &>(*engine.findNode("LatencySink"));
  std::lock_guard lock(sink.mutex);
  ASSERT_EQ(sink.messages.size(), 1u);
  EXPECT_EQ(std::string(sink.messages[0].node), name.substr(0, 47));
}
