// KdbSubscriber: what reading the updates of q costs, from the socket to the subscribers. q is a fake tickerplant on a
// thread of this process: it logs in and answers .u.sub; then this thread writes the updates to the connection, as q
// would. A trade has 12 columns: the symbol's name, ids, prices, a bool, a text of up to 14 bytes, a time, a duration
// and 4 ints, which fill the fields of their names. The updates are made before. The subscribers count the rows, on
// the node's thread.
//   batch N      an update of N trades of one symbol written to the socket, then the time until the subscribers got
//                them all, per row (N = 1, 16, 256, 4096)
//   symbols N    the same, the trades of 64 symbols in turn: a lookup of the name per row (N = 4096)
//   compressed N the same, the update compressed as q does: the node expands it first (N = 4096)
//   loopback N   the bytes of batch N to a thread that spins on recv() until it has them whole, per row: what TCP over
//                loopback costs alone, without the node (N = 4096)
//   latency      an update of a trade, then the next once it was published: from its write to the subscriber's call,
//                the node's thread asleep between them (its wakeup is in it); the median and the 99th percentile of
//                2000
//   latency busy the same to a node on a busy thread, which never sleeps
//   loopback     the same bytes to a thread that spins on recv(), as loopback N
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: kdb_subscriber_benchmark [ROUNDS] [FILTER]   (5; FILTER: the cases whose name has it, e.g. latency)
// The machine must be idle: check uptime before and after.

#include "../src/engine/KdbIpc.hpp" // internal
#include "../src/engine/NetIo.hpp"  // internal

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/KdbNodes.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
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

struct SubTradeMsg {
  NN_MSG("bench.SubTrade", 1)
  uint64_t id;
  int64_t price;
  double qty;
  bool buy;
  char note[15];
  NanoTimestamp time;
  NanoDuration age;
  Inner inner;
  int32_t levels[2];
  NN_FIELDS(SubTradeMsg, id, price, qty, buy, note, time, age, inner, levels)
};

} // namespace bench

NN_REGISTER_MSG(bench::SubTradeMsg)

namespace {

using bench::SubTradeMsg;
using Clock = std::chrono::steady_clock;
using kdb::Type;

/// Counts the rows of Trades and BusyTrades; the time of the last call while stamp is on
class Counter : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    engine().subscribeMsg<SubTradeMsg, MainSymbol, &Counter::onTrade>(*this, "Trades");
    engine().subscribeMsg<SubTradeMsg, MainSymbol, &Counter::onBusy>(*this, "BusyTrades");
  }
  void onTrade(SymbolId, const SubTradeMsg &msg) { got(trades, sum, msg); }
  void onBusy(SymbolId, const SubTradeMsg &msg) { got(busy, busySum, msg); }

  std::atomic<uint64_t> trades{0}, busy{0};
  std::atomic<bool> stamp{false};
  std::atomic<int64_t> last{0};  // ns of Clock
  uint64_t sum = 0, busySum = 0; // of each thread

private:
  void got(std::atomic<uint64_t> &count, uint64_t &total, const SubTradeMsg &msg) {
    total += msg.id + uint64_t(msg.price); // read
    if (stamp.load(std::memory_order_relaxed)) {
      last.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
    }
    count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_release);
  }
};
NN_REGISTER_NODE(Counter)

using Write = std::function<void(kdb::Writer &)>;

/// The columns of the trades, in q's order: sym s, id j, price j, qty f, buy b, note C, time p, age n, then 4 ints
const std::pair<const char *, Type> Columns[] = {
    {"sym", Type::Symbol},  {"id", Type::Long},     {"price", Type::Long},     {"qty", Type::Float},
    {"buy", Type::Boolean}, {"note", Type::List},   {"time", Type::Timestamp}, {"age", Type::Timespan},
    {"inner.x", Type::Int}, {"inner.y", Type::Int}, {"levels.0", Type::Int},   {"levels.1", Type::Int}};

/// A table of n trades, from first, of symbols names in turn (none: the empty table of the schema)
void tradeTable(kdb::Writer &writer, uint32_t n, uint64_t first, const std::vector<std::string> &names) {
  constexpr int64_t Epoch = 946'684'800'000'000'000; // q's times start at 2000
  writer.table();
  writer.symbols(uint32_t(std::size(Columns)));
  for (const auto &column : Columns) {
    writer.symbolItem(column.first);
  }
  writer.list(uint32_t(std::size(Columns)));
  writer.symbols(n);
  for (uint32_t i = 0; i < n; ++i) {
    writer.symbolItem(names[i % names.size()]);
  }
  const auto fill = [&](Type type, auto value) {
    using T = decltype(value(uint64_t(0)));
    std::byte *at = writer.vector(type, n);
    for (uint32_t i = 0; i < n; ++i) {
      const T item = value(first + i);
      std::memcpy(at + size_t(i) * sizeof(T), &item, sizeof(T));
    }
  };
  fill(Type::Long, [](uint64_t id) { return int64_t(id); });
  fill(Type::Long, [](uint64_t id) { return int64_t(id % 1000) * 100; });
  fill(Type::Float, [](uint64_t id) { return 1.5 * double(id % 100); });
  fill(Type::Boolean, [](uint64_t id) { return uint8_t(id % 2); });
  writer.list(n);
  for (uint32_t i = 0; i < n; ++i) {
    char note[15];
    std::snprintf(note, sizeof(note), "order %llu", static_cast<unsigned long long>((first + i) % 100000));
    writer.chars(note);
  }
  fill(Type::Timestamp, [](uint64_t id) { return 1'766'224'800'000'000'000 - Epoch + int64_t(id) * 1'000; });
  fill(Type::Timespan, [](uint64_t id) { return int64_t(id % 1000) * 1'000; });
  fill(Type::Int, [](uint64_t id) { return int32_t(id); });
  fill(Type::Int, [](uint64_t id) { return -int32_t(id); });
  fill(Type::Int, [](uint64_t) { return int32_t(7); });
  fill(Type::Int, [](uint64_t id) { return int32_t(id); });
}

/// An update (`upd; `trade; rows)
std::string update(uint32_t n, const std::vector<std::string> &names) {
  std::string out;
  kdb::Writer writer(out);
  writer.begin(kdb::MessageType::Async);
  writer.list(3);
  writer.symbol("upd");
  writer.symbol("trade");
  tradeTable(writer, n, 1, names);
  writer.end();
  return out;
}

void sendAll(const netio::Socket &socket, const std::string &bytes) {
  for (size_t sent = 0; sent < bytes.size();) {
    const ssize_t n = netio::sendSome(socket, bytes.data() + sent, bytes.size() - sent);
    if (n < 0) {
      std::fprintf(stderr, "send: %s\n", netio::errorText(errno).c_str());
      std::exit(1);
    }
    sent += size_t(n);
    if (n == 0) {
      netio::waitReady(socket, true, std::chrono::milliseconds(10));
    }
  }
}

/// A tickerplant on a port of 127.0.0.1, on a thread: it logs the connections in and answers their calls with
/// (`trade; the empty table), until take() gives the benchmark the connection that is open
class FakeTp {
public:
  FakeTp()
      : _listener(netio::tcpListen(netio::resolve("127.0.0.1:0"))), _port(netio::portOf(_listener.localAddress())) {
    _thread = std::thread([this] { run(); });
  }
  ~FakeTp() {
    _stop = true;
    if (_thread.joinable()) {
      _thread.join();
    }
  }
  std::string address() const { return "127.0.0.1:" + std::to_string(_port); }
  netio::Socket take() {
    _give = true;
    _thread.join();
    return std::move(_given);
  }

private:
  void run() {
    netio::Socket connection;
    std::string in;
    bool loggedIn = false;
    while (!_stop) {
      if (_give && connection) {
        _given = std::move(connection);
        return;
      }
      if (!connection) {
        if (netio::waitReady(_listener, false, std::chrono::milliseconds(10))) {
          connection = netio::tcpAccept(_listener);
          in.clear();
          loggedIn = false;
        }
        continue;
      }
      if (!netio::waitReady(connection, false, std::chrono::milliseconds(1))) {
        continue;
      }
      char buffer[4096];
      const ssize_t got = netio::receiveSome(connection, buffer, sizeof(buffer));
      if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        continue;
      }
      if (got <= 0) {
        connection.close();
        continue;
      }
      in.append(buffer, size_t(got));
      if (!loggedIn) {
        const size_t end = in.find('\0');
        if (end == std::string::npos) {
          continue;
        }
        in.erase(0, end + 1);
        sendAll(connection, std::string(1, '\3'));
        loggedIn = true;
      }
      while (in.size() >= kdb::HeaderSize) {
        uint32_t size;
        std::memcpy(&size, in.data() + 4, 4);
        if (in.size() < size) {
          break;
        }
        in.erase(0, size); // a subscription: (`.u.sub; `trade; `)
        std::string answer;
        kdb::Writer writer(answer);
        writer.begin(kdb::MessageType::Response);
        writer.list(2);
        writer.symbol("trade");
        tradeTable(writer, 0, 0, {});
        writer.end();
        sendAll(connection, answer);
      }
    }
  }

  netio::Socket _listener;
  uint16_t _port;
  netio::Socket _given;
  std::atomic<bool> _stop{false}, _give{false};
  std::thread _thread;
};

/// The bytes of an update to a thread that spins on recv(): the loopback alone. The reader connects, as the node does;
/// the writer is accepted, as the tickerplant's connection is. Made for its case only: its thread spins while it lives.
class Loopback {
public:
  explicit Loopback(size_t size) : _size(size) {
    const netio::Socket listener = netio::tcpListen(netio::resolve("127.0.0.1:0"));
    _reader = netio::tcpConnect(netio::resolve("127.0.0.1:" + std::to_string(netio::portOf(listener.localAddress()))));
    while (!(writer = netio::tcpAccept(listener))) {
      netio::waitReady(listener, false, std::chrono::milliseconds(10));
    }
    netio::waitReady(_reader, true, std::chrono::milliseconds(1000));
    _thread = std::thread([this] { run(); });
  }
  ~Loopback() {
    _stop = true;
    _thread.join();
  }

  netio::Socket writer;
  std::atomic<uint64_t> count{0};
  std::atomic<int64_t> last{0}; // ns of Clock: when the last update was whole

private:
  void run() {
    std::vector<char> buffer(1 << 20); // as the node's, which grows to hold a message whole
    size_t have = 0;
    while (!_stop.load(std::memory_order_relaxed)) {
      const ssize_t got = netio::receiveSome(_reader, buffer.data(), buffer.size());
      if (got <= 0) {
        continue;
      }
      have += size_t(got);
      if (have >= _size) {
        have -= _size;
        last.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_release);
      }
    }
  }

  size_t _size;
  netio::Socket _reader;
  std::atomic<bool> _stop{false};
  std::thread _thread;
};

struct Bench {
  Bench() {
    engine.configure(parseYaml(R"(
tables:
  - { name: symbols, rows: [{ name: A }] }
symbols:
  - { type: main, capacity: 256, table: symbols }
threads:
  - { name: kdb }
  - { name: kdbBusy, io: busy }
nodes:
  - { name: fromQ, type: KdbSubscriber, thread: kdb, params: { address: ')" +
                                   tp.address() + R"(', tables: { trade: { message: Trades, type: bench.SubTrade } } } }
  - { name: fromQBusy, type: KdbSubscriber, thread: kdbBusy, params: { address: ')" +
                                   busyTp.address() +
                                   R"(', tables: { trade: { message: BusyTrades, type: bench.SubTrade } } } }
  - { name: counter, type: Counter }
)",
                               "bench.yaml"));
    engine.start();
    plain = dynamic_cast<KdbSubscriberNode *>(engine.findNode("fromQ"));
    busy = dynamic_cast<KdbSubscriberNode *>(engine.findNode("fromQBusy"));
    counter = dynamic_cast<Counter *>(engine.findNode("counter"));
    while (!plain->streaming() || !busy->streaming()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    socket = tp.take();
    busySocket = busyTp.take();
    std::vector<std::string> many;
    for (int i = 0; i < 64; ++i) {
      many.push_back("S" + std::to_string(i));
    }
    for (const uint32_t n : {1u, 16u, 256u, 4096u}) {
      updates.emplace_back("batch " + std::to_string(n), update(n, {"A"}));
    }
    updates.emplace_back("symbols 4096", update(4096, many));
    const std::string plainUpdate = update(4096, {"A"});
    std::string packed;
    kdb::compress({reinterpret_cast<const std::byte *>(plainUpdate.data()), plainUpdate.size()}, packed);
    updates.emplace_back("compressed 4096", packed);
  }
  ~Bench() { engine.stop(); }

  const std::string &bytesOf(const std::string &name) {
    for (const auto &[each, bytes] : updates) {
      if (each == name) {
        return bytes;
      }
    }
    std::abort();
  }

  /// ns per update of n rows: the median of count
  double batches(const std::string &name, uint32_t n, uint32_t count) {
    const bool alone = name.starts_with("loopback");
    const std::string &bytes = bytesOf(alone ? "batch " + std::to_string(n) : name);
    const std::unique_ptr<Loopback> loopback = alone ? std::make_unique<Loopback>(bytes.size()) : nullptr;
    std::atomic<uint64_t> &done = alone ? loopback->count : counter->trades;
    const netio::Socket &to = alone ? loopback->writer : socket;
    const uint64_t rows = alone ? 1 : n; // the loopback counts updates
    std::vector<double> times;
    for (uint32_t b = 0; b < count; ++b) {
      const uint64_t target = done.load() + rows;
      const auto start = Clock::now();
      sendAll(to, bytes);
      while (done.load(std::memory_order_acquire) < target) {
      }
      times.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
    std::ranges::sort(times);
    return times[times.size() / 2];
  }

  /// ns from the write of an update of a trade to its subscriber's call (or the loopback's reader), for each of n:
  /// sorted
  std::vector<double> latencies(const std::string &name, uint32_t n) {
    const std::string &bytes = bytesOf("batch 1");
    const bool alone = name == "loopback";
    const std::unique_ptr<Loopback> loopback = alone ? std::make_unique<Loopback>(bytes.size()) : nullptr;
    std::atomic<uint64_t> &count = alone ? loopback->count : name == "latency busy" ? counter->busy : counter->trades;
    std::atomic<int64_t> &last = alone ? loopback->last : counter->last;
    const netio::Socket &to = alone ? loopback->writer : name == "latency busy" ? busySocket : socket;
    counter->stamp = true;
    std::vector<double> times;
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t target = count.load() + 1;
      std::this_thread::sleep_for(std::chrono::microseconds(200)); // the node's thread goes to sleep
      const int64_t start = Clock::now().time_since_epoch().count();
      sendAll(to, bytes);
      while (count.load(std::memory_order_acquire) < target) {
      }
      times.push_back(double(last.load(std::memory_order_relaxed) - start));
    }
    counter->stamp = false;
    std::ranges::sort(times);
    return times;
  }

  FakeTp tp, busyTp;
  Engine engine;
  KdbSubscriberNode *plain = nullptr, *busy = nullptr;
  Counter *counter = nullptr;
  netio::Socket socket, busySocket;
  std::vector<std::pair<std::string, std::string>> updates;
};

struct Case {
  std::string name;
  std::vector<double> rounds; // ns per row (batch), or ns (latency)
  std::vector<double> perBatch;
  std::vector<double> p99;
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
  for (const auto &[name, bytes] : bench.updates) {
    cases.push_back({name, {}, {}, {}});
  }
  cases.push_back({"loopback 4096", {}, {}, {}});
  for (const char *name : {"latency", "latency busy", "loopback"}) {
    cases.push_back({name, {}, {}, {}});
  }
  for (int round = 0; round < rounds; ++round) {
    for (Case &c : cases) {
      if (c.name.find(filter) == std::string::npos) {
        continue;
      }
      if (c.name.starts_with("latency") || c.name == "loopback") { // before "loopback 4096"
        const std::vector<double> times = bench.latencies(c.name, 2000);
        c.rounds.push_back(times[times.size() / 2]);
        c.p99.push_back(times[times.size() * 99 / 100]);
        std::printf("round %d  %-16s p50 %9.0f ns  p99 %9.0f ns\n", round + 1, c.name.c_str(), c.rounds.back(),
                    c.p99.back());
      } else {
        const uint32_t n = uint32_t(std::stoul(c.name.substr(c.name.find(' ') + 1)));
        const uint32_t count = std::max(20u, 100000u / n);
        const double batch = bench.batches(c.name, n, count);
        c.perBatch.push_back(batch);
        c.rounds.push_back(batch / n);
        std::printf("round %d  %-16s %9.1f ns per row  %10.0f ns per update  (%u updates)\n", round + 1, c.name.c_str(),
                    c.rounds.back(), batch, count);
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
    if (c.name.starts_with("latency") || c.name == "loopback") {
      std::printf("%-16s p50 %9.0f ns (%.0f, %.0f)  p99 %9.0f ns\n", c.name.c_str(), median(c.rounds), min, max,
                  median(c.p99));
    } else {
      std::printf("%-16s %9.1f ns per row (%.1f, %.1f)  %10.0f ns per update\n", c.name.c_str(), median(c.rounds), min,
                  max, median(c.perBatch));
    }
  }
  for (const auto &[name, node] : {std::pair<const char *, KdbSubscriberNode *>{"fromQ", bench.plain},
                                   std::pair<const char *, KdbSubscriberNode *>{"fromQBusy", bench.busy}}) {
    std::printf("%s: %llu rows, %llu dropped, %llu ignored, %llu disconnections\n", name,
                static_cast<unsigned long long>(node->received()), static_cast<unsigned long long>(node->dropped()),
                static_cast<unsigned long long>(node->ignored()),
                static_cast<unsigned long long>(node->disconnections()));
  }
  std::printf("(sums %llu %llu)\n", static_cast<unsigned long long>(bench.counter->sum),
              static_cast<unsigned long long>(bench.counter->busySum));
  return 0;
}
