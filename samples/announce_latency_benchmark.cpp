// What a UDP announcement costs the live messages: every announce interval (1s) a UdpPublisher sends its Hello, Names
// and the Symbol frame of every symbol it sent so far. Its I/O thread does it between two messages: a message published
// meanwhile waits. A feed publishes a quote every 200us for SECONDS seconds; the publisher measures each one from its
// publish() to the end of its send (latency, stage send), and the monitor gives the percentiles of each second, which
// has one announcement. For 0 (the baseline), 10k and 100k symbols, sent once before the measure:
//   p50, p99, p99.9, max   the median over the seconds of each percentile of the second, in microseconds
//   lost                   datagrams the system refused (lostDatagrams()), per second
// The datagrams go to a UDP socket of the benchmark that doesn't read them.
//
// usage: announce_latency_benchmark [SECONDS]   (10 by default). The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/LatencyMonitorNode.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Symbol.hpp>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;

namespace {

struct QuoteMsg {
  NN_MSG("bench.AnnounceQuote", 1)
  int64_t bid;
  int64_t ask;
  uint64_t bidSize;
  uint64_t askSize;
};
NN_REGISTER_MSG(QuoteMsg)

/// Publishes quotes, from the benchmark's thread
class QuoteFeed : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _quotes = registerMsg<QuoteMsg>("Quotes"); }
  void publish(uint64_t symbol) {
    const QuoteMsg quote{int64_t(symbol) * 100, int64_t(symbol) * 100 + 1, 10, 20};
    _quotes.publish(SymbolId(symbol), quote);
  }

private:
  Publisher _quotes;
};
NN_REGISTER_NODE(QuoteFeed)

/// Keeps the LatencyMsg of the send stage
class LatencyCollector : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<LatencyMsg, &LatencyCollector::onLatency>(*this, "Latency"); }
  void onLatency(SymbolId, const LatencyMsg &msg) {
    std::lock_guard lock(_mutex);
    _seconds.push_back(msg);
  }
  std::vector<LatencyMsg> seconds() {
    std::lock_guard lock(_mutex);
    return _seconds;
  }

private:
  std::mutex _mutex;
  std::vector<LatencyMsg> _seconds;
};
NN_REGISTER_NODE(LatencyCollector)

double medianUs(std::vector<int64_t> values) {
  std::sort(values.begin(), values.end());
  return double(values[values.size() / 2]) / 1000;
}

/// A UDP socket on 127.0.0.1 that receives without being read: its port
int openSink(uint16_t &port) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
      ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length) != 0) {
    std::perror("udp socket");
    std::exit(1);
  }
  port = ntohs(address.sin_port);
  return fd;
}

} // namespace

int main(int argc, char **argv) {
  const int seconds = argc > 1 ? std::atoi(argv[1]) : 10;
  std::printf("%-8s %10s %10s %10s %10s %12s\n", "symbols", "p50 (us)", "p99 (us)", "p99.9 (us)", "max (us)",
              "lost (/s)");
  for (const uint64_t count : {uint64_t(0), uint64_t(10000), uint64_t(100000)}) {
    uint16_t port = 0;
    const int sink = openSink(port);
    Engine engine;
    engine.configure(parseYaml("symbols:\n  - {type: main, capacity: " + std::to_string(count + 16) +
                                   "}\nthreads:\n  - {name: io}\n  - {name: stats}\n"
                                   "latency: {interval: 1s}\nnodes:\n"
                                   "  - {name: feed, type: QuoteFeed}\n"
                                   "  - {name: collector, type: LatencyCollector, thread: stats}\n"
                                   "  - {name: out, type: UdpPublisher, thread: io, params: {address: \"127.0.0.1:" +
                                   std::to_string(port) +
                                   "\", messages: [Quotes], symbols: main, capacity: 262144, announce: 1s, latency: "
                                   "{publish: true, bucketSize: 1024ns, bucketCount: 16384}}}\n",
                               "announce.yaml"));
    auto table = engine.getSymbolTable<MainSymbol>();
    for (uint64_t i = 0; i < std::max<uint64_t>(count, 1); ++i) {
      table.getIndex(MainSymbol::of("SYM" + std::to_string(i)));
    }
    engine.start();
    auto &feed = *dynamic_cast<QuoteFeed *>(engine.findNode("feed"));
    auto &publisher = *dynamic_cast<UdpPublisherNode *>(engine.findNode("out"));
    auto &collector = *dynamic_cast<LatencyCollector *>(engine.findNode("collector"));
    // Every symbol once: the publisher announces them from now on
    for (uint64_t symbol = 0; symbol < count; ++symbol) {
      feed.publish(symbol);
      if (symbol % 1024 == 1023) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1)); // the ring has room
      }
    }
    while (publisher.sent() < count) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::seconds(2)); // past the seconds of the first symbols
    const size_t before = collector.seconds().size();
    const uint64_t lostBefore = publisher.lostDatagrams();
    // The measure: a quote every 200us, of one symbol
    const auto start = std::chrono::steady_clock::now();
    auto next = start;
    while (next - start < std::chrono::seconds(seconds)) {
      feed.publish(0);
      next += std::chrono::microseconds(200);
      std::this_thread::sleep_until(next);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the last second reported
    const uint64_t lost = publisher.lostDatagrams() - lostBefore;
    std::vector<LatencyMsg> all = collector.seconds();
    engine.stop();
    ::close(sink);

    std::vector<int64_t> p50, p99, p999, max;
    for (size_t i = before; i < all.size(); ++i) {
      if (all[i].count < 1000) {
        continue; // a second at the edges of the measure
      }
      p50.push_back(all[i].p50.count());
      p99.push_back(all[i].p99.count());
      p999.push_back(all[i].p999.count());
      max.push_back(all[i].max.count());
    }
    if (p50.empty()) {
      std::fprintf(stderr, "no latency measured\n");
      return 1;
    }
    std::printf("%-8llu %10.1f %10.1f %10.1f %10.1f %12.1f\n", static_cast<unsigned long long>(count), medianUs(p50),
                medianUs(p99), medianUs(p999), medianUs(max), double(lost) / seconds);
  }
  return 0;
}
