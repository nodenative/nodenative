// The engine's LvcCycleCache: what a cycle of a calculation costs when it reads each of 16 symbols M times and uses
// the mid price of their quotes, straight from the cache (direct) or through a cycle cache, whose first read of a
// symbol in a cycle reads the cache (only copying a quote whose version changed) and the next ones return that copy.
//   util    a util::LastValueCache: LastValueCache::Subscriber::read() or util::LvcCycleCache (the reference)
//   local   the LVC node of the engine: LvcSubscriber::get() or engine::LvcCycleCache
//   remote  an LVC node with from: the cells of another instance's LVC node, in shared memory (both in this process)
//   older   the same, read in a version 2 that only the reading instance knows: the reads that copy convert them
//   refs    remote, quotes with two symbol ID fields: the reads that copy write the IDs of the reading instance there
//   idle    nobody publishes: after the first cycle no symbol changes
//   busy    another thread publishes the symbols in turns all the time: many change between two cycles
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: lvc_engine_benchmark [ROUNDS] [MS per case] [FILTER]   (5, 200; FILTER: the cases whose name has it)
// The machine must be idle: check uptime before and after.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/LvcNode.hpp>
#include <native/engine/Node.hpp>
#include <native/log.hpp>
#include <native/util/LvcCycleCache.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace native::engine;
using native::util::LastValueCache;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

constexpr uint32_t Cells = 16;
constexpr uint32_t Batch = 64; // cycles between two looks at the clock

struct Quote64Msg {
  NN_MSG("bench.Quote64", 1)
  double bid, ask;
  uint64_t rest[6]; // timestamps, status...
};
NN_REGISTER_MSG(Quote64Msg)

struct Quote256Msg {
  NN_MSG("bench.Quote256", 1)
  double bid, ask;
  uint64_t rest[30];
};
NN_REGISTER_MSG(Quote256Msg)

// Quotes that name two symbols, of the same sizes: the reads of another instance translate them
struct QuoteRefs64Msg {
  NN_MSG("bench.QuoteRefs64", 1)
  double bid, ask;
  SymbolIdOf<MainSymbol> instrument, hedge;
  uint64_t rest[4];
  NN_FIELDS(QuoteRefs64Msg, bid, ask, instrument, hedge, rest)
};
NN_REGISTER_MSG(QuoteRefs64Msg)

struct QuoteRefs256Msg {
  NN_MSG("bench.QuoteRefs256", 1)
  double bid, ask;
  SymbolIdOf<MainSymbol> instrument, hedge;
  uint64_t rest[28];
  NN_FIELDS(QuoteRefs256Msg, bid, ask, instrument, hedge, rest)
};
NN_REGISTER_MSG(QuoteRefs256Msg)

// Version 2 of the quotes, which only the instance of the older cases knows: upgrade() sets their new field
struct Quote64V2Msg {
  NN_MSG("bench.Quote64", 2)
  double bid, ask;
  uint64_t rest[6];
  uint64_t venue;
  void upgrade(uint32_t) { venue = 1; }
};

struct Quote256V2Msg {
  NN_MSG("bench.Quote256", 2)
  double bid, ask;
  uint64_t rest[30];
  uint64_t venue;
  void upgrade(uint32_t) { venue = 1; }
};

/// Publishes the quotes in the instance md, from the thread that calls publish()
class QuoteFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _q64 = registerMsg<Quote64Msg, MainSymbol>("Q64");
    _q256 = registerMsg<Quote256Msg, MainSymbol>("Q256");
    _qr64 = registerMsg<QuoteRefs64Msg, MainSymbol>("QR64");
    _qr256 = registerMsg<QuoteRefs256Msg, MainSymbol>("QR256");
  }
  template <typename Q> void publish(SymbolId symbol, const Q &quote) {
    if constexpr (requires { quote.instrument; }) {
      (sizeof(Q) == 64 ? _qr64 : _qr256).publish(symbol, quote);
    } else {
      (sizeof(Q) == 64 ? _q64 : _q256).publish(symbol, quote);
    }
  }

private:
  Publisher _q64, _q256, _qr64, _qr256;
};
NN_REGISTER_NODE(QuoteFeedNode)

/// Reads the LVC node prices of its engine: one subscriber to read directly, one for a cycle cache, of each size
class QuoteReaderNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    direct64 = engine().addLvcSubscriber<MainSymbol>(this, "Q64");
    direct256 = engine().addLvcSubscriber<MainSymbol>(this, "Q256");
    cycle64 = engine().addLvcSubscriber<MainSymbol>(this, "Q64");
    cycle256 = engine().addLvcSubscriber<MainSymbol>(this, "Q256");
  }
  LvcSubscriber direct64, direct256, cycle64, cycle256;
};
NN_REGISTER_NODE(QuoteReaderNode)

/// The same, of the quotes that name symbols
class RefsReaderNode : public QuoteReaderNode {
public:
  using QuoteReaderNode::QuoteReaderNode;
  void init() override {
    direct64 = engine().addLvcSubscriber<MainSymbol>(this, "QR64");
    direct256 = engine().addLvcSubscriber<MainSymbol>(this, "QR256");
    cycle64 = engine().addLvcSubscriber<MainSymbol>(this, "QR64");
    cycle256 = engine().addLvcSubscriber<MainSymbol>(this, "QR256");
  }
};
NN_REGISTER_NODE(RefsReaderNode)

/// The registry of the instance that knows the version 2 of the quotes
Registry &newerRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<Quote64Msg>();
    r.addMessage<Quote256Msg>();
    r.addMessage<Quote64V2Msg>();
    r.addMessage<Quote256V2Msg>();
    r.addNode("QuoteReaderNode", nodeFactory<QuoteReaderNode>());
    return r;
  }();
  return registry;
}

enum class Source { Util, Local, Remote, Older, Refs };

struct Case {
  Source source;
  uint32_t size;
  uint32_t reads; // of each symbol in a cycle
  bool busy;
  bool cycle; // else direct
};

std::string nameOf(const Case &test) {
  static const char *sources[] = {"util", "local", "remote", "older", "refs"};
  return std::string(sources[int(test.source)]) + (test.busy ? " busy " : " idle ") + (test.cycle ? "cycle" : "direct");
}

struct Result {
  double nsPerCycle = 0, nsPerRead = 0;
};

uint64_t sink = 0; // what the reads kept, so that no read is optimized away

double midOf(const void *quote) {
  double sides[2];
  std::memcpy(sides, quote, sizeof(sides));
  return (sides[0] + sides[1]) / 2;
}

uint64_t bitsOf(double value) {
  uint64_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

/// What a case reads: of one size, from one source
struct Readers {
  LastValueCache::Publisher *utilOut = nullptr; // util
  LastValueCache::Subscriber *utilDirect = nullptr;
  native::util::LvcCycleCache *utilCycle = nullptr;
  LvcSubscriber *direct = nullptr; // local or remote
  LvcCycleCache *cycle = nullptr;
};

/// Publishes Q, reads R: Q, or its version 2 for the older cases
template <typename Q, typename R>
Result run(const Case &test, Readers &readers, QuoteFeedNode &feed, int64_t duration) {
  const auto publish = [&](uint32_t symbol, const Q &quote) {
    if (test.source == Source::Util) {
      readers.utilOut->publish(symbol, quote);
    } else {
      feed.publish(SymbolId(symbol), quote);
    }
  };
  // The quotes that name symbols name two of the table, which the reads translate
  const auto name = [](Q &quote, uint32_t symbol) {
    if constexpr (requires { quote.instrument; }) {
      quote.instrument = SymbolId(symbol);
      quote.hedge = SymbolId(symbol + 1 == Cells ? 0 : symbol + 1);
    }
  };
  Q value{};
  for (uint32_t symbol = 0; symbol < Cells; ++symbol) {
    value.bid = symbol;
    value.ask = symbol + 1;
    name(value, symbol);
    publish(symbol, value);
  }
  // On a line of their own: the writer loads stop after each publish, and the reader writes next to it otherwise
  struct alignas(native::util::CacheLineSize) Flags {
    std::atomic<bool> stop{false}, started{false};
  } flags;
  std::thread writer;
  if (test.busy) {
    writer = std::thread([&] {
      Q quote{};
      flags.started.store(true, std::memory_order_release);
      uint32_t symbol = 0;
      for (uint64_t n = 0; !flags.stop.load(std::memory_order_relaxed); ++n) {
        quote.bid = double(n);
        quote.ask = double(n + 1);
        name(quote, symbol);
        publish(symbol, quote);
        symbol = symbol + 1 == Cells ? 0 : symbol + 1;
      }
    });
    while (!flags.started.load(std::memory_order_acquire)) {
    }
  }
  R buffer{};
  uint64_t cycles = 0, kept = 0;
  const int64_t start = now(), end = start + duration;
  int64_t at = start;
  while (at < end) {
    for (uint32_t c = 0; c < Batch; ++c) {
      if (test.source == Source::Util && test.cycle) {
        auto cycle = readers.utilCycle->begin();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t symbol = 0; symbol < Cells; ++symbol) {
            kept ^= bitsOf(midOf(cycle.get(symbol).data));
          }
        }
      } else if (test.source == Source::Util) {
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t symbol = 0; symbol < Cells; ++symbol) {
            readers.utilDirect->read(symbol, &buffer, sizeof(R));
            kept ^= bitsOf(midOf(&buffer));
          }
        }
      } else if (test.cycle) {
        auto cycle = readers.cycle->begin();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (SymbolId symbol = 0; symbol < Cells; ++symbol) {
            const R &quote = cycle.template get<R>(symbol);
            kept ^= bitsOf((quote.bid + quote.ask) / 2);
          }
        }
      } else {
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (SymbolId symbol = 0; symbol < Cells; ++symbol) {
            readers.direct->get(symbol, buffer);
            kept ^= bitsOf((buffer.bid + buffer.ask) / 2);
          }
        }
      }
    }
    cycles += Batch;
    at = now();
  }
  flags.stop.store(true, std::memory_order_relaxed);
  if (writer.joinable()) {
    writer.join();
  }
  sink ^= kept;
  Result result;
  result.nsPerCycle = double(at - start) / double(cycles);
  result.nsPerRead = result.nsPerCycle / double(Cells * test.reads);
  return result;
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

std::string shmDir() {
  std::random_device random;
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / ("nnlvcbench-" + std::to_string(random() % 1000000000));
  std::filesystem::create_directory(path);
  return path.generic_string();
}

void addSymbols(Engine &engine) {
  SymbolTable<MainSymbol> table = engine.getSymbolTable<MainSymbol>();
  for (uint32_t i = 0; i < Cells; ++i) {
    table.getIndex(MainSymbol::of(("S" + std::to_string(i)).c_str()));
  }
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const int64_t duration = (argc > 2 ? std::atoll(argv[2]) : 200) * 1000000;
  const std::string filter = argc > 3 ? argv[3] : "";
  native::log::Options log;
  log.level = native::log::Level::Warning;
  native::log::setup(log);

  // The instance md: the feed, the LVC node in shared memory and a local reader
  const std::string dir = shmDir();
  Engine md;
  md.setInstance("md");
  md.configure(parseYaml(R"(
shm: { dir: )" + dir + R"( }
symbols: [{ type: main, capacity: 16 }]
nodes:
  - { name: feed, type: QuoteFeedNode }
  - { name: reader, type: QuoteReaderNode }
  - { name: prices, type: LVC, params: { symbols: main, messages: [Q64, Q256, QR64, QR256], shm: true } }
)",
                         "md.yaml"));
  addSymbols(md);
  md.start();
  // Another instance that reads the cells of md
  Engine remote;
  remote.configure(parseYaml(R"(
symbols: [{ type: main, capacity: 16 }]
nodes:
  - { name: reader, type: QuoteReaderNode }
  - { name: prices, type: LVC, params: { symbols: main, from: { instance: md, node: prices, dir: )" +
                                 dir + R"( } } }
)",
                             "remote.yaml"));
  addSymbols(remote);
  remote.start();
  // Another one that knows the version 2 of the quotes
  Engine older(newerRegistry());
  older.configure(parseYaml(R"(
symbols: [{ type: main, capacity: 16 }]
nodes:
  - { name: reader, type: QuoteReaderNode }
  - { name: prices, type: LVC, params: { symbols: main, from: { instance: md, node: prices, dir: )" +
                                dir + R"( } } }
)",
                            "older.yaml"));
  addSymbols(older);
  older.start();
  // Another one that reads the quotes that name symbols
  Engine refs;
  refs.configure(parseYaml(R"(
symbols: [{ type: main, capacity: 16 }]
nodes:
  - { name: reader, type: RefsReaderNode }
  - { name: prices, type: LVC, params: { symbols: main, from: { instance: md, node: prices, dir: )" +
                               dir + R"( } } }
)",
                           "refs.yaml"));
  addSymbols(refs);
  refs.start();

  auto &feed = *dynamic_cast<QuoteFeedNode *>(md.findNode("feed"));
  QuoteReaderNode *nodes[] = {dynamic_cast<QuoteReaderNode *>(md.findNode("reader")),
                              dynamic_cast<QuoteReaderNode *>(remote.findNode("reader")),
                              dynamic_cast<QuoteReaderNode *>(older.findNode("reader")),
                              dynamic_cast<QuoteReaderNode *>(refs.findNode("reader"))};
  LvcCycleCache cycles[4][2] = {
      {LvcCycleCache(std::move(nodes[0]->cycle64)), LvcCycleCache(std::move(nodes[0]->cycle256))},
      {LvcCycleCache(std::move(nodes[1]->cycle64)), LvcCycleCache(std::move(nodes[1]->cycle256))},
      {LvcCycleCache(std::move(nodes[2]->cycle64)), LvcCycleCache(std::move(nodes[2]->cycle256))},
      {LvcCycleCache(std::move(nodes[3]->cycle64)), LvcCycleCache(std::move(nodes[3]->cycle256))}};
  LastValueCache cache64("bench64", Cells, 64), cache256("bench256", Cells, 256);
  LastValueCache::Publisher utilOut[2] = {cache64.addPublisher("w"), cache256.addPublisher("w")};
  LastValueCache::Subscriber utilDirect[2] = {cache64.addSubscriber("direct"), cache256.addSubscriber("direct")};
  native::util::LvcCycleCache utilCycles[2] = {native::util::LvcCycleCache(cache64.addSubscriber("cycle")),
                                               native::util::LvcCycleCache(cache256.addSubscriber("cycle"))};
  cache64.start();
  cache256.start();

  std::vector<Case> cases;
  for (const uint32_t size : {64u, 256u}) {
    for (const bool busy : {false, true}) {
      for (const uint32_t reads : {1u, 4u}) {
        for (const Source source : {Source::Util, Source::Local, Source::Remote, Source::Older, Source::Refs}) {
          for (const bool cycle : {false, true}) {
            const Case test{source, size, reads, busy, cycle};
            if (nameOf(test).find(filter) != std::string::npos) {
              cases.push_back(test);
            }
          }
        }
      }
    }
  }
  std::vector<std::vector<Result>> results(cases.size());
  std::printf("cells of the LVC node: %u and %u bytes, %u and %u in version 2\n", nodes[0]->direct64.valueSize(),
              nodes[0]->direct256.valueSize(), nodes[2]->direct64.valueSize(), nodes[2]->direct256.valueSize());
  std::printf("round\tbytes\treads\tcase\tns/cycle\tns/read\n");
  for (int round = 1; round <= rounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      const Case &test = cases[i];
      const int big = test.size == 256 ? 1 : 0;
      Readers readers;
      readers.utilOut = &utilOut[big];
      readers.utilDirect = &utilDirect[big];
      readers.utilCycle = &utilCycles[big];
      if (test.source != Source::Util) {
        const int at = test.source == Source::Refs     ? 3
                       : test.source == Source::Older  ? 2
                       : test.source == Source::Remote ? 1
                                                       : 0;
        readers.direct = big ? &nodes[at]->direct256 : &nodes[at]->direct64;
        readers.cycle = &cycles[at][big];
      }
      Result result;
      if (test.source == Source::Refs) {
        result = big ? run<QuoteRefs256Msg, QuoteRefs256Msg>(test, readers, feed, duration)
                     : run<QuoteRefs64Msg, QuoteRefs64Msg>(test, readers, feed, duration);
      } else if (test.source == Source::Older) {
        result = big ? run<Quote256Msg, Quote256V2Msg>(test, readers, feed, duration)
                     : run<Quote64Msg, Quote64V2Msg>(test, readers, feed, duration);
      } else {
        result = big ? run<Quote256Msg, Quote256Msg>(test, readers, feed, duration)
                     : run<Quote64Msg, Quote64Msg>(test, readers, feed, duration);
      }
      results[i].push_back(result);
      std::printf("%d\t%u\t%u\t%s\t%.1f\t%.2f\n", round, test.size, test.reads, nameOf(test).c_str(), result.nsPerCycle,
                  result.nsPerRead);
    }
  }
  std::printf(
      "\nmedian of %d rounds (min-max), a cycle reads each of %u symbols `reads` times\n%5s %5s %-20s %-26s %s\n",
      rounds, Cells, "bytes", "reads", "case", "ns/cycle", "ns/read");
  for (size_t i = 0; i < cases.size(); ++i) {
    const auto column = [&](double Result::*field, const char *format) {
      std::vector<double> values;
      for (const Result &result : results[i]) {
        values.push_back(result.*field);
      }
      const auto [min, max] = std::minmax_element(values.begin(), values.end());
      char text[64];
      std::snprintf(text, sizeof(text), format, median(values), *min, *max);
      return std::string(text);
    };
    const Case &test = cases[i];
    std::printf("%5u %5u %-20s %-26s %s\n", test.size, test.reads, nameOf(test).c_str(),
                column(&Result::nsPerCycle, "%.1f (%.1f-%.1f)").c_str(),
                column(&Result::nsPerRead, "%.2f (%.2f-%.2f)").c_str());
  }
  refs.stop();
  older.stop();
  remote.stop();
  md.stop();
  std::filesystem::remove_all(dir);
  return sink == 42 ? 1 : 0; // never: keeps the reads
}
