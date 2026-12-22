// The cost of a UDP announcement with many symbols: every announce interval (1s by default) a UdpPublisher sends its
// Hello, Names and the Symbol frame of every symbol it sent so far, for the subscribers that started later or lost a
// datagram. Measures, for 1k, 10k and 100k symbols of the main table:
//   - the publisher: announce(), the frames encoded into its stream (on its I/O thread)
//   - the subscriber: handle() of these frames, the symbols already known (on its thread, between messages)
// Both nodes are made by an engine that never starts: the benchmark calls their code itself, on one thread.
//
// usage: announce_benchmark [ROUNDS]   (the median of ROUNDS, 50 by default). The machine must be idle: check uptime.

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/NetNodes.hpp>
#include <native/engine/Symbol.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace native::engine;

namespace {

/// A UdpPublisher whose stream has sent every symbol of the table
class AnnouncingPublisher : public UdpPublisherNode {
public:
  using UdpPublisherNode::UdpPublisherNode;
  void sendAll(uint64_t count) {
    _stream.symbols.assign(count, 0);
    for (uint64_t symbol = 0; symbol < count; ++symbol) {
      encodeSymbol(_stream, symbol);
      _stream.symbolList.push_back(symbol);
    }
  }
  /// One announcement: its frames, and the nanoseconds it took
  const std::string &announceOnce(int64_t &ns) {
    _stream.out.clear();
    const auto start = std::chrono::steady_clock::now();
    announce(_stream, 0);
    ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
    return _stream.out;
  }

private:
  Stream _stream;
};
NN_REGISTER_NODE(AnnouncingPublisher)

/// A UdpSubscriber that reads the frames given to it
class AnnounceReader : public UdpSubscriberNode {
public:
  using UdpSubscriberNode::UdpSubscriberNode;
  /// The frames of data (aligned to 8): the nanoseconds it took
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
NN_REGISTER_NODE(AnnounceReader)

int64_t median(std::vector<int64_t> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

std::string config(const char *type, const char *messages, uint64_t symbols) {
  return "symbols:\n  - {type: main, capacity: " + std::to_string(symbols * 2) +
         "}\nthreads:\n  - {name: io}\nnodes:\n  - {name: node, type: " + type +
         ", thread: io, params: {address: \"127.0.0.1:0\", messages: " + messages + ", symbols: main}}\n";
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 50;
  std::printf("%-8s %14s %18s %18s\n", "symbols", "bytes", "publisher (us)", "subscriber (us)");
  for (const uint64_t count : {uint64_t(1000), uint64_t(10000), uint64_t(100000)}) {
    Engine out;
    out.configure(parseYaml(config("AnnouncingPublisher", "[Ticks]", count), "out.yaml"));
    auto table = out.getSymbolTable<MainSymbol>();
    for (uint64_t i = 0; i < count; ++i) {
      table.getIndex(MainSymbol::of("SYM" + std::to_string(i)));
    }
    auto &publisher = *dynamic_cast<AnnouncingPublisher *>(out.findNode("node"));
    publisher.sendAll(count);

    Engine in;
    in.configure(parseYaml(config("AnnounceReader", "{}", count), "in.yaml"));
    auto &reader = *dynamic_cast<AnnounceReader *>(in.findNode("node"));

    std::vector<int64_t> announced, read;
    std::vector<uint64_t> aligned;
    size_t bytes = 0;
    for (int round = 0; round <= rounds; ++round) {
      int64_t ns;
      const std::string &frames = publisher.announceOnce(ns);
      bytes = frames.size();
      aligned.resize(frames.size() / 8);
      std::memcpy(aligned.data(), frames.data(), frames.size());
      const int64_t readNs = reader.read({reinterpret_cast<const std::byte *>(aligned.data()), frames.size()});
      if (round > 0) { // the first adds the symbols to the subscriber's table: not what each announcement costs
        announced.push_back(ns);
        read.push_back(readNs);
      }
    }
    std::printf("%-8llu %14zu %18.1f %18.1f\n", static_cast<unsigned long long>(count), bytes,
                double(median(announced)) / 1000, double(median(read)) / 1000);
  }
  return 0;
}
