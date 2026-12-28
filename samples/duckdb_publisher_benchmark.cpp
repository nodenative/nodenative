// DuckDbPublisher: what writing messages into a table of DuckDB costs, from the node's ring to the commit, on its
// thread. A trade has 12 columns: the symbol's name, ids, prices, a bool, a text of up to 14 bytes, a time, a
// duration and 4 ints.
//   batch N   N trades put in the ring while the node's thread waits, then let go: the time until written() has them,
//             per row and per batch (append, N = 1, 16, 256, 4096)
//   latest N  the same into a table of mode latest, N symbols: INSERT ... ON CONFLICT DO UPDATE
//   latency   a trade, then the next once the node has written it: from its publish to written(), the node's thread
//             asleep between them (its wakeup is in it); the median and the 99th percentile of 2000
//   copy F    what a roll of files costs the node's thread (files: in doc/engine/duckdb.md): the table of 102400
//             trades into a file of Parquet, CSV or JSON by COPY, then emptied by DELETE; per row and per file
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: duckdb_publisher_benchmark [ROUNDS] [FILTER]   (5; FILTER: the cases whose name has it, e.g. latest)
// The machine must be idle: check uptime before and after.

#include <native/Loop.hpp>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/DuckDbNodes.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/EngineThread.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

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
    _positions = registerMsg<TradeMsg, MainSymbol>("Positions");
  }
  void trade(SymbolId symbol, const TradeMsg &msg) { _trades.publish(symbol, msg); }
  void position(SymbolId symbol, const TradeMsg &msg) { _positions.publish(symbol, msg); }

private:
  Publisher _trades, _positions;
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

constexpr uint32_t Symbols = 4096;

struct Bench {
  Bench() {
    engine.configure(parseYaml(R"(
symbols:
  - { type: main, capacity: 8192 }
threads:
  - { name: db }
nodes:
  - { name: source, type: Source }
  - name: toDuck
    type: DuckDbPublisher
    thread: db
    params: { messages: { Trades: {}, Positions: { mode: latest } }, capacity: 8192 }
)",
                               "bench.yaml"));
    engine.start();
    source = &dynamic_cast<Source &>(*engine.findNode("source"));
    publisher = &dynamic_cast<DuckDbPublisherNode &>(*engine.findNode("toDuck"));
    SymbolTable<MainSymbol> table = engine.getSymbolTable<MainSymbol>();
    for (uint32_t i = 0; i < Symbols; ++i) {
      symbols.push_back(table.getIndex(MainSymbol::of(("S" + std::to_string(i)).c_str())));
    }
  }
  ~Bench() { engine.stop(); }

  /// Waits until the node has written `rows` rows since the start
  void waitWritten(uint64_t rows) const {
    while (publisher->written() < rows) {
    }
  }

  /// ns per batch of n messages, published while the node's thread waits: the median of the batches
  double batches(uint32_t n, bool latest, uint32_t count) {
    std::vector<double> times;
    for (uint32_t b = 0; b < count; ++b) {
      auto state = std::make_shared<std::atomic<int>>(0);
      publisher->engineThread()->loop()->post([state] {
        state->store(1);
        while (state->load() != 2) {
        }
      });
      while (state->load() != 1) {
      }
      const uint64_t target = publisher->written() + n;
      for (uint32_t i = 0; i < n; ++i) {
        const TradeMsg msg = trade(++id);
        latest ? source->position(symbols[i % Symbols], msg) : source->trade(symbols[i % Symbols], msg);
      }
      const auto start = Clock::now();
      state->store(2);
      waitWritten(target);
      times.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
    std::ranges::sort(times);
    return times[times.size() / 2];
  }

  /// ns of a roll of the table trades, filled with 25 batches of 4096 trades, into a file of a format
  double roll(const std::string &format) {
    batches(4096, false, 25);
    const std::string file = (folder / ("trades." + format)).generic_string();
    // As the node: a duration into Parquet as its nanoseconds
    const std::string columns = format == "parquet" ? "* REPLACE (epoch_ns(age) AS age)" : "*";
    const auto start = Clock::now();
    engine.query("COPY (SELECT " + columns + " FROM trades) TO '" + file + "' (FORMAT " + format + ")");
    engine.query("DELETE FROM trades");
    const auto end = Clock::now();
    std::filesystem::remove(file);
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
  }

  /// ns from a publish to its row, for each of n trades one after the other: sorted
  std::vector<double> latencies(uint32_t n) {
    std::vector<double> times;
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t target = publisher->written() + 1;
      std::this_thread::sleep_for(std::chrono::microseconds(200)); // the node's thread goes to sleep
      const auto start = Clock::now();
      source->trade(symbols[i % Symbols], trade(++id));
      waitWritten(target);
      times.push_back(double(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count()));
    }
    std::ranges::sort(times);
    return times;
  }

  std::filesystem::path folder =
      std::filesystem::temp_directory_path() / ("nn-duckbench-" + std::to_string(std::random_device()() % 1000000000));
  Engine engine;
  Source *source = nullptr;
  DuckDbPublisherNode *publisher = nullptr;
  std::vector<SymbolId> symbols;
  uint64_t id = 0;
};

struct Case {
  std::string name;
  std::vector<double> rounds; // ns per row (batch, latest), or ns (latency)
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
  for (const uint32_t n : {1u, 16u, 256u, 4096u}) {
    cases.push_back({"batch " + std::to_string(n), {}, {}, {}});
  }
  for (const uint32_t n : {16u, 256u, 4096u}) {
    cases.push_back({"latest " + std::to_string(n), {}, {}, {}});
  }
  cases.push_back({"latency", {}, {}, {}});
  for (const char *format : {"parquet", "csv", "json"}) {
    cases.push_back({std::string("copy ") + format, {}, {}, {}});
  }
  std::filesystem::create_directories(bench.folder);
  for (int round = 0; round < rounds; ++round) {
    for (Case &c : cases) {
      if (c.name.find(filter) == std::string::npos) {
        continue;
      }
      bench.engine.query("DELETE FROM trades"); // the same table in each round
      if (c.name.starts_with("copy ")) {
        constexpr uint32_t Rows = 4096 * 25;
        const double file = bench.roll(c.name.substr(5));
        c.perBatch.push_back(file);
        c.rounds.push_back(file / Rows);
        std::printf("round %d  %-12s %9.1f ns per row  %10.0f ns per file  (%u rows)\n", round + 1, c.name.c_str(),
                    c.rounds.back(), file, Rows);
      } else if (c.name == "latency") {
        const std::vector<double> times = bench.latencies(2000);
        c.rounds.push_back(times[times.size() / 2]);
        c.p99.push_back(times[times.size() * 99 / 100]);
        std::printf("round %d  %-12s p50 %9.0f ns  p99 %9.0f ns\n", round + 1, c.name.c_str(), c.rounds.back(),
                    c.p99.back());
      } else {
        const bool latest = c.name.starts_with("latest");
        const uint32_t n = uint32_t(std::stoul(c.name.substr(c.name.find(' ') + 1)));
        const uint32_t count = std::max(20u, 100000u / n);
        const double batch = bench.batches(n, latest, count);
        c.perBatch.push_back(batch);
        c.rounds.push_back(batch / n);
        std::printf("round %d  %-12s %9.1f ns per row  %10.0f ns per batch  (%u batches)\n", round + 1, c.name.c_str(),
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
    if (c.name == "latency") {
      std::printf("%-12s p50 %9.0f ns (%.0f, %.0f)  p99 %9.0f ns\n", c.name.c_str(), median(c.rounds), min, max,
                  median(c.p99));
    } else {
      std::printf("%-12s %9.1f ns per row (%.1f, %.1f)  %10.0f ns per %s\n", c.name.c_str(), median(c.rounds), min, max,
                  median(c.perBatch), c.name.starts_with("copy ") ? "file" : "batch");
    }
  }
  std::filesystem::remove_all(bench.folder);
  std::printf("written %llu rows, %llu commits, %llu failed\n",
              static_cast<unsigned long long>(bench.publisher->written()),
              static_cast<unsigned long long>(bench.publisher->commits()),
              static_cast<unsigned long long>(bench.publisher->failed()));
  return 0;
}
