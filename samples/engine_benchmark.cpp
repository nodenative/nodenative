// Latency of publishing a message in the engine: to a subscriber on the same thread (a dispatcher), and to a node on
// another thread through a Disruptor or a ConflatedDisruptor node, whose thread is busy (never waits) or libuv (sleeps
// when it has nothing to do, and the publisher wakes it up). The next message is published as soon as the last one is
// handled, or 100 us later: then a libuv thread sleeps, and each message wakes it up, unless it spins longer than that
// after each message. Then the throughput through a Disruptor node.
//
// usage: engine_benchmark [MESSAGES [PUBLISHER_CPU READER_CPU]]
// The CPUs pin the threads (Linux only). The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/Node.hpp>
#include <native/log.hpp>
#include <native/util/ThreadAffinity.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace native::engine;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct TickMsg {
  NN_MSG("bench.Tick", 1)
  int64_t sent; // steady clock, ns
  uint64_t seq;
  int64_t price;
  uint64_t qty;
};
NN_REGISTER_MSG(TickMsg)

/// Publishes Ticks on the thread that calls publish(): the thread that starts the engine
class FeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _ticks = registerMsg<TickMsg, MainSymbol>("Ticks"); }
  void publish(uint64_t seq, int64_t sent) {
    TickMsg tick{};
    tick.sent = sent;
    tick.seq = seq;
    tick.price = int64_t(seq) * 10;
    tick.qty = 3;
    _ticks.publish(SymbolId(seq % 8), tick);
  }

private:
  Publisher _ticks;
};
NN_REGISTER_NODE(FeedNode)

/// What a reader records: the latency of each message, and how many it received
struct Record {
  std::vector<int64_t> latencies;
  std::atomic<uint64_t> received{0};
  std::atomic<uint64_t> seen{0}; // 1 + the highest seq received
  bool timed = true;

  void onTick(const TickMsg &tick) {
    const uint64_t count = received.load(std::memory_order_relaxed);
    if (timed && count < latencies.size()) {
      latencies[count] = now() - tick.sent;
    }
    received.store(count + 1, std::memory_order_relaxed);
    if (tick.seq >= seen.load(std::memory_order_relaxed)) { // one thread writes it
      seen.store(tick.seq + 1, std::memory_order_release);
    }
  }
  /// A ConflatedDisruptor skips the messages that a newer one replaced, never the last one, but may handle it before
  /// older messages of other symbols: wait for the highest seq, not for the last one received
  void waitFor(uint64_t seq) const {
    while (seen.load(std::memory_order_acquire) <= seq) {
    }
  }
};
Record *record = nullptr; // of the run

/// Subscribes on the thread that publishes
class SinkNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<TickMsg, MainSymbol, &SinkNode::onTick>(*this, "Ticks"); }
  void onTick(SymbolId, const TickMsg &tick) { record->onTick(tick); }
};
NN_REGISTER_NODE(SinkNode)

/// Reads the node "bus" on its thread, with a poller
class ReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, "bus");
    _bus.subscribeMsg<TickMsg, MainSymbol, &ReaderNode::onTick>("Ticks");
  }
  void startReceive() override {
    _poller = engineThread()->addPoller([this] { return _bus.poll() != 0; });
  }
  void stopReceive() override { engineThread()->removePoller(_poller); }
  void onTick(SymbolId, const TickMsg &tick) { record->onTick(tick); }

private:
  DisruptorSubscriber _bus;
  uint64_t _poller = 0;
};
NN_REGISTER_NODE(ReaderNode)

struct Run {
  const char *name;
  const char *bus;   // the node between the threads, none: the same thread
  const char *mode;  // of the reader's thread
  int64_t pause = 0; // ns between the receipt of a message and the next publish: the reader of a libuv thread sleeps
};

std::string config(const Run &run, int readerCpu) {
  std::string yaml = "symbols: [{ type: main, capacity: 8 }]\n";
  if (run.bus == nullptr) {
    return yaml + "nodes:\n  - { name: feed, type: FeedNode }\n  - { name: sink, type: SinkNode }\n";
  }
  yaml += "threads: [{ name: reader, io: " + std::string(run.mode) +
          (readerCpu >= 0 ? ", cpu: " + std::to_string(readerCpu) : "") + " }]\nnodes:\n";
  yaml += std::string("  - ") + run.bus + "\n";
  yaml += "  - { name: feed, type: FeedNode }\n  - { name: reader, type: ReaderNode, thread: reader }\n";
  return yaml;
}

int64_t percentile(const std::vector<int64_t> &sorted, double p) {
  return sorted[std::min(sorted.size() - 1, size_t(double(sorted.size()) * p))];
}

/// One message at a time: the next one once the reader got the last, so that none waits in a queue
void latency(const Run &run, uint64_t count, int readerCpu) {
  const uint64_t warmup = count / 10;
  Record result;
  result.latencies.resize(warmup + count);
  record = &result;
  Engine engine;
  engine.configure(parseYaml(config(run, readerCpu), "benchmark.yaml"));
  engine.start();
  auto &feed = dynamic_cast<FeedNode &>(*engine.findNode("feed"));
  for (uint64_t i = 0; i < warmup + count; ++i) {
    feed.publish(i, now());
    result.waitFor(i);
    for (const int64_t until = now() + run.pause; run.pause > 0 && now() < until;) {
    }
  }
  engine.stop();
  std::vector<int64_t> sorted(result.latencies.begin() + int64_t(warmup), result.latencies.end());
  std::ranges::sort(sorted);
  std::printf("%-46s %8lld %8lld %8lld %8lld\n", run.name, (long long)percentile(sorted, 0.5),
              (long long)percentile(sorted, 0.99), (long long)percentile(sorted, 0.999), (long long)sorted.back());
}

/// As many messages as the publisher can: nanoseconds per message, until the reader got the last
void throughput(const Run &run, uint64_t count, int readerCpu) {
  Record result;
  result.timed = false;
  record = &result;
  Engine engine;
  engine.configure(parseYaml(config(run, readerCpu), "benchmark.yaml"));
  engine.start();
  auto &feed = dynamic_cast<FeedNode &>(*engine.findNode("feed"));
  const uint64_t warmup = count / 10;
  for (uint64_t i = 0; i < warmup; ++i) {
    feed.publish(i, 0);
  }
  result.waitFor(warmup - 1);
  const uint64_t before = result.received.load(std::memory_order_relaxed);
  const int64_t start = now();
  for (uint64_t i = warmup; i < warmup + count; ++i) {
    feed.publish(i, 0);
  }
  const int64_t published = now();
  result.waitFor(warmup + count - 1);
  const int64_t end = now();
  const uint64_t received = result.received.load(std::memory_order_relaxed) - before;
  engine.stop();
  std::printf("%-46s %8.1f %8.1f %8.1f %8.1f%%\n", run.name, double(published - start) / double(count),
              double(end - start) / double(count), double(count) * 1e3 / double(end - start),
              100.0 * double(received) / double(count));
}

} // namespace

int main(int argc, char **argv) {
  const uint64_t count = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 100000;
  const int publisherCpu = argc > 3 ? std::atoi(argv[2]) : -1;
  const int readerCpu = argc > 3 ? std::atoi(argv[3]) : -1;
  if (count == 0) {
    std::fprintf(stderr, "usage: %s [MESSAGES [PUBLISHER_CPU READER_CPU]]\n", argv[0]);
    return 2;
  }
  native::log::Options log;
  log.level = native::log::Level::Warning;
  native::log::setup(log);
  if (publisherCpu >= 0) {
    if (const std::error_code error = native::util::pinThread(unsigned(publisherCpu))) {
      std::fprintf(stderr, "can't pin the publisher to CPU %d: %s\n", publisherCpu, error.message().c_str());
    }
  }
  std::atomic<int64_t> sink{0};
  const int64_t clockStart = now();
  for (int i = 0; i < 1000000; ++i) {
    sink.store(now(), std::memory_order_relaxed);
  }
  const double clockCost = double(now() - clockStart) / 1e6;

  const char *disruptor = "{ name: bus, type: Disruptor, params: { capacity: 4096, messages: [Ticks] } }";
  const char *conflated = "{ name: bus, type: ConflatedDisruptor, params: { symbols: main, messages: [Ticks] } }";
  const Run runs[] = {
      {"same thread (a dispatcher)", nullptr, nullptr},
      {"Disruptor, reader thread busy", disruptor, "busy"},
      {"Disruptor, reader thread libuv", disruptor, "libuv"},
      {"ConflatedDisruptor, reader thread busy", conflated, "busy"},
      {"ConflatedDisruptor, reader thread libuv", conflated, "libuv"},
      {"Disruptor, reader thread busy, 100 us apart", disruptor, "busy", 100000},
      {"Disruptor, reader thread libuv, 100 us apart", disruptor, "libuv", 100000},
      // The mode goes in the config as it is
      {"Disruptor, libuv, spin 50 us, 100 us apart", disruptor, "libuv, spin: 50us", 100000},
      {"Disruptor, libuv, spin 200 us, 100 us apart", disruptor, "libuv, spin: 200us", 100000},
  };
  std::printf("Latency of one message, from before publish() to its handler, %llu messages (ns; a clock read: %.0f)\n",
              (unsigned long long)count, clockCost);
  std::printf("%-46s %8s %8s %8s %8s\n", "", "p50", "p99", "p99.9", "max");
  for (const Run &run : runs) {
    latency(run, count, readerCpu);
  }
  std::printf("\nThroughput, messages published as fast as possible, %llu messages\n", (unsigned long long)count * 10);
  std::printf("%-46s %8s %8s %8s %9s\n", "", "ns/pub", "ns/msg", "M msg/s", "handled");
  throughput(runs[0], count * 10, readerCpu);
  throughput(runs[1], count * 10, readerCpu);
  throughput(runs[2], count * 10, readerCpu);
  throughput(runs[3], count * 10, readerCpu);
  return 0;
}
