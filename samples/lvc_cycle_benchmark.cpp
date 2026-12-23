// LvcCycleCache and LvcCycleTransform: what a cycle of a calculation costs when it reads each of its cells M times,
// straight from a LastValueCache (direct) or through a cycle cache, whose first read of a cell in a cycle reads the
// cache (only copying a value whose version changed) and the next ones return that copy.
//   raw     16 cells; a read keeps a word of the value. direct, or cycle (LvcCycleCache).
//   mid     16 or 4096 cells of quotes; a read uses the mid price of the quote. direct: read the quote, compute the
//           mid; cycle: the quote from an LvcCycleCache, compute the mid; transform: the mid an LvcCycleTransform
//           computed once per new quote, which keeps the mids only.
//   idle    nobody publishes: after the first cycle no cell changes
//   busy    another thread publishes the cells in turns all the time: many cells change between two cycles
// Values of 2 copies (the default). The cases run in turns, ROUNDS times: the raw rounds are printed first, then the
// median, min and max of each case.
//
// usage: lvc_cycle_benchmark [ROUNDS] [MS per case] [FILTER]   (5, 200; FILTER: the cases whose name has it, e.g. raw)
// The machine must be idle: check uptime before and after.

#include <native/util/LvcCycleCache.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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

constexpr uint32_t Batch = 64; // cycles between two looks at the clock

enum class Method { Direct, Cycle, Transform };

struct Case {
  bool mid; // the mid cases, else raw
  uint32_t cells, size;
  uint32_t reads; // of each cell in a cycle
  bool busy;
  Method method;
};

std::string nameOf(const Case &test) {
  static const char *methods[] = {"direct", "cycle", "transform"};
  return std::string(test.mid ? "mid " : "raw ") + (test.busy ? "busy " : "idle ") + methods[int(test.method)];
}

struct Result {
  double nsPerCycle = 0, nsPerRead = 0, copied = 0; // copied: of the first reads of a cell in a cycle (cycle only)
};

uint64_t sink = 0; // what the reads kept, so that no read is optimized away

template <uint32_t Size> struct Quote {
  double bid, ask;
  uint64_t rest[Size / 8 - 2]; // timestamps, status...
};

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

template <uint32_t Size> Result run(const Case &test, int64_t duration) {
  using Q = Quote<Size>;
  LastValueCache cache("bench", test.cells, Size);
  LastValueCache::Publisher out = cache.addPublisher("w");
  LastValueCache::Subscriber in = cache.addSubscriber("r");
  LvcCycleCache quotes(cache.addSubscriber("cycle"));
  auto mids = native::util::lvcCycleTransform<Q>(cache.addSubscriber("transform"),
                                                 [](const Q &quote) { return (quote.bid + quote.ask) / 2; });
  cache.start();
  Q value{};
  for (uint32_t cell = 0; cell < test.cells; ++cell) {
    value.bid = cell;
    value.ask = cell + 1;
    out.publish(cell, value);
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
      for (uint64_t n = 0; !flags.stop.load(std::memory_order_relaxed); ++n) {
        quote.bid = double(n);
        quote.ask = double(n + 1);
        out.publish(uint32_t(n % test.cells), quote);
      }
    });
    while (!flags.started.load(std::memory_order_acquire)) {
    }
  }
  Q buffer{};
  uint64_t cycles = 0, kept = 0;
  const uint64_t copiesBefore = quotes.copies() + mids.copies(),
                 unchangedBefore = quotes.unchanged() + mids.unchanged();
  const int64_t start = now(), end = start + duration;
  int64_t at = start;
  while (at < end) {
    for (uint32_t c = 0; c < Batch; ++c) {
      if (test.method == Method::Transform) {
        auto cycle = mids.begin();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < test.cells; ++cell) {
            kept ^= bitsOf(cycle.get(cell));
          }
        }
      } else if (test.method == Method::Cycle) {
        auto cycle = quotes.begin();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < test.cells; ++cell) {
            const void *data = cycle.get(cell).data;
            kept ^= test.mid ? bitsOf(midOf(data)) : *static_cast<const uint64_t *>(data);
          }
        }
      } else {
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < test.cells; ++cell) {
            in.read(cell, &buffer, Size);
            kept ^= test.mid ? bitsOf(midOf(&buffer)) : bitsOf(buffer.bid);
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
  result.nsPerRead = result.nsPerCycle / double(test.cells * test.reads);
  const uint64_t copies = quotes.copies() + mids.copies() - copiesBefore;
  const uint64_t unchanged = quotes.unchanged() + mids.unchanged() - unchangedBefore;
  result.copied = copies + unchanged == 0 ? 0 : double(copies) / double(copies + unchanged);
  return result;
}

Result run(const Case &test, int64_t duration) {
  switch (test.size) {
  case 32:
    return run<32>(test, duration);
  case 64:
    return run<64>(test, duration);
  default:
    return run<256>(test, duration);
  }
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const int64_t duration = (argc > 2 ? std::atoll(argv[2]) : 200) * 1000000;
  const std::string filter = argc > 3 ? argv[3] : "";
  std::vector<Case> all, cases;
  for (const uint32_t size : {32u, 64u, 256u}) {
    for (const bool busy : {false, true}) {
      for (const uint32_t reads : {1u, 2u, 4u, 8u}) {
        for (const Method method : {Method::Direct, Method::Cycle}) {
          all.push_back({false, 16, size, reads, busy, method});
        }
      }
    }
  }
  for (const uint32_t cells : {16u, 4096u}) {
    for (const uint32_t size : {64u, 256u}) {
      for (const bool busy : {false, true}) {
        for (const uint32_t reads : {1u, 4u}) {
          for (const Method method : {Method::Direct, Method::Cycle, Method::Transform}) {
            all.push_back({true, cells, size, reads, busy, method});
          }
        }
      }
    }
  }
  for (const Case &test : all) {
    if (nameOf(test).find(filter) != std::string::npos) {
      cases.push_back(test);
    }
  }
  std::vector<std::vector<Result>> results(cases.size());
  std::printf("round\tcells\tbytes\treads\tcase\tns/cycle\tns/read\tcopied\n");
  for (int round = 1; round <= rounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      const Result result = run(cases[i], duration);
      results[i].push_back(result);
      std::printf("%d\t%u\t%u\t%u\t%s\t%.1f\t%.2f\t%.2f\n", round, cases[i].cells, cases[i].size, cases[i].reads,
                  nameOf(cases[i]).c_str(), result.nsPerCycle, result.nsPerRead, result.copied);
    }
  }
  std::printf(
      "\nmedian of %d rounds (min-max), a cycle reads each cell `reads` times\n%5s %5s %5s %-20s %-26s %-20s %s\n",
      rounds, "cells", "bytes", "reads", "case", "ns/cycle", "ns/read", "copied");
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
    std::printf("%5u %5u %5u %-20s %-26s %-20s %s\n", test.cells, test.size, test.reads, nameOf(test).c_str(),
                column(&Result::nsPerCycle, "%.1f (%.1f-%.1f)").c_str(),
                column(&Result::nsPerRead, "%.2f (%.2f-%.2f)").c_str(),
                test.method != Method::Direct ? column(&Result::copied, "%.2f (%.2f-%.2f)").c_str() : "-");
  }
  return sink == 42 ? 1 : 0; // never: keeps the reads
}
