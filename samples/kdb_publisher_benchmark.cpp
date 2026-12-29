// KdbPublisher: what sending messages to q costs, from a ring node to the socket. Each publisher reads a Disruptor of
// its own. q is a fake one on threads of this process (a thread per connection, waiting in poll as q does): it logs
// in, answers meta, and reads the async messages, checked whole. A trade has 12 columns: the symbol's name, ids,
// prices, a bool, a text of up to 14 bytes, a time, a duration and 4 ints. The trades are made before: a publish only
// copies one into the ring.
//   batch N      N trades put in the ring while the node's thread waits, then let go: the time until written() has
//                them, per row and per batch (N = 1, 16, 256, 4096), and what a publish into the ring cost the
//                publisher (the hot path: the node serializes on its own thread)
//   send N       the same with a sendThread, which sends the buffers that the node's thread fills (N = 256, 4096)
//   compressed N the same with compress: true (N = 256, 4096)
//   latest N     the same with mode: latest, trades of N symbols: a copy of each, then a row each, q's upsert (N =
//   4096) latest N/64  the same, the trades of 64 symbols in turn: the node keeps the latest of each, and sends 64
//   rows; per
//                trade (N = 4096)
//   latency      a trade, then the next once the node has sent it: from its publish to written() (the message went
//                whole to the socket), the node's thread asleep between them (its wakeup is in it); the median and the
//                99th percentile of 2000
//   latency busy the same from a node on a busy thread, which never sleeps
//   latency send the same with a sendThread: two wakeups
//   latency q    the same until the fake q has read the message whole: the loopback and q's wakeup are in it
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: kdb_publisher_benchmark [ROUNDS] [FILTER]   (5; FILTER: the cases whose name has it, e.g. latency)
// The machine must be idle: check uptime before and after.

#include "../src/engine/KdbIpc.hpp" // internal
#include "../src/engine/NetIo.hpp"  // internal

#include <native/Loop.hpp>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/EngineThread.hpp>
#include <native/engine/KdbNodes.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace native::engine;
using native::util::NanoDuration;
using native::util::NanoTimestamp;
namespace netio = native::engine::netio;

namespace bench {

struct Inner {
  int32_t x;
  int32_t y;
  NN_FIELDS(Inner, x, y)
};

struct TradeMsg {
  NN_MSG("bench.Trade", 1)
  uint64_t id;
  int64_t price;
  double qty;
  bool buy;
  char note[15];
  NanoTimestamp time;
  NanoDuration age;
  Inner inner;
  int32_t levels[2];
  NN_FIELDS(TradeMsg, id, price, qty, buy, note, time, age, inner, levels)
};

} // namespace bench

NN_REGISTER_MSG(bench::TradeMsg)

namespace {

using bench::TradeMsg;
using Clock = std::chrono::steady_clock;

class Source : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _trades = registerMsg<TradeMsg, MainSymbol>("Trades");
    _compressed = registerMsg<TradeMsg, MainSymbol>("Compressed");
    _busy = registerMsg<TradeMsg, MainSymbol>("Busy");
    _sent = registerMsg<TradeMsg, MainSymbol>("Sent");
    _latest = registerMsg<TradeMsg, MainSymbol>("Latest");
  }
  void trade(SymbolId symbol, const TradeMsg &msg) { _trades.publish(symbol, msg); }
  void compressed(SymbolId symbol, const TradeMsg &msg) { _compressed.publish(symbol, msg); }
  void busy(SymbolId symbol, const TradeMsg &msg) { _busy.publish(symbol, msg); }
  void sent(SymbolId symbol, const TradeMsg &msg) { _sent.publish(symbol, msg); }
  void latest(SymbolId symbol, const TradeMsg &msg) { _latest.publish(symbol, msg); }

private:
  Publisher _trades, _compressed, _busy, _sent, _latest;
};
NN_REGISTER_NODE(Source)

TradeMsg trade(uint64_t id) {
  TradeMsg msg{};
  msg.id = id;
  msg.price = int64_t(id % 1000) * 100;
  msg.qty = 1.5 * double(id % 100);
  msg.buy = id % 2 == 1;
  std::snprintf(msg.note, sizeof(msg.note), "order %llu", static_cast<unsigned long long>(id % 100000));
  msg.time = NanoTimestamp(NanoDuration(1'766'224'800'000'000'000 + int64_t(id) * 1'000));
  msg.age = NanoDuration(int64_t(id % 1000) * 1'000);
  msg.inner = {int32_t(id), -int32_t(id)};
  msg.levels[0] = 7;
  msg.levels[1] = int32_t(id);
  return msg;
}

/// The response to meta for the trades: sym s, id j, price j, qty f, buy b, note C, time p, age n, then 4 ints; to
/// (keys; meta) with the key sym first
std::string metaResponse(bool keys) {
  const std::pair<const char *, char> columns[] = {
      {"sym", 's'},  {"id", 'j'},  {"price", 'j'},   {"qty", 'f'},     {"buy", 'b'},      {"note", 'C'},
      {"time", 'p'}, {"age", 'n'}, {"inner.x", 'i'}, {"inner.y", 'i'}, {"levels.0", 'i'}, {"levels.1", 'i'}};
  std::string out;
  kdb::Writer writer(out);
  writer.begin(kdb::MessageType::Response);
  if (keys) {
    writer.list(2);
    writer.symbols(1);
    writer.symbolItem("sym");
  }
  writer.dict();
  writer.table();
  writer.symbols(1);
  writer.symbolItem("c");
  writer.list(1);
  writer.symbols(std::size(columns));
  std::string types;
  for (const auto &[name, type] : columns) {
    writer.symbolItem(name);
    types += type;
  }
  writer.table();
  writer.symbols(3);
  writer.symbolItem("t");
  writer.symbolItem("f");
  writer.symbolItem("a");
  writer.list(3);
  writer.chars(types);
  for (int k = 0; k < 2; ++k) {
    writer.symbols(std::size(columns));
    for (size_t i = 0; i < std::size(columns); ++i) {
      writer.symbolItem("");
    }
  }
  writer.end();
  return out;
}

/// q on threads of its own: a thread per connection, which logs it in, answers meta and reads the async messages
class FakeQ {
public:
  FakeQ() : _listener(netio::tcpListen(netio::resolve("127.0.0.1:0"))) {
    _port = netio::portOf(_listener.localAddress());
    _accepter = std::thread([this] { accept(); });
  }
  ~FakeQ() {
    _stop = true;
    _accepter.join();
    for (std::thread &thread : _connections) {
      thread.join();
    }
  }
  std::string address() const { return "127.0.0.1:" + std::to_string(_port); }
  /// The rows of the async messages read whole
  uint64_t rows() const { return _rows.load(std::memory_order_acquire); }

private:
  void accept() {
    while (!_stop) {
      if (netio::waitReady(_listener, false, std::chrono::milliseconds(10))) {
        if (netio::Socket socket = netio::tcpAccept(_listener)) {
          _connections.emplace_back([this, s = std::make_shared<netio::Socket>(std::move(socket))] { serve(*s); });
        }
      }
    }
  }

  void serve(netio::Socket &socket) {
    std::string in;
    bool loggedIn = false;
    std::vector<char> buffer(1 << 20);
    while (!_stop) {
      const ssize_t got = netio::receiveSome(socket, buffer.data(), buffer.size());
      if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        netio::waitReady(socket, false, std::chrono::milliseconds(10));
        continue;
      }
      if (got <= 0) {
        return;
      }
      in.append(buffer.data(), size_t(got));
      if (!loggedIn) {
        const size_t end = in.find('\0');
        if (end == std::string::npos) {
          continue;
        }
        in.erase(0, end + 1);
        send(socket, std::string(1, '\3'));
        loggedIn = true;
      }
      size_t at = 0;
      while (in.size() - at >= kdb::HeaderSize) {
        uint32_t size;
        std::memcpy(&size, in.data() + at + 4, 4);
        if (in.size() - at < size) {
          break;
        }
        handle(socket, {reinterpret_cast<const std::byte *>(in.data() + at), size});
        at += size;
      }
      in.erase(0, at);
    }
  }

  void handle(netio::Socket &socket, std::span<const std::byte> message) {
    const kdb::Header header = kdb::readHeader(message);
    if (header.type == kdb::MessageType::Sync) {
      send(socket, metaResponse(kdb::readMessage(message).text().starts_with("(keys")));
      return;
    }
    std::span<const std::byte> plain = message;
    if (header.compressed) {
      kdb::uncompress(message, _uncompressed, size_t(1) << 30);
      plain = {reinterpret_cast<const std::byte *>(_uncompressed.data()), _uncompressed.size()};
    }
    kdb::Object columns = kdb::readMessage(plain).objects()[2];
    if (columns.type() == kdb::Type::Table) { // latest
      columns = columns.values();
    }
    _rows.fetch_add(columns.objects()[0].size(), std::memory_order_release);
  }

  static void send(netio::Socket &socket, const std::string &bytes) {
    for (size_t sent = 0; sent < bytes.size();) {
      const ssize_t n = netio::sendSome(socket, bytes.data() + sent, bytes.size() - sent);
      if (n < 0) {
        return;
      }
      sent += size_t(n);
    }
  }

  netio::Socket _listener;
  uint16_t _port = 0;
  std::atomic<bool> _stop{false};
  std::atomic<uint64_t> _rows{0};
  std::thread _accepter;
  std::list<std::thread> _connections; // of the accepter's thread until the stop
  thread_local static std::string _uncompressed;
};
thread_local std::string FakeQ::_uncompressed;

constexpr uint32_t Symbols = 4096;

struct Bench {
  Bench() {
    const std::string params = "address: '" + q.address() + "', messages: ";
    engine.configure(parseYaml(R"(
symbols:
  - { type: main, capacity: 8192 }
threads:
  - { name: kdb }
  - { name: kdbz }
  - { name: kdbBusy, io: busy }
  - { name: kdbs }
  - { name: kdbsSend }
  - { name: kdbl }
nodes:
  - { name: source, type: Source }
  - { name: ring, type: Disruptor, params: { capacity: 8192, messages: [Trades] } }
  - { name: ringz, type: Disruptor, params: { capacity: 8192, messages: [Compressed] } }
  - { name: ringBusy, type: Disruptor, params: { capacity: 8192, messages: [Busy] } }
  - { name: rings, type: Disruptor, params: { capacity: 8192, messages: [Sent] } }
  - { name: ringl, type: Disruptor, params: { capacity: 8192, messages: [Latest] } }
  - { name: toQ, type: KdbPublisher, thread: kdb, params: { ring: ring, )" +
                                   params + R"({ Trades: { table: trade } } } }
  - { name: toQz, type: KdbPublisher, thread: kdbz, params: { ring: ringz, compress: true, )" +
                                   params + R"({ Compressed: { table: trade } } } }
  - { name: toQBusy, type: KdbPublisher, thread: kdbBusy, params: { ring: ringBusy, )" +
                                   params + R"({ Busy: { table: trade } } } }
  - { name: toQs, type: KdbPublisher, thread: kdbs, params: { ring: rings, sendThread: kdbsSend, )" +
                                   params + R"({ Sent: { table: trade } } } }
  - { name: toQl, type: KdbPublisher, thread: kdbl, params: { ring: ringl, )" +
                                   params + R"({ Latest: { table: position, mode: latest } } } }
)",
                               "bench.yaml"));
    engine.start();
    source = &dynamic_cast<Source &>(*engine.findNode("source"));
    plain = &dynamic_cast<KdbPublisherNode &>(*engine.findNode("toQ"));
    compressed = &dynamic_cast<KdbPublisherNode &>(*engine.findNode("toQz"));
    busy = &dynamic_cast<KdbPublisherNode &>(*engine.findNode("toQBusy"));
    sender = &dynamic_cast<KdbPublisherNode &>(*engine.findNode("toQs"));
    latest = &dynamic_cast<KdbPublisherNode &>(*engine.findNode("toQl"));
    SymbolTable<MainSymbol> table = engine.getSymbolTable<MainSymbol>();
    for (uint32_t i = 0; i < Symbols; ++i) {
      symbols.push_back(table.getIndex(MainSymbol::of(("S" + std::to_string(i)).c_str())));
      trades.push_back(trade(i + 1)); // made before: a publish only copies one
    }
  }
  ~Bench() { engine.stop(); }

  void publish(KdbPublisherNode *node, uint32_t i, uint32_t spread = Symbols) {
    const TradeMsg &msg = trades[i % Symbols];
    if (node == latest) {
      source->latest(symbols[i % spread], msg);
    } else if (node == plain) {
      source->trade(symbols[i % Symbols], msg);
    } else if (node == compressed) {
      source->compressed(symbols[i % Symbols], msg);
    } else if (node == sender) {
      source->sent(symbols[i % Symbols], msg);
    } else {
      source->busy(symbols[i % Symbols], msg);
    }
  }

  /// ns per batch of n messages of spread symbols, published while the node's thread waits: the median of the batches,
  /// and of the publishes of the batches into publishNs
  double batches(KdbPublisherNode *node, uint32_t n, uint32_t count, double &publishNs, uint32_t spread = Symbols) {
    std::vector<double> times, publishes;
    for (uint32_t b = 0; b < count; ++b) {
      auto state = std::make_shared<std::atomic<int>>(0);
      node->engineThread()->loop()->post([state] {
        state->store(1);
        while (state->load() != 2) {
        }
      });
      while (state->load() != 1) {
      }
      const uint64_t target = node->written() + std::min(n, spread); // latest: a row per symbol
      const auto first = Clock::now();
      for (uint32_t i = 0; i < n; ++i) {
        publish(node, i, spread);
      }
      const auto start = Clock::now();
      state->store(2);
      while (node->written() < target) {
      }
      times.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
      publishes.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(start - first).count()));
    }
    std::ranges::sort(times);
    std::ranges::sort(publishes);
    publishNs = publishes[publishes.size() / 2] / n;
    return times[times.size() / 2];
  }

  /// ns from a publish to written() (toQ: until q read it), for each of n trades one after the other: sorted
  std::vector<double> latencies(KdbPublisherNode *node, uint32_t n, bool toQ) {
    std::vector<double> times;
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t target = toQ ? q.rows() + 1 : node->written() + 1;
      std::this_thread::sleep_for(std::chrono::microseconds(200)); // the node's thread goes to sleep
      const auto start = Clock::now();
      publish(node, i);
      while ((toQ ? q.rows() : node->written()) < target) {
      }
      times.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
    std::ranges::sort(times);
    return times;
  }

  FakeQ q;
  Engine engine;
  Source *source = nullptr;
  KdbPublisherNode *plain = nullptr, *compressed = nullptr, *busy = nullptr, *sender = nullptr, *latest = nullptr;
  std::vector<SymbolId> symbols;
  std::vector<TradeMsg> trades;
};

struct Case {
  std::string name;
  std::vector<double> rounds; // ns per row (batch), or ns (latency)
  std::vector<double> perBatch;
  std::vector<double> p99;
  std::vector<double> publish; // ns per publish into the ring
};

double median(std::vector<double> values) {
  std::ranges::sort(values);
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const std::string filter = argc > 2 ? argv[2] : "";
  Bench bench;
  std::vector<Case> cases;
  for (const uint32_t n : {1u, 16u, 256u, 4096u}) {
    cases.push_back({"batch " + std::to_string(n), {}, {}, {}, {}});
  }
  for (const uint32_t n : {256u, 4096u}) {
    cases.push_back({"send " + std::to_string(n), {}, {}, {}, {}});
  }
  for (const uint32_t n : {256u, 4096u}) {
    cases.push_back({"compressed " + std::to_string(n), {}, {}, {}, {}});
  }
  cases.push_back({"latest 4096", {}, {}, {}, {}});
  cases.push_back({"latest 4096/64", {}, {}, {}, {}});
  for (const char *name : {"latency", "latency busy", "latency send", "latency q"}) {
    cases.push_back({name, {}, {}, {}, {}});
  }
  for (int round = 0; round < rounds; ++round) {
    for (Case &c : cases) {
      if (c.name.find(filter) == std::string::npos) {
        continue;
      }
      if (c.name.starts_with("latency")) {
        KdbPublisherNode *node = c.name == "latency busy"   ? bench.busy
                                 : c.name == "latency send" ? bench.sender
                                                            : bench.plain;
        const std::vector<double> times = bench.latencies(node, 2000, c.name == "latency q");
        c.rounds.push_back(times[times.size() / 2]);
        c.p99.push_back(times[times.size() * 99 / 100]);
        std::printf("round %d  %-14s p50 %9.0f ns  p99 %9.0f ns\n", round + 1, c.name.c_str(), c.rounds.back(),
                    c.p99.back());
      } else {
        KdbPublisherNode *node = c.name.starts_with("compressed") ? bench.compressed
                                 : c.name.starts_with("send")     ? bench.sender
                                 : c.name.starts_with("latest")   ? bench.latest
                                                                  : bench.plain;
        const uint32_t n = uint32_t(std::stoul(c.name.substr(c.name.find(' ') + 1)));
        const uint32_t spread = c.name.ends_with("/64") ? 64 : Symbols;
        const uint32_t count = std::max(20u, 100000u / n);
        double publish = 0;
        const double batch = bench.batches(node, n, count, publish, spread);
        c.perBatch.push_back(batch);
        c.rounds.push_back(batch / n);
        c.publish.push_back(publish);
        std::printf("round %d  %-14s %9.1f ns per row  %10.0f ns per batch  publish %6.1f ns  (%u batches)\n",
                    round + 1, c.name.c_str(), c.rounds.back(), batch, publish, count);
      }
      std::fflush(stdout);
    }
  }
  std::printf("\nmedian of %d rounds (min, max)\n", rounds);
  for (const Case &c : cases) {
    if (c.rounds.empty()) {
      continue;
    }
    const auto [min, max] = std::ranges::minmax(c.rounds);
    if (c.name.starts_with("latency")) {
      std::printf("%-14s p50 %9.0f ns (%.0f, %.0f)  p99 %9.0f ns\n", c.name.c_str(), median(c.rounds), min, max,
                  median(c.p99));
    } else {
      std::printf("%-14s %9.1f ns per row (%.1f, %.1f)  %10.0f ns per batch  publish %6.1f ns\n", c.name.c_str(),
                  median(c.rounds), min, max, median(c.perBatch), median(c.publish));
    }
  }
  const auto counts = [](const char *name, const KdbPublisherNode *node) {
    std::printf("%s: %llu rows in %llu messages, %llu dropped, %llu disconnections, %llu stalls\n", name,
                static_cast<unsigned long long>(node->written()), static_cast<unsigned long long>(node->messages()),
                static_cast<unsigned long long>(node->dropped()),
                static_cast<unsigned long long>(node->disconnections()),
                static_cast<unsigned long long>(node->stalls()));
  };
  counts("toQ", bench.plain);
  counts("toQz", bench.compressed);
  counts("toQBusy", bench.busy);
  counts("toQs", bench.sender);
  counts("toQl", bench.latest);
  std::printf("q read %llu rows\n", static_cast<unsigned long long>(bench.q.rows()));
  return 0;
}
