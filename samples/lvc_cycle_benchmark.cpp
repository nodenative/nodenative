// LvcCycleCache: what a cycle of a calculation costs when it reads each of its cells M times, straight from a
// LastValueCache (direct) or through an LvcCycleCache (cycle: the first read of a cell in a cycle reads the cache,
// only copying a value whose version changed, the next ones return that copy).
//   idle    nobody publishes: after the first cycle no cell changes
//   busy    another thread publishes the cells in turns all the time: most cells change between two cycles
// A cycle reads Cells cells, each M times, and keeps a word of each value read. Values of 2 copies (the default).
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: lvc_cycle_benchmark [ROUNDS] [MS per case]   (5, 200). The machine must be idle: check uptime before and
// after.

#include <native/util/LvcCycleCache.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using native::util::LastValueCache;
using native::util::LvcCycleCache;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

constexpr uint32_t Cells = 16;
constexpr uint32_t Batch = 64; // cycles between two looks at the clock

struct Case {
  uint32_t size;
  uint32_t reads; // of each cell in a cycle
  bool busy;
  bool cycle;
};

struct Result {
  double nsPerCycle = 0, nsPerRead = 0, copied = 0; // copied: of the first reads of a cell in a cycle (cycle only)
};

uint64_t sink = 0; // what the reads kept, so that no read is optimized away

Result run(const Case &test, int64_t duration) {
  LastValueCache cache("bench", Cells, test.size);
  LastValueCache::Publisher out = cache.addPublisher("w");
  LastValueCache::Subscriber in = cache.addSubscriber("r");
  LvcCycleCache prices(cache.addSubscriber("cycle"));
  cache.start();
  std::vector<uint64_t> value(test.size / 8, 1);
  for (uint32_t cell = 0; cell < Cells; ++cell) {
    out.publish(cell, value.data(), test.size);
  }
  // On a line of their own: the writer loads stop after each publish, and the reader writes next to it otherwise
  struct alignas(native::util::CacheLineSize) Flags {
    std::atomic<bool> stop{false}, started{false};
  } flags;
  auto &stop = flags.stop;
  auto &started = flags.started;
  std::thread writer;
  if (test.busy) {
    writer = std::thread([&] {
      std::vector<uint64_t> words(test.size / 8, 1);
      started.store(true, std::memory_order_release);
      for (uint64_t n = 0; !stop.load(std::memory_order_relaxed); ++n) {
        words[0] = n;
        out.publish(uint32_t(n % Cells), words.data(), test.size);
      }
    });
    while (!started.load(std::memory_order_acquire)) {
    }
  }
  std::vector<uint64_t> buffer(test.size / 8);
  uint64_t cycles = 0, kept = 0;
  const uint64_t copiesBefore = prices.copies(), unchangedBefore = prices.unchanged();
  const int64_t start = now(), end = start + duration;
  int64_t at = start;
  while (at < end) {
    for (uint32_t c = 0; c < Batch; ++c) {
      if (test.cycle) {
        auto cycle = prices.begin();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < Cells; ++cell) {
            kept ^= *static_cast<const uint64_t *>(cycle.get(cell).data);
          }
        }
      } else {
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < Cells; ++cell) {
            in.read(cell, buffer.data(), test.size);
            kept ^= buffer[0];
          }
        }
      }
    }
    cycles += Batch;
    at = now();
  }
  stop.store(true, std::memory_order_relaxed);
  if (writer.joinable()) {
    writer.join();
  }
  sink ^= kept;
  Result result;
  result.nsPerCycle = double(at - start) / double(cycles);
  result.nsPerRead = result.nsPerCycle / double(Cells * test.reads);
  const uint64_t copies = prices.copies() - copiesBefore, unchanged = prices.unchanged() - unchangedBefore;
  result.copied = copies + unchanged == 0 ? 0 : double(copies) / double(copies + unchanged);
  return result;
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

std::string nameOf(const Case &test) {
  return std::string(test.busy ? "busy" : "idle") + " " + (test.cycle ? "cycle" : "direct");
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const int64_t duration = (argc > 2 ? std::atoll(argv[2]) : 200) * 1000000;
  std::vector<Case> cases;
  for (const uint32_t size : {32u, 64u, 256u}) {
    for (const bool busy : {false, true}) {
      for (const uint32_t reads : {1u, 2u, 4u, 8u}) {
        for (const bool cycle : {false, true}) {
          cases.push_back({size, reads, busy, cycle});
        }
      }
    }
  }
  std::vector<std::vector<Result>> results(cases.size());
  std::printf("round\tbytes\treads\tcase\tns/cycle\tns/read\tcopied\n");
  for (int round = 1; round <= rounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      const Result result = run(cases[i], duration);
      results[i].push_back(result);
      std::printf("%d\t%u\t%u\t%s\t%.1f\t%.2f\t%.2f\n", round, cases[i].size, cases[i].reads, nameOf(cases[i]).c_str(),
                  result.nsPerCycle, result.nsPerRead, result.copied);
    }
  }
  std::printf(
      "\nmedian of %d rounds (min-max), a cycle reads %u cells, each `reads` times\n%5s %5s %-12s %-26s %-20s %s\n",
      rounds, Cells, "bytes", "reads", "case", "ns/cycle", "ns/read", "copied");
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
    std::printf("%5u %5u %-12s %-26s %-20s %s\n", test.size, test.reads, nameOf(test).c_str(),
                column(&Result::nsPerCycle, "%.1f (%.1f-%.1f)").c_str(),
                column(&Result::nsPerRead, "%.2f (%.2f-%.2f)").c_str(),
                test.cycle ? column(&Result::copied, "%.2f (%.2f-%.2f)").c_str() : "-");
  }
  return sink == 42 ? 1 : 0; // never: keeps the reads
}
