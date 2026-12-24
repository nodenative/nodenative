// One TcpPublisher to N TcpSubscribers on this host (loopback), plain TCP or TLS, all I/O threads libuv: what the
// publisher's I/O thread spends per subscriber, against the part of it that one encoding shared by all the
// subscribers would save. Each subscriber is an engine of its own, on its own thread.
//   encode     wire::appendMessage() of one message into N buffers, as TcpPublisherNode::onMessage() encodes for each
//              subscriber: the most a shared encoding saves is (N - 1) of these
//   latency    one message at a time, from before publish() to the handler of the last subscriber that gets it
//   throughput messages published as fast as possible, until every subscriber got the last
//
// usage: fanout_benchmark CERT_DIR [MESSAGES] [TLS]   CERT_DIR: out/cmake/test-certs. TLS: "tls" for TLS only, "tcp"
// for plain TCP only (both by default). The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/Wire.hpp>
#include <native/log.hpp>
#include <native/util/Cpu.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using native::util::opaque;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct TickMsg {
  NN_MSG("bench.FanoutTick", 1)
  int64_t sent; // steady clock, ns
  uint64_t seq;
  int64_t price;
  uint64_t qty;
};
NN_REGISTER_MSG(TickMsg)

class FanoutFeedNode : public NodeBase {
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
NN_REGISTER_NODE(FanoutFeedNode)

/// What a subscriber's reader saw: the last message and when it came
struct alignas(64) Seen {
  std::atomic<uint64_t> last{UINT64_MAX};
  std::atomic<int64_t> at{0};
};
std::vector<std::unique_ptr<Seen>> seen; // by subscriber, set before the engines start

class FanoutReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _seen = seen[size_t(std::stoul(std::string(name()).substr(6)))].get(); // "reader3"
    engine().subscribeMsg<TickMsg, MainSymbol, &FanoutReaderNode::onTick>(*this, "Ticks");
  }
  void onTick(SymbolId, const TickMsg &tick) {
    _seen->at.store(now(), std::memory_order_relaxed);
    _seen->last.store(tick.seq, std::memory_order_release);
  }

private:
  Seen *_seen = nullptr;
};
NN_REGISTER_NODE(FanoutReaderNode)

struct Fanout {
  Fanout(size_t subscribers, bool tls, const std::string &certs) {
    const std::string symbols = "symbols: [{ type: main, capacity: 8 }]\n";
    std::string out = symbols + "threads: [{ name: io, io: libuv }]\nnodes:\n  - { name: feed, type: FanoutFeedNode }\n"
                                "  - name: out\n    type: TcpPublisher\n    thread: io\n    params:\n"
                                "      listen: 127.0.0.1:0\n      messages: [Ticks]\n      capacity: 65536\n";
    if (tls) {
      out += "      tls: { cert: " + certs + "/cert.pem, key: " + certs + "/key.pem }\n";
    }
    publisher.configure(parseYaml(out, "publisher.yaml"));
    publisher.start();
    auto &tcpOut = dynamic_cast<TcpPublisherNode &>(*publisher.findNode("out"));
    seen.clear();
    for (size_t i = 0; i < subscribers; ++i) {
      seen.push_back(std::make_unique<Seen>());
    }
    for (size_t i = 0; i < subscribers; ++i) {
      std::string in = symbols +
                       "threads: [{ name: io, io: libuv }]\nnodes:\n"
                       "  - name: in\n    type: TcpSubscriber\n    thread: io\n    params:\n"
                       "      connect: 127.0.0.1:" +
                       std::to_string(tcpOut.port()) + "\n      messages: { Ticks: bench.FanoutTick }\n";
      if (tls) {
        in += "      tls: { ca: " + certs + "/cert.pem }\n";
      }
      in += "  - { name: reader" + std::to_string(i) + ", type: FanoutReaderNode, thread: io }\n";
      auto engine = std::make_unique<Engine>();
      engine->configure(parseYaml(in, "subscriber.yaml"));
      engine->start();
      subscriberEngines.push_back(std::move(engine));
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (tcpOut.clients() != subscribers) {
      if (std::chrono::steady_clock::now() > deadline) {
        std::fprintf(stderr, "%zu subscribers: not connected\n", subscribers);
        std::exit(1);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  ~Fanout() {
    for (auto &engine : subscriberEngines) {
      engine->stop();
    }
    publisher.stop();
  }
  FanoutFeedNode &feed() { return dynamic_cast<FanoutFeedNode &>(*publisher.findNode("feed")); }
  /// False if one didn't get it in 2 seconds
  bool waitAll(uint64_t seq) const {
    const int64_t deadline = now() + 2'000'000'000;
    for (const auto &one : seen) {
      while (one->last.load(std::memory_order_acquire) != seq) {
        if (now() > deadline) {
          return false;
        }
      }
    }
    return true;
  }
  Engine publisher;
  std::vector<std::unique_ptr<Engine>> subscriberEngines;
};

int64_t percentile(const std::vector<int64_t> &sorted, double p) {
  return sorted[std::min(sorted.size() - 1, size_t(double(sorted.size()) * p))];
}


/// ns of one appendMessage() into each of the buffers, per buffer
double encodeCost(size_t buffers, uint64_t count) {
  std::vector<std::string> streams(buffers);
  for (std::string &stream : streams) {
    stream.reserve(1u << 20);
  }
  TickMsg tick{};
  const int64_t start = now();
  for (uint64_t i = 0; i < count; ++i) {
    tick.seq = i;
    opaque(&tick);
    for (std::string &stream : streams) {
      wire::appendMessage(stream, i + 1, 0, i % 8, &tick, sizeof(tick));
      if (stream.size() > (1u << 20) - 64) {
        stream.clear(); // as a send would: the capacity stays
      }
    }
  }
  const int64_t end = now();
  for (std::string &stream : streams) {
    opaque(stream.data());
  }
  return double(end - start) / double(count * buffers);
}

void run(size_t subscribers, bool tls, const std::string &certs, uint64_t count) {
  const char *kind = tls ? "TLS" : "TCP";
  int64_t p50 = 0, p99 = 0;
  {
    Fanout fanout(subscribers, tls, certs);
    const uint64_t warmup = count / 10;
    std::vector<int64_t> latencies;
    latencies.reserve(count);
    for (uint64_t i = 0; i < warmup + count; ++i) {
      const int64_t sent = now();
      fanout.feed().publish(i, sent);
      if (!fanout.waitAll(i)) {
        std::fprintf(stderr, "%s, %zu subscribers: message %llu lost\n", kind, subscribers, (unsigned long long)i);
        std::exit(1);
      }
      if (i >= warmup) {
        int64_t last = 0;
        for (const auto &one : seen) {
          last = std::max(last, one->at.load(std::memory_order_relaxed));
        }
        latencies.push_back(last - sent);
      }
    }
    std::ranges::sort(latencies);
    p50 = percentile(latencies, 0.5);
    p99 = percentile(latencies, 0.99);
  }
  double perMessage = 0;
  {
    Fanout fanout(subscribers, tls, certs);
    const uint64_t many = count * 10, warmup = many / 10;
    for (uint64_t i = 0; i < warmup; ++i) {
      fanout.feed().publish(i, 0);
    }
    fanout.waitAll(warmup - 1);
    const int64_t start = now();
    for (uint64_t i = warmup; i < warmup + many; ++i) {
      fanout.feed().publish(i, 0);
    }
    if (!fanout.waitAll(warmup + many - 1)) {
      std::fprintf(stderr, "%s, %zu subscribers: the last message didn't come\n", kind, subscribers);
      std::exit(1);
    }
    perMessage = double(now() - start) / double(many);
  }
  const double encode = encodeCost(subscribers, count * 10);
  std::printf("%-4s %5zu %10lld %10lld %12.1f %14.1f %16.1f\n", kind, subscribers, (long long)p50, (long long)p99,
              perMessage, encode, encode * double(subscribers - 1));
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: %s CERT_DIR [MESSAGES] [tls|tcp]\n", argv[0]);
    return 2;
  }
  const std::string certs = argv[1];
  const uint64_t count = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 20000;
  const std::string only = argc > 3 ? argv[3] : "";
  native::log::Options log;
  log.level = native::log::Level::Error;
  native::log::setup(log);
  std::printf("TcpPublisher to N TcpSubscribers, loopback, I/O threads libuv; latency of %llu messages to the last "
              "subscriber, throughput of %llu\n",
              (unsigned long long)count, (unsigned long long)count * 10);
  std::printf("%-4s %5s %10s %10s %12s %14s %16s\n", "", "subs", "p50 (ns)", "p99 (ns)", "ns/msg", "encode ns/sub",
              "saved at most");
  for (const bool tls : {false, true}) {
    if ((tls && only == "tcp") || (!tls && only == "tls")) {
      continue;
    }
    for (const size_t subscribers : {size_t(1), size_t(4), size_t(16)}) {
      run(subscribers, tls, certs, count);
    }
  }
  return 0;
}
