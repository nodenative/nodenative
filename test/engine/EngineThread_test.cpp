#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/Timer.hpp>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/EngineThread.hpp>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace native;
using namespace native::engine;
using namespace test_msgs;
using namespace std::chrono_literals;

namespace {

template <typename F> bool waitFor(F &&condition, std::chrono::milliseconds timeout = 2000ms) {
  const auto end = std::chrono::steady_clock::now() + timeout;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

// The threads of the phases of each node
std::mutex phasesMutex;
std::map<std::string, std::vector<std::thread::id>> phases;

void record(const std::string &node) {
  std::lock_guard<std::mutex> lock(phasesMutex);
  phases[node].push_back(std::this_thread::get_id());
}

/// Records the thread of each phase; between startReceive and stopReceive a poller counts the rounds of its thread
class PhaseNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    record(name());
    if (params().has("fail")) {
      throw std::runtime_error("boom");
    }
  }
  void preStartReceive() override { record(name()); }
  void startReceive() override {
    record(name());
    if (EngineThread *thread = engineThread()) {
      _poller = thread->addPoller([this] {
        rounds.fetch_add(1, std::memory_order_relaxed);
        return false;
      });
    }
  }
  void startPublish() override { record(name()); }
  void stopPublish() override { record(name()); }
  void stopReceive() override {
    record(name());
    if (EngineThread *thread = engineThread()) {
      thread->removePoller(_poller);
    }
  }
  std::atomic<uint64_t> rounds{0};

private:
  uint64_t _poller = 0;
};

/// Publishes count Orders from a timer of its thread
class TimedFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _orders = registerMsg<OrderMsg, NoSymbol>("Orders"); }
  void startPublish() override {
    _timer = engineThread()->startTimer(1ms, [this] {
      for (int i = 0; i < 10 && _sent < uint64_t(params()["count"].asUnsigned()); ++i) {
        OrderMsg msg{};
        msg.orderId = ++_sent;
        _orders.publish(0, msg);
      }
    });
  }
  void stopPublish() override {
    if (_timer) {
      _timer->close();
      _timer.reset();
    }
  }

private:
  Publisher _orders;
  std::shared_ptr<Timer> _timer;
  uint64_t _sent = 0;
};

/// Takes Orders from a Disruptor node, polled by its thread
class PolledReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, params()["disruptor"].asString());
    _bus.subscribeMsg<OrderMsg, NoSymbol, &PolledReaderNode::onOrder>("Orders");
  }
  void startReceive() override {
    _poller = engineThread()->addPoller([this] { return _bus.poll() > 0; });
  }
  void stopReceive() override { engineThread()->removePoller(_poller); }
  void onOrder(SymbolId, const OrderMsg &msg) {
    inOrder = inOrder && msg.orderId == received.load() + 1;
    onItsThread = onItsThread && engineThread()->onThread();
    received.fetch_add(1);
  }
  std::atomic<uint64_t> received{0};
  std::atomic<bool> inOrder{true};
  std::atomic<bool> onItsThread{true};

private:
  DisruptorSubscriber _bus;
  uint64_t _poller = 0;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addNode("PhaseNode", nodeFactory<PhaseNode>());
    r.addNode("TimedFeedNode", nodeFactory<TimedFeedNode>());
    r.addNode("PolledReaderNode", nodeFactory<PolledReaderNode>());
    return r;
  }();
  return registry;
}

} // namespace

TEST(EngineThread, PollersCallsAndTimers) {
  for (const ThreadMode mode : {ThreadMode::Libuv, ThreadMode::Busy}) {
    SCOPED_TRACE(mode == ThreadMode::Busy ? "busy" : "libuv");
    EngineThread thread("t1", {mode, -1, 1ms}, log::logger("test"));
    std::atomic<uint64_t> rounds{0};
    std::atomic<bool> onThread{false};
    thread.addPoller([&] {
      onThread = thread.onThread(); // before the round counts: the test reads it once a round is seen
      rounds.fetch_add(1);
      return false;
    });
    thread.start();
    EXPECT_TRUE(waitFor([&] { return rounds.load() > 0; }));
    EXPECT_TRUE(onThread.load());
    EXPECT_FALSE(thread.onThread());

    std::thread::id id;
    thread.call([&] { id = std::this_thread::get_id(); });
    EXPECT_NE(id, std::this_thread::get_id());
    EXPECT_EQ(errorOf([&] { thread.call([] { throw std::runtime_error("from the thread"); }); }), "from the thread");

    // A timer of its loop
    std::atomic<int> ticks{0};
    std::shared_ptr<Timer> timer;
    thread.call([&] { timer = thread.startTimer(1ms, [&] { ticks.fetch_add(1); }); });
    EXPECT_TRUE(waitFor([&] { return ticks.load() >= 3; }));
    thread.call([&] {
      timer->close();
      timer.reset();
    });
    thread.stop();
    EXPECT_FALSE(thread.started());
  }
}

// The error of a call is the caller's once call() returns: the engine thread holds no reference to it anymore
// (ThreadSanitizer, on Linux, saw the engine thread free an error that the caller had read)
TEST(EngineThread, CallGivesTheErrorToTheCaller) {
  EngineThread thread("t1", {ThreadMode::Libuv, -1, 1ms}, log::logger("test"));
  thread.start();
  for (int i = 0; i < 1000; ++i) {
    ASSERT_EQ(errorOf([&] { thread.call([i] { throw std::runtime_error("call " + std::to_string(i)); }); }),
              "call " + std::to_string(i));
  }
  thread.stop();
}

TEST(EngineThread, WakesUpWithoutSpinning) {
  EngineThread thread("t2", {}, log::logger("test"));
  std::atomic<bool> work{false};
  std::atomic<uint64_t> rounds{0}, done{0};
  thread.addPoller([&] {
    rounds.fetch_add(1);
    if (work.exchange(false)) {
      done.fetch_add(1);
      return true;
    }
    return false;
  });
  thread.start();
  std::this_thread::sleep_for(50ms);
  const uint64_t idle = rounds.load();
  std::this_thread::sleep_for(200ms);
  EXPECT_LT(rounds.load() - idle, 10u) << "nothing woke it up: it sleeps";

  // Work that another thread announces
  for (int i = 1; i <= 3; ++i) {
    work = true;
    thread.wake();
    EXPECT_TRUE(waitFor([&] { return done.load() == uint64_t(i); }, 1000ms));
  }

  // A periodic poller runs every interval, and may remove itself
  std::atomic<uint64_t> periodic{0};
  thread.call([&] {
    std::shared_ptr<uint64_t> id = std::make_shared<uint64_t>();
    *id = thread.addPoller(
        [&, id] {
          if (periodic.fetch_add(1) + 1 == 20) {
            thread.removePoller(*id);
          }
          return false;
        },
        true);
  });
  EXPECT_TRUE(waitFor([&] { return periodic.load() == 20; }));
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(periodic.load(), 20u);
  thread.stop();
}

// After a round with work, the thread runs its rounds for spin, then sleeps. A wake() meanwhile wakes nothing up
TEST(EngineThread, SpinsThenSleeps) {
  // Before the thread, which stops before they are gone, also when an assertion ends the test
  std::atomic<bool> work{false};
  std::atomic<uint64_t> rounds{0}, done{0};
  ThreadOptions options;
  options.spin = 500ms;
  EngineThread thread("spin", options, log::logger("test"));
  thread.addPoller([&] {
    rounds.fetch_add(1);
    if (work.exchange(false)) {
      done.fetch_add(1);
      return true;
    }
    return false;
  });
  thread.start();
  std::this_thread::sleep_for(50ms);
  uint64_t before = rounds.load();
  std::this_thread::sleep_for(100ms);
  EXPECT_LT(rounds.load() - before, 10u) << "no work yet: it sleeps";

  work = true;
  thread.wake();
  ASSERT_TRUE(waitFor([&] { return done.load() == 1; }, 1000ms));
  const uint64_t wakeups = thread.wakeups();
  EXPECT_GE(wakeups, 1u) << "it slept";
  before = rounds.load();
  std::this_thread::sleep_for(20ms);
  EXPECT_GT(rounds.load() - before, 100u) << "it spins";
  work = true;
  thread.wake();
  ASSERT_TRUE(waitFor([&] { return done.load() == 2; }, 1000ms));
  EXPECT_EQ(thread.wakeups(), wakeups) << "a message while it spins costs no wakeup";

  ASSERT_TRUE(waitFor(
      [&] {
        const uint64_t at = rounds.load();
        std::this_thread::sleep_for(50ms);
        return rounds.load() - at < 10;
      },
      2000ms))
      << "then it sleeps";
  work = true;
  thread.wake();
  ASSERT_TRUE(waitFor([&] { return done.load() == 3; }, 1000ms));
  EXPECT_EQ(thread.wakeups(), wakeups + 1);
  thread.stop();
}

TEST(EngineThreads, PhasesRunOnTheThreadsOfTheNodes) {
  phases.clear();
  Engine engine(registry());
  engine.configure(parseYaml(R"(
threads:
  - { name: a, io: busy, interval: 0s }
  - { name: b, interval: 5ms, spin: 50us }
nodes:
  - { type: PhaseNode, name: one, thread: a }
  - { type: PhaseNode, name: two, thread: a }
  - { type: PhaseNode, name: three, thread: b }
  - { type: PhaseNode, name: four }
  - { type: PhaseNode, name: five, thread: c }
)",
                             "test.yaml"));
  ASSERT_NE(engine.findThread("a"), nullptr);
  EXPECT_EQ(engine.findThread("a")->options().mode, ThreadMode::Busy);
  EXPECT_EQ(engine.findThread("b")->options().interval, 5ms);
  EXPECT_EQ(engine.findThread("b")->options().spin, 50us);
  EXPECT_EQ(engine.findThread("a")->options().spin, 0us) << "the default";
  EXPECT_EQ(engine.findThread("c")->options().mode, ThreadMode::Libuv) << "a thread of no entry: the default";
  EXPECT_EQ(engine.findThread("d"), nullptr);
  engine.start();
  auto &one = dynamic_cast<PhaseNode &>(*engine.findNode("one"));
  auto &three = dynamic_cast<PhaseNode &>(*engine.findNode("three"));
  EXPECT_TRUE(waitFor([&] { return one.rounds.load() > 100; })) << "a busy thread never waits";
  EXPECT_GT(three.rounds.load(), 0u);
  engine.stop();

  const auto threadOf = [](const std::string &node) {
    const std::vector<std::thread::id> &ids = phases[node];
    EXPECT_EQ(ids.size(), 6u) << node;
    for (const std::thread::id &id : ids) {
      EXPECT_EQ(id, ids.front()) << node << ": every phase on one thread";
    }
    return ids.front();
  };
  const std::thread::id self = std::this_thread::get_id();
  EXPECT_EQ(threadOf("one"), threadOf("two"));
  EXPECT_NE(threadOf("one"), self);
  EXPECT_NE(threadOf("three"), self);
  EXPECT_NE(threadOf("three"), threadOf("one"));
  EXPECT_NE(threadOf("five"), threadOf("three"));
  EXPECT_EQ(threadOf("four"), self) << "without thread: the thread that starts the engine";
  EXPECT_FALSE(engine.findThread("a")->started());
}

TEST(EngineThreads, DisruptorBetweenThreads) {
  for (const char *io : {"libuv", "busy"}) {
    SCOPED_TRACE(io);
    Engine engine(registry());
    engine.configure(parseYaml(std::string(R"(
threads:
  - { name: strategy, io: )") + io +
                                   R"( }
nodes:
  - { type: Disruptor, name: bus, params: { capacity: 64, messages: [Orders] } }
  - { type: TimedFeedNode, name: feed, thread: feed, params: { count: 1000 } }
  - { type: PolledReaderNode, name: reader, thread: strategy, params: { disruptor: bus } }
)",
                               "test.yaml"));
    engine.start();
    auto &reader = dynamic_cast<PolledReaderNode &>(*engine.findNode("reader"));
    EXPECT_TRUE(waitFor([&] { return reader.received.load() == 1000; })) << reader.received.load();
    engine.stop();
    EXPECT_TRUE(reader.inOrder.load());
    EXPECT_TRUE(reader.onItsThread.load());
  }

  // On the thread that publishes into the ring, the reader would wait for itself
  Engine engine(registry());
  engine.configure(parseYaml(R"(
nodes:
  - { type: Disruptor, name: bus, params: { capacity: 64, messages: [Orders] } }
  - { type: TimedFeedNode, name: feed, thread: feed, params: { count: 1 } }
  - { type: PolledReaderNode, name: reader, thread: feed, params: { disruptor: bus } }
)",
                             "test.yaml"));
  EXPECT_EQ(errorOf([&] { engine.start(); }),
            "node bus, preStartReceive: node reader reads disruptor bus on thread feed, which publishes into it: a "
            "full ring would wait for the thread that reads it. Put the reader on another thread, or use a "
            "ConflatedDisruptor node");
}

TEST(EngineThreads, ConfigErrors) {
  const auto error = [](const std::string &yaml) {
    Engine engine(registry());
    return errorOf([&] {
      engine.configure(parseYaml(yaml, "test.yaml"));
      engine.start();
    });
  };
  const std::string node = "nodes: [{type: PhaseNode, name: one, thread: a}]\n";
  EXPECT_EQ(error("threads: [{name: x}]\n" + node), "test.yaml:1:11: no node runs on thread x: give a node thread: x");
  EXPECT_EQ(error("threads: [{name: a, io: sometimes}]\n" + node),
            "test.yaml:1:25: io: libuv (waits for its events) or busy (never waits, a core of its own)");
  EXPECT_EQ(error("threads: [{name: a, interval: 0s}]\n" + node),
            "test.yaml:1:31: interval: 1ms at least, the timer of libuv counts milliseconds");
  EXPECT_EQ(error("threads: [{name: a}, {name: a}]\n" + node), "test.yaml:1:29: two threads are named a");
  EXPECT_EQ(error("threads: [{name: a, speed: 3}]\n" + node),
            "test.yaml:1:28: unknown key speed in a thread: name, io, cpu, interval, spin");
  EXPECT_EQ(error("threads: [{name: a, io: busy, spin: 1us}]\n" + node),
            "test.yaml:1:37: spin: only for io: libuv, a busy thread never sleeps");
  EXPECT_EQ(error("threads: [{name: a, spin: -1us}]\n" + node), "test.yaml:1:27: spin: 0 (sleep at once) or more");
  EXPECT_EQ(error("nodes: [{type: PhaseNode, name: one, thread: ''}]"),
            "test.yaml:1:46: a thread name can't be empty: without thread, the node runs on the thread that starts "
            "the engine");
  // A phase that throws on its thread fails the start with the node's name
  EXPECT_EQ(error("nodes: [{type: PhaseNode, name: one, thread: a, params: {fail: true}}]"), "node one, init: boom");
}
