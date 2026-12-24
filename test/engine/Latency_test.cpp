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

/// Measures a stage "work", with the buckets of the latency section
class TimedNode : public NodeBase {
public:
  TimedNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
    LatencyOptions options;
    options.buckets = engine.latencyConfig().buckets;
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
  void init() override {
    subscribeMsg<LatencyMsg, NoSymbol, &LatencySink::onLatency>(subscribeName("latency", "Latency"));
  }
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
            "test.yaml:1:18: unknown key every in latency: interval, thread, message, startOffset, bucketSize, "
            "bucketCount");
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {bucketSize: 100ns}\n")); }),
            "test.yaml:1:23: bucketSize: a power of 2 nanoseconds (1ns, 2ns, 4ns ... 32ns, 64ns ...), not 100ns");
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {bucketCount: 0}\n")); }),
            "test.yaml:1:24: bucketCount: 1 to 16777216, not 0");
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {interval: 100us}\n")); }),
            "test.yaml:1:21: interval: 1ms at least");
  EXPECT_EQ(errorOf([&] { configured.configure(yaml("latency: {message: ''}\n")); }),
            "test.yaml:1:10: the latency message needs a name");
  EXPECT_EQ(errorOf([&] {
              configured.configure(yaml("nodes:\n  - {type: LatencyMonitor, thread: x, params: {interval: 1s}}\n"));
            }),
            "test.yaml:2:47: a LatencyMonitor has no params: the latency section of the config has them");
}

// The section alone adds the monitor, on a thread of the threads section, with the buckets of the nodes; it logs and
// publishes what the nodes ask
TEST(Latency, Monitor) {
  Engine engine(registry());
  engine.configure(yaml(R"(
threads:
  - {name: stats, io: busy}
latency: {interval: 1h, thread: stats, message: Lat, startOffset: 1us, bucketSize: 1ns, bucketCount: 200000}
nodes:
  - {type: TimedNode, name: logged, thread: work}
  - {type: TimedNode, name: published, thread: work, params: {log: false, publish: true}}
  - {type: TimedNode, name: both, thread: work, params: {publish: true}}
  - {type: TimedNode, name: noThread}
  - {type: LatencySink, subscribe: {latency: Lat}}
)"));
  auto &monitor = dynamic_cast<LatencyMonitorNode &>(*engine.findNode("latency"));
  EXPECT_EQ(monitor.thread(), "stats");
  EXPECT_EQ(engine.findThread("stats")->options().mode, ThreadMode::Busy);
  engine.start();
  auto *logged = dynamic_cast<TimedNode &>(*engine.findNode("logged")).latency;
  auto *published = dynamic_cast<TimedNode &>(*engine.findNode("published")).latency;
  auto *both = dynamic_cast<TimedNode &>(*engine.findNode("both")).latency;
  auto *noThread = dynamic_cast<TimedNode &>(*engine.findNode("noThread")).latency;
  EXPECT_EQ(published->options().startOffset, 1us);
  EXPECT_EQ(published->options().bucketCount, 200000u);
  EngineThread &work = *engine.findThread("work");
  work.call([&] {
    for (uint64_t i = 1; i <= 100; ++i) {
      logged->recordNanos(i);           // lower outliers
      published->recordNanos(i * 1000); // 1us to 100us
    }
    both->recordNanos(5000);
  });
  noThread->recordNanos(3000); // this thread: it answers only when it records again
  const auto collect = [&] { engine.findThread("stats")->call([&] { monitor.collect(); }); };
  collect(); // the timer of the thread work answers for its nodes
  EXPECT_EQ(monitor.logged(), 2u);
  EXPECT_EQ(monitor.published(), 2u);
  collect();
  EXPECT_EQ(monitor.logged(), 2u) << "nothing measured: nothing logged";

  auto &sink = dynamic_cast<LatencySink &>(*engine.findNode("LatencySink"));
  {
    std::lock_guard lock(sink.mutex);
    ASSERT_EQ(sink.messages.size(), 2u);
    const LatencyMsg &first = sink.messages[0];
    EXPECT_STREQ(first.node, "published");
    EXPECT_STREQ(first.stage, "work");
    EXPECT_EQ(first.count, 100u);
    EXPECT_EQ(first.lowerOutliers, 0u);
    EXPECT_EQ(first.upperOutliers, 0u);
    EXPECT_EQ(first.min, 1us);
    EXPECT_EQ(first.max, 100us);
    EXPECT_EQ(first.mean, 50500ns);
    EXPECT_EQ(first.p50, 50us);
    EXPECT_EQ(first.p99, 99us);
    EXPECT_STREQ(sink.messages[1].node, "both");
    EXPECT_EQ(sink.messages[1].count, 1u);
  }

  // The node without a thread answers when it records again: its first measure is reported then, not lost
  noThread->recordNanos(4000);
  collect();
  EXPECT_EQ(monitor.logged(), 3u);
  EXPECT_EQ(noThread->collected(), 1u);

  // What is measured before the stop is reported at the stop
  work.call([&] { both->recordNanos(7000); });
  engine.stop();
  EXPECT_EQ(monitor.published(), 3u);
  std::lock_guard lock(sink.mutex);
  EXPECT_EQ(sink.messages.back().count, 1u);
  EXPECT_EQ(sink.messages.back().min, 7us);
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
  EXPECT_NE(json.find("\"upperOutliers\":0"), std::string::npos) << json;

  Engine engine(registry());
  const std::string name(60, 'n');
  engine.addNode(yaml("{type: TimedNode, name: " + name + ", thread: work, params: {publish: true}}"));
  engine.addNode(yaml("{type: LatencySink}"));
  engine.start();
  engine.findThread("work")->call([&] { dynamic_cast<TimedNode &>(*engine.findNode(name)).latency->recordNanos(1); });
  auto &monitor = dynamic_cast<LatencyMonitorNode &>(*engine.findNode("latency"));
  EXPECT_EQ(monitor.thread(), "latency");
  engine.findThread("latency")->call([&] { monitor.collect(); });
  auto &sink = dynamic_cast<LatencySink &>(*engine.findNode("LatencySink"));
  std::lock_guard lock(sink.mutex);
  ASSERT_EQ(sink.messages.size(), 1u);
  EXPECT_EQ(std::string(sink.messages[0].node), name.substr(0, 47));
}
