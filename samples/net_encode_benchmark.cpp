// The cost of a message in the code of the network nodes, without their sockets: encode() of a publisher into its
// stream, then handle() of these frames by a subscriber, per message. A message without symbol ID fields, and one with
// three: two stocks, and an option whose symbol names a stock. Both nodes are made by engines that never start: the
// benchmark calls their code itself, on one thread, and the subscriber's handlers are not called.
//
// usage: net_encode_benchmark [ROUNDS] [same]   (the median of ROUNDS, 25 by default). The subscriber's table of stocks
// has another symbol first, so that the IDs differ; with same, it starts empty, and the messages name the symbols in
// the order of their IDs at first: its tables get the publisher's IDs. The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Symbol.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace native::engine;

namespace {

struct BenchStockSym {
  NN_SYM("bench.RefStock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(BenchStockSym, h, currency, lotSize)
};
NN_REGISTER_SYM(BenchStockSym)

struct BenchOptionSym {
  NN_SYM("bench.RefOption", 1)
  MainSymbol h;
  BenchStockSym::Id underlying;
  int64_t strike;
  NN_FIELDS(BenchOptionSym, h, underlying, strike)
};
NN_REGISTER_SYM(BenchOptionSym)

/// 32 bytes, as RefMsg
struct PlainMsg {
  NN_MSG("bench.Plain", 1)
  uint64_t qty;
  uint64_t a, b, c;
  NN_FIELDS(PlainMsg, qty, a, b, c)
};
NN_REGISTER_MSG(PlainMsg)

struct RefMsg {
  NN_MSG("bench.Ref", 1)
  uint64_t qty;
  BenchStockSym::Id a, b;
  BenchOptionSym::Id c;
  NN_FIELDS(RefMsg, qty, a, b, c)
};
NN_REGISTER_MSG(RefMsg)

constexpr size_t Messages = 1000;
constexpr uint64_t Symbols = 8;

/// A TcpPublisher that encodes into a stream of its own
class EncodingPublisher : public TcpPublisherNode {
public:
  using TcpPublisherNode::TcpPublisherNode;
  /// The frames of Messages messages of a name: the nanoseconds it took
  int64_t encodeAll(uint32_t name, const std::vector<SymbolId> &symbols, const void *records, uint32_t size) {
    _stream.out.clear();
    if (!_hello) { // as the publisher's, which has a session once it starts
      const RecordInfo &info = symInfo<BenchStockSym>();
      wire::appendHello(_stream.out, 1, "bench", 0, symbolLevels(info), identityLevel(info));
      _hello = true;
    }
    const auto *bytes = static_cast<const std::byte *>(records);
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < Messages; ++i) {
      encode(_stream, name, symbols[i], bytes + i * size, size, ++_sequence);
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
  }
  const std::string &frames() const { return _stream.out; }

private:
  Stream _stream;
  bool _hello = false;
  uint64_t _sequence = 0;
};
NN_REGISTER_NODE(EncodingPublisher)

/// A UdpSubscriber that reads the frames given to it
class ReadingSubscriber : public UdpSubscriberNode {
public:
  using UdpSubscriberNode::UdpSubscriberNode;
  void names() { init(); }
  /// The frames (aligned to 8): the nanoseconds it took
  int64_t read(std::span<const std::byte> data) {
    size_t offset = 0;
    std::string error;
    const auto start = std::chrono::steady_clock::now();
    const bool ok = handle(_source, data, offset, error);
    const int64_t ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    if (!ok || offset != data.size()) {
      std::fprintf(stderr, "frames not read: %s\n", error.c_str());
      std::exit(1);
    }
    return ns;
  }

private:
  Source _source;
};
NN_REGISTER_NODE(ReadingSubscriber)

double median(std::vector<int64_t> values) {
  std::sort(values.begin(), values.end());
  return double(values[values.size() / 2]) / Messages;
}

const char *Tables = "symbols:\n  - {type: bench.RefStock, capacity: 64}\n  - {type: bench.RefOption, capacity: 64}\n"
                     "threads:\n  - {name: io}\n";

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 25;
  const bool same = argc > 2 && std::strcmp(argv[2], "same") == 0;
  Engine out;
  out.configure(parseYaml(std::string(Tables) +
                              "nodes:\n  - {name: node, type: EncodingPublisher, thread: io, params: {listen: "
                              "\"127.0.0.1:0\", messages: [Plain, Ref], symbols: bench.RefStock}}\n",
                          "out.yaml"));
  auto &publisher = *dynamic_cast<EncodingPublisher *>(out.findNode("node"));
  out.registerMsg<PlainMsg, BenchStockSym>(publisher, "Plain"); // carried as name 0
  out.registerMsg<RefMsg, BenchStockSym>(publisher, "Ref");     // name 1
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
  std::vector<SymbolId> symbols(Messages);
  std::vector<PlainMsg> plain(Messages);
  std::vector<RefMsg> refs(Messages);
  for (size_t i = 0; i < Messages; ++i) {
    symbols[i] = stockIds[i % Symbols];
    plain[i] = {.qty = i, .a = i, .b = i, .c = i};
    refs[i] = {.qty = i,
               .a = BenchStockSym::Id(stockIds[(i + 1) % Symbols]),
               .b = BenchStockSym::Id(stockIds[(i + 2) % Symbols]),
               .c = BenchOptionSym::Id(optionIds[(same ? i : i + 3) % Symbols])};
  }

  Engine in;
  in.configure(parseYaml(std::string(Tables) +
                             "nodes:\n  - {name: node, type: ReadingSubscriber, thread: io, params: {address: "
                             "\"127.0.0.1:0\", messages: {Plain: bench.Plain, Ref: bench.Ref}, symbols: "
                             "bench.RefStock}}\n",
                         "in.yaml"));
  auto &subscriber = *dynamic_cast<ReadingSubscriber *>(in.findNode("node"));
  subscriber.names();
  if (!same) {
    in.getSymbolTable<BenchStockSym>().getIndex(BenchStockSym{.h = MainSymbol::of("OTHER")}); // other IDs
  }

  std::printf("%-8s %16s %16s\n", "message", "encode (ns)", "handle (ns)");
  struct Run {
    const char *label;
    uint32_t name;
    const void *records;
    uint32_t size;
    std::vector<int64_t> encoded, read;
  };
  Run runs[] = {{"plain", 0, plain.data(), sizeof(PlainMsg), {}, {}}, {"refs", 1, refs.data(), sizeof(RefMsg), {}, {}}};
  std::vector<uint64_t> aligned;
  for (int round = 0; round <= rounds; ++round) {
    for (Run &run : runs) { // in turns
      const int64_t ns = publisher.encodeAll(run.name, symbols, run.records, run.size);
      const std::string &frames = publisher.frames();
      aligned.resize(frames.size() / 8);
      std::memcpy(aligned.data(), frames.data(), frames.size());
      const int64_t readNs = subscriber.read({reinterpret_cast<const std::byte *>(aligned.data()), frames.size()});
      if (round > 0) { // the first sends the Names and the symbols
        run.encoded.push_back(ns);
        run.read.push_back(readNs);
      }
    }
  }
  for (const Run &run : runs) {
    std::printf("%-8s %16.1f %16.1f\n", run.label, median(run.encoded), median(run.read));
  }
  if (subscriber.dropped() != 0 || subscriber.received() != uint64_t(rounds + 1) * Messages * 2) {
    std::fprintf(stderr, "received %llu, dropped %llu\n", static_cast<unsigned long long>(subscriber.received()),
                 static_cast<unsigned long long>(subscriber.dropped()));
    return 1;
  }
  return 0;
}
