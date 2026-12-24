// The cost of a snapshot: when a subscriber asks for the latest values (snapshot: true, or a UDP recovery), the
// publisher's I/O thread encodes the latest message of every name and symbol, and the live sends to every subscriber
// of the node wait meanwhile. It encodes them in parts of 64 KiB, the next one when the subscriber took the last.
// Measures, for 1k, 10k and 100k symbols:
//   whole     the snapshot encoded at once: how long the live messages waited before the parts
//   part      one part: how long they wait now, its median and 99th percentile over every part of every round
// A TcpPublisher with snapshot fills its cache from a real engine; then, the engine stopped, the benchmark encodes.
//
// usage: snapshot_benchmark [ROUNDS]   (the median of ROUNDS, 50 by default). The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Symbol.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;

namespace {

struct QuoteMsg {
  NN_MSG("bench.Quote", 1)
  int64_t bid;
  int64_t ask;
  uint64_t bidSize;
  uint64_t askSize;
};
NN_REGISTER_MSG(QuoteMsg)

/// Publishes a quote of each symbol of the main table
class QuoteFeed : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _quotes = registerMsg<QuoteMsg, MainSymbol>("Quotes"); }
  void publishAll(uint64_t symbols) {
    for (uint64_t symbol = 0; symbol < symbols; ++symbol) {
      const QuoteMsg quote{int64_t(symbol) * 100, int64_t(symbol) * 100 + 1, 10, 20};
      _quotes.publish(SymbolId(symbol), quote);
    }
  }

private:
  Publisher _quotes;
};
NN_REGISTER_NODE(QuoteFeed)

/// A TcpPublisher whose snapshot the benchmark encodes
class SnapshotPublisher : public TcpPublisherNode {
public:
  using TcpPublisherNode::TcpPublisherNode;
  /// One snapshot at once into a new stream: its bytes, and the nanoseconds it took
  size_t wholeOnce(int64_t &ns) {
    Stream stream;
    const auto start = std::chrono::steady_clock::now();
    encodeAllLatest(stream);
    ns = elapsed(start);
    return stream.out.size();
  }
  /// One snapshot in parts, each sent (cleared) before the next: appends the nanoseconds of each, returns the count
  size_t partsOnce(std::vector<int64_t> &times) {
    Stream stream;
    LatestCursor cursor = startLatest();
    size_t parts = 0;
    for (bool done = false; !done; ++parts) {
      const auto start = std::chrono::steady_clock::now();
      done = encodeLatestPart(stream, cursor);
      times.push_back(elapsed(start));
      stream.out.clear();
    }
    return parts;
  }

private:
  static int64_t elapsed(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
  }
};
NN_REGISTER_NODE(SnapshotPublisher)

int64_t median(std::vector<int64_t> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 50;
  std::printf("%-8s %14s %14s %8s %14s %14s\n", "symbols", "bytes", "whole (us)", "parts", "part p50 (us)",
              "part p99 (us)");
  for (const uint64_t count : {uint64_t(1000), uint64_t(10000), uint64_t(100000)}) {
    Engine engine;
    engine.configure(parseYaml("symbols:\n  - {type: main, capacity: " + std::to_string(count * 2) +
                                   "}\nthreads:\n  - {name: feed}\n  - {name: io}\nnodes:\n"
                                   "  - {name: feed, type: QuoteFeed, thread: feed}\n"
                                   "  - {name: out, type: SnapshotPublisher, thread: io, params: {listen: "
                                   "\"127.0.0.1:0\", messages: [Quotes], symbols: main, snapshot: true, capacity: " +
                                   std::to_string(count * 2) + "}}\n",
                               "snapshot.yaml"));
    auto table = engine.getSymbolTable<MainSymbol>();
    for (uint64_t i = 0; i < count; ++i) {
      table.getIndex(MainSymbol::of("SYM" + std::to_string(i)));
    }
    engine.start();
    auto &publisher = *dynamic_cast<SnapshotPublisher *>(engine.findNode("out"));
    dynamic_cast<QuoteFeed *>(engine.findNode("feed"))->publishAll(count);
    while (publisher.sent() < count) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    engine.stop(); // its I/O thread ends: the cache is the benchmark's

    std::vector<int64_t> wholes, parts;
    size_t bytes = 0, count_of_parts = 0;
    for (int round = 0; round < rounds; ++round) {
      int64_t ns;
      bytes = publisher.wholeOnce(ns);
      wholes.push_back(ns);
      count_of_parts = publisher.partsOnce(parts);
    }
    std::sort(parts.begin(), parts.end());
    std::printf("%-8llu %14zu %14.1f %8zu %14.1f %14.1f\n", static_cast<unsigned long long>(count), bytes,
                double(median(wholes)) / 1000, count_of_parts, double(parts[parts.size() / 2]) / 1000,
                double(parts[parts.size() * 99 / 100]) / 1000);
  }
  return 0;
}
