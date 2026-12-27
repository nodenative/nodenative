// The cost of a message in the code of a ShmSubscriber node: the read of the other instance's ring and handle(), per
// message. A message without symbol ID fields, and one with three: two stocks, and an option whose symbol names a
// stock. The instance publishes a ring of messages, then the subscriber reads them all, on the benchmark's thread: its
// engine never starts, and its handlers are not called.
//
// usage: shm_subscriber_benchmark [ROUNDS] [same]   (the median of ROUNDS, 25 by default). The subscriber's tables have
// another symbol first, so that the IDs differ; with same, they start empty and get the instance's IDs. The machine
// must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/ShmSubscriberNode.hpp>
#include <native/engine/Symbol.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

using namespace native::engine;

namespace {

struct BenchStockSym {
  NN_SYM("bench.ShmStock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(BenchStockSym, h, currency, lotSize)
};
NN_REGISTER_SYM(BenchStockSym)

struct BenchOptionSym {
  NN_SYM("bench.ShmOption", 1)
  MainSymbol h;
  BenchStockSym::Id underlying;
  int64_t strike;
  NN_FIELDS(BenchOptionSym, h, underlying, strike)
};
NN_REGISTER_SYM(BenchOptionSym)

/// 32 bytes, as RefMsg
struct PlainMsg {
  NN_MSG("bench.ShmPlain", 1)
  uint64_t qty;
  uint64_t a, b, c;
  NN_FIELDS(PlainMsg, qty, a, b, c)
};
NN_REGISTER_MSG(PlainMsg)

struct RefMsg {
  NN_MSG("bench.ShmRef", 1)
  uint64_t qty;
  BenchStockSym::Id a, b;
  BenchOptionSym::Id c;
  NN_FIELDS(RefMsg, qty, a, b, c)
};
NN_REGISTER_MSG(RefMsg)

constexpr size_t Messages = 1024; // the ring's capacity
constexpr uint64_t Symbols = 8;

/// Publishes in the instance, from the benchmark's thread
class BenchFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    plain = registerMsg<PlainMsg, BenchStockSym>("Plain");
    refs = registerMsg<RefMsg, BenchStockSym>("Ref");
  }
  Publisher plain, refs;
};
NN_REGISTER_NODE(BenchFeedNode)

/// A ShmSubscriber that reads the ring when told
class ReadingShmSubscriber : public ShmSubscriberNode {
public:
  using ShmSubscriberNode::ShmSubscriberNode;
  void attachNow() { init(); }
  /// All the messages in the ring: the nanoseconds it took
  int64_t readAll() {
    const auto start = std::chrono::steady_clock::now();
    while (step()) {
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
  }
};
NN_REGISTER_NODE(ReadingShmSubscriber)

double median(std::vector<int64_t> values) {
  std::sort(values.begin(), values.end());
  return double(values[values.size() / 2]) / Messages;
}

const char *Tables = "symbols:\n  - {type: bench.ShmStock, capacity: 64}\n  - {type: bench.ShmOption, capacity: 64}\n";

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 25;
  const bool same = argc > 2 && std::strcmp(argv[2], "same") == 0;
  const std::filesystem::path dir = std::filesystem::temp_directory_path() / ("nnshmbench-" + std::to_string(getpid()));
  std::filesystem::create_directories(dir);
  int status = 0;
  {
    Engine out;
    out.setInstance("bench");
    out.configure(parseYaml("shm: {dir: \"" + dir.generic_string() + "\"}\n" + Tables +
                                "nodes:\n  - {name: feed, type: BenchFeedNode}\n  - {name: bus, type: Disruptor, "
                                "params: {capacity: " +
                                std::to_string(Messages) + ", messages: [Plain, Ref], shm: true}}\n",
                            "out.yaml"));
    auto stocks = out.getSymbolTable<BenchStockSym>();
    auto options = out.getSymbolTable<BenchOptionSym>();
    std::vector<SymbolId> stockIds, optionIds;
    for (uint64_t i = 0; i < Symbols; ++i) {
      const std::string name = "S" + std::to_string(i);
      stockIds.push_back(stocks.getIndex(BenchStockSym{.h = MainSymbol::of(name.c_str()), .currency = 840}));
      optionIds.push_back(options.getIndex(BenchOptionSym{.h = MainSymbol::of((name + " C100").c_str()),
                                                          .underlying = BenchStockSym::Id(stockIds.back()),
                                                          .strike = 100}));
    }
    out.start();
    auto &feed = *dynamic_cast<BenchFeedNode *>(out.findNode("feed"));
    std::vector<SymbolId> symbols(Messages);
    std::vector<PlainMsg> plain(Messages);
    std::vector<RefMsg> refs(Messages);
    for (size_t i = 0; i < Messages; ++i) {
      symbols[i] = stockIds[i % Symbols];
      plain[i] = {.qty = i, .a = i, .b = i, .c = i};
      refs[i] = {.qty = i,
                 .a = BenchStockSym::Id(stockIds[(i + 1) % Symbols]),
                 .b = BenchStockSym::Id(stockIds[(i + 2) % Symbols]),
                 .c = BenchOptionSym::Id(optionIds[(i + 3) % Symbols])};
    }

    Engine in;
    in.configure(parseYaml(std::string(Tables) +
                               "nodes:\n  - {name: node, type: ReadingShmSubscriber, thread: in, params: "
                               "{instance: bench, disruptor: bus, symbols: bench.ShmStock, dir: \"" +
                               dir.generic_string() + "\"}}\n",
                           "in.yaml"));
    if (!same) {
      in.getSymbolTable<BenchStockSym>().getIndex(BenchStockSym{.h = MainSymbol::of("OTHER")}); // other IDs
      in.getSymbolTable<BenchOptionSym>().getIndex(BenchOptionSym{.h = MainSymbol::of("OTHER")});
    }
    auto &subscriber = *dynamic_cast<ReadingShmSubscriber *>(in.findNode("node"));
    subscriber.attachNow();

    std::printf("%-8s %16s\n", "message", "read (ns)");
    struct Run {
      const char *label;
      Publisher *publisher;
      const void *records;
      uint32_t size;
      std::vector<int64_t> read;
    };
    Run runs[] = {{"plain", &feed.plain, plain.data(), sizeof(PlainMsg), {}},
                  {"refs", &feed.refs, refs.data(), sizeof(RefMsg), {}}};
    for (int round = 0; round <= rounds; ++round) {
      for (Run &run : runs) { // in turns
        const auto *bytes = static_cast<const std::byte *>(run.records);
        for (size_t i = 0; i < Messages; ++i) {
          run.publisher->publish(symbols[i], bytes + i * run.size);
        }
        const int64_t ns = subscriber.readAll();
        if (round > 0) { // the first adds the symbols
          run.read.push_back(ns);
        }
      }
    }
    for (const Run &run : runs) {
      std::printf("%-8s %16.1f\n", run.label, median(run.read));
    }
    if (subscriber.dropped() != 0 || subscriber.lost() != 0 ||
        subscriber.received() != uint64_t(rounds + 1) * Messages * 2) {
      std::fprintf(
          stderr, "received %llu, dropped %llu, lost %llu\n", static_cast<unsigned long long>(subscriber.received()),
          static_cast<unsigned long long>(subscriber.dropped()), static_cast<unsigned long long>(subscriber.lost()));
      status = 1;
    }
  }
  std::filesystem::remove_all(dir);
  return status;
}
