// Latency and throughput of a publisher node to a subscriber node on this host (loopback): TCP plain and with TLS,
// UDP plain and with QUIC; with the I/O threads of both nodes busy (never wait) or libuv (sleep, and the publisher
// wakes them up). Two engines in one process, so that one clock times a message from before publish() to its handler in
// the other engine.
//
// usage: net_benchmark CERT_DIR [MESSAGES] [FILTER]
// CERT_DIR: the certificates of the tests, made by the build (out/cmake/test-certs). FILTER: only the runs whose name
// contains it ("UDP"). The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Node.hpp>
#include <native/log.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct TickMsg {
  NN_MSG("bench.NetTick", 1)
  int64_t sent; // steady clock, ns
  uint64_t seq;
  int64_t price;
  uint64_t qty;
};
NN_REGISTER_MSG(TickMsg)

/// Publishes Ticks on the thread that calls publish(): the thread that starts the engine
class NetFeedNode : public NodeBase {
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
NN_REGISTER_NODE(NetFeedNode)

/// What the reader records: the latency of each message, and how many it received
struct Record {
  std::vector<int64_t> latencies;
  std::atomic<uint64_t> received{0};
  std::atomic<uint64_t> last{UINT64_MAX};
  bool timed = true;

  void onTick(const TickMsg &tick) {
    const uint64_t count = received.load(std::memory_order_relaxed);
    if (timed && count < latencies.size()) {
      latencies[count] = now() - tick.sent;
    }
    received.store(count + 1, std::memory_order_relaxed);
    last.store(tick.seq, std::memory_order_release);
  }
  /// False if it didn't come in a second (UDP: lost)
  bool waitFor(uint64_t seq) const {
    const int64_t deadline = now() + 1'000'000'000;
    while (last.load(std::memory_order_acquire) != seq) {
      if (now() > deadline) {
        return false;
      }
    }
    return true;
  }
};
Record *record = nullptr; // of the run

/// Subscribes on the thread of the TcpSubscriber, which publishes the Ticks it receives
class NetReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<TickMsg, MainSymbol, &NetReaderNode::onTick>(*this, "Ticks"); }
  void onTick(SymbolId, const TickMsg &tick) { record->onTick(tick); }
};
NN_REGISTER_NODE(NetReaderNode)

enum class Transport { Tcp, Tls, Udp, Quic };

struct Run {
  const char *name;
  Transport transport;
  const char *mode; // of the I/O threads
};

/// The publishing engine, then the subscribing one, connected
struct Pair {
  Pair(const Run &run, const std::string &certs) : transport(run.transport) {
    const std::string threads =
        "symbols: [{ type: main, capacity: 8 }]\nthreads: [{ name: io, io: " + std::string(run.mode) + " }]\nnodes:\n";
    if (run.transport == Transport::Udp) {
      // The subscriber first: the publisher sends to its port
      subscriber.configure(parseYaml(threads + "  - name: in\n    type: UdpSubscriber\n    thread: io\n    params:\n"
                                               "      address: 127.0.0.1:0\n      messages: { Ticks: bench.NetTick }\n"
                                               "  - { name: reader, type: NetReaderNode, thread: io }\n",
                                     "subscriber.yaml"));
      subscriber.start();
      const uint16_t port = dynamic_cast<UdpSubscriberNode &>(*subscriber.findNode("in")).port();
      publisher.configure(parseYaml(threads +
                                        "  - { name: feed, type: NetFeedNode }\n"
                                        "  - name: out\n    type: UdpPublisher\n    thread: io\n    params:\n"
                                        "      address: 127.0.0.1:" +
                                        std::to_string(port) + "\n      messages: [Ticks]\n",
                                    "publisher.yaml"));
      publisher.start();
      return;
    }
    if (run.transport == Transport::Quic) {
      // The publisher listens, the subscriber connects
      publisher.configure(parseYaml(threads +
                                        "  - { name: feed, type: NetFeedNode }\n"
                                        "  - name: out\n    type: UdpPublisher\n    thread: io\n    params:\n"
                                        "      address: 127.0.0.1:0\n      messages: [Ticks]\n"
                                        "      quic: { cert: " +
                                        certs + "/cert.pem, key: " + certs + "/key.pem }\n",
                                    "publisher.yaml"));
      publisher.start();
      auto &quicOut = dynamic_cast<UdpPublisherNode &>(*publisher.findNode("out"));
      subscriber.configure(parseYaml(threads +
                                         "  - name: in\n    type: UdpSubscriber\n    thread: io\n    params:\n"
                                         "      address: 127.0.0.1:" +
                                         std::to_string(quicOut.port()) +
                                         "\n      messages: { Ticks: bench.NetTick }\n      quic: { ca: " + certs +
                                         "/cert.pem }\n  - { name: reader, type: NetReaderNode, thread: io }\n",
                                     "subscriber.yaml"));
      subscriber.start();
      auto &quicIn = dynamic_cast<UdpSubscriberNode &>(*subscriber.findNode("in"));
      waitConnected(run, [&] { return quicIn.connected() && quicOut.clients() == 1; });
      return;
    }
    const bool tls = run.transport == Transport::Tls;
    std::string out = threads + "  - { name: feed, type: NetFeedNode }\n"
                                "  - name: out\n    type: TcpPublisher\n    thread: io\n    params:\n"
                                "      listen: 127.0.0.1:0\n      messages: [Ticks]\n";
    if (tls) {
      out += "      tls: { cert: " + certs + "/cert.pem, key: " + certs + "/key.pem }\n";
    }
    publisher.configure(parseYaml(out, "publisher.yaml"));
    publisher.start();
    const uint16_t port = dynamic_cast<TcpPublisherNode &>(*publisher.findNode("out")).port();
    std::string in = threads +
                     "  - name: in\n    type: TcpSubscriber\n    thread: io\n    params:\n"
                     "      connect: 127.0.0.1:" +
                     std::to_string(port) + "\n      messages: { Ticks: bench.NetTick }\n";
    if (tls) {
      in += "      tls: { ca: " + certs + "/cert.pem }\n";
    }
    in += "  - { name: reader, type: NetReaderNode, thread: io }\n";
    subscriber.configure(parseYaml(in, "subscriber.yaml"));
    subscriber.start();
    auto &tcpIn = dynamic_cast<TcpSubscriberNode &>(*subscriber.findNode("in"));
    auto &tcpOut = dynamic_cast<TcpPublisherNode &>(*publisher.findNode("out"));
    waitConnected(run, [&] { return tcpIn.connected() && tcpOut.clients() == 1; });
  }
  static void waitConnected(const Run &run, const std::function<bool()> &connected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!connected()) {
      if (std::chrono::steady_clock::now() > deadline) {
        std::fprintf(stderr, "%s: not connected\n", run.name);
        std::exit(1);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ~Pair() {
    subscriber.stop();
    publisher.stop();
  }
  NetFeedNode &feed() { return dynamic_cast<NetFeedNode &>(*publisher.findNode("feed")); }
  /// UDP: datagrams the system refused to send, and the messages the subscriber saw missing
  std::string losses() {
    if (transport != Transport::Udp && transport != Transport::Quic) {
      return {};
    }
    const auto &out = dynamic_cast<UdpPublisherNode &>(*publisher.findNode("out"));
    const auto &in = dynamic_cast<UdpSubscriberNode &>(*subscriber.findNode("in"));
    return "  lost datagrams " + std::to_string(out.lostDatagrams()) + ", gaps " + std::to_string(in.gaps());
  }
  Transport transport;
  Engine publisher, subscriber;
};

int64_t percentile(const std::vector<int64_t> &sorted, double p) {
  return sorted[std::min(sorted.size() - 1, size_t(double(sorted.size()) * p))];
}

/// One message at a time: the next one once the reader got the last
void latency(const Run &run, const std::string &certs, uint64_t count) {
  const uint64_t warmup = count / 10;
  Record result;
  result.latencies.resize(warmup + count);
  record = &result;
  {
    Pair pair(run, certs);
    for (uint64_t i = 0; i < warmup + count; ++i) {
      pair.feed().publish(i, now());
      if (!result.waitFor(i)) {
        std::fprintf(stderr, "%s: message %llu lost\n", run.name, (unsigned long long)i);
        std::exit(1);
      }
    }
  }
  std::vector<int64_t> sorted(result.latencies.begin() + int64_t(warmup), result.latencies.end());
  std::ranges::sort(sorted);
  std::printf("%-34s %8lld %8lld %8lld %8lld\n", run.name, (long long)percentile(sorted, 0.5),
              (long long)percentile(sorted, 0.99), (long long)percentile(sorted, 0.999), (long long)sorted.back());
}

/// As many messages as the publisher can, until the reader got the last
void throughput(const Run &run, const std::string &certs, uint64_t count) {
  Record result;
  result.timed = false;
  record = &result;
  Pair pair(run, certs);
  const uint64_t warmup = count / 10;
  for (uint64_t i = 0; i < warmup; ++i) {
    pair.feed().publish(i, 0);
  }
  result.waitFor(warmup - 1);
  const uint64_t before = result.received.load(std::memory_order_relaxed);
  const int64_t start = now();
  for (uint64_t i = warmup; i < warmup + count; ++i) {
    pair.feed().publish(i, 0);
  }
  if (!result.waitFor(warmup + count - 1)) {
    std::printf("%-34s the last message was lost: %llu of %llu received%s\n", run.name,
                (unsigned long long)(result.received.load() - before), (unsigned long long)count,
                pair.losses().c_str());
    return;
  }
  const int64_t end = now();
  const uint64_t received = result.received.load(std::memory_order_relaxed) - before;
  std::printf("%-34s %8.1f %8.2f %9.4f%s\n", run.name, double(end - start) / double(count),
              double(count) * 1e3 / double(end - start), 100.0 * double(count - received) / double(count),
              pair.losses().c_str());
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s CERT_DIR [MESSAGES] [FILTER]\n", argv[0]);
    return 2;
  }
  const std::string certs = argv[1];
  const uint64_t count = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 100000;
  const std::string filter = argc > 3 ? argv[3] : "";
  native::log::Options log;
  log.level = native::log::Level::Error; // not the subscribers that leave at the end of a run
  if (const char *level = std::getenv("NN_BENCH_LOG")) {
    log.level = native::log::levelFromText(level).value_or(log.level);
  }
  native::log::setup(log);
  const Run all[] = {
      {"TCP, I/O threads busy", Transport::Tcp, "busy"},   {"TLS, I/O threads busy", Transport::Tls, "busy"},
      {"UDP, I/O threads busy", Transport::Udp, "busy"},   {"QUIC, I/O threads busy", Transport::Quic, "busy"},
      {"TCP, I/O threads libuv", Transport::Tcp, "libuv"}, {"TLS, I/O threads libuv", Transport::Tls, "libuv"},
      {"UDP, I/O threads libuv", Transport::Udp, "libuv"}, {"QUIC, I/O threads libuv", Transport::Quic, "libuv"},
  };
  std::vector<Run> runs;
  for (const Run &run : all) {
    if (std::string(run.name).find(filter) != std::string::npos) {
      runs.push_back(run);
    }
  }
  std::printf("Latency of one message (loopback), from before publish() to its handler, %llu messages (ns)\n",
              (unsigned long long)count);
  std::printf("%-34s %8s %8s %8s %8s\n", "", "p50", "p99", "p99.9", "max");
  for (const Run &run : runs) {
    latency(run, certs, count);
  }
  std::printf("\nThroughput, messages published as fast as possible, %llu messages\n", (unsigned long long)count * 10);
  std::printf("%-34s %8s %8s %9s\n", "", "ns/msg", "M msg/s", "lost %");
  for (const Run &run : runs) {
    throughput(run, certs, count * 10);
  }
  return 0;
}
