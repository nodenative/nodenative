// Push against pull, for a calculation that runs in cycles and uses the mid price of quotes of 64 bytes:
//   pull    a LastValueCache of the quotes, read through an LvcCycleTransform that keeps their mids: each cycle reads
//           the cells it is asked for (a load of each cell's state, and a copy of the quotes that changed)
//   push    a Disruptor of the quotes (the cell in the type of the frame), drained at the start of each cycle into an
//           LvcLocal of mids: each cycle handles the quotes that arrived, then reads local memory
// A cycle reads each of 16 or 4096 cells 1 or 4 times. The writer, on another thread, publishes the cells in turns:
//   idle    not at all
//   sparse  one quote every microsecond
//   busy    all the time. A Disruptor's writer waits for room in the ring (it doesn't lose quotes), a LastValueCache's
//           never waits: the publishes per second are printed too.
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: lvc_local_benchmark [ROUNDS] [MS per case]   (5, 200). The machine must be idle: check uptime before and
// after.

#include <native/util/Disruptor.hpp>
#include <native/util/LvcCycleCache.hpp>
#include <native/util/LvcLocal.hpp>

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

using namespace native::util;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

constexpr uint32_t Batch = 16;         // cycles between two looks at the clock
constexpr uint32_t RingSlots = 1024;   // of the Disruptor
constexpr int64_t SparsePeriod = 1000; // ns between two quotes of the sparse writer

struct Quote {
  double bid, ask;
  uint64_t rest[6]; // timestamps, status...
};
static_assert(sizeof(Quote) == 64);

double midOf(const Quote &quote) { return (quote.bid + quote.ask) / 2; }

enum class Writer { Idle, Sparse, Busy };
enum class Method { Pull, Push };

struct Case {
  uint32_t cells, reads;
  Writer writer;
  Method method;
};

std::string nameOf(const Case &test) {
  static const char *writers[] = {"idle", "sparse", "busy"};
  return std::string(writers[int(test.writer)]) + (test.method == Method::Pull ? " pull" : " push");
}

struct Result {
  double nsPerCycle = 0, nsPerRead = 0, mpubPerSecond = 0, perCycle = 0; // perCycle: quotes handled (push)
};

uint64_t sink = 0; // what the reads kept, so that no read is optimized away

uint64_t bitsOf(double value) {
  uint64_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// The writer's loop: publish(cell, quote) returns false when it should stop (a Disruptor's writer, waiting for room)
template <typename Publish> uint64_t writeLoop(const Case &test, std::atomic<bool> &stop, Publish publish) {
  Quote quote{};
  uint64_t n = 0;
  int64_t next = now();
  while (!stop.load(std::memory_order_relaxed)) {
    quote.bid = double(n);
    quote.ask = double(n + 1);
    if (!publish(uint32_t(n % test.cells), quote)) {
      break;
    }
    ++n;
    if (test.writer == Writer::Sparse) {
      next += SparsePeriod;
      while (now() < next && !stop.load(std::memory_order_relaxed)) {
        cpuRelax();
      }
    }
  }
  return n;
}

Result run(const Case &test, int64_t duration) {
  LastValueCache cache("quotes", test.cells, sizeof(Quote));
  LastValueCache::Publisher lvcOut = cache.addPublisher("w");
  auto mids = lvcCycleTransform<Quote>(cache.addSubscriber("pull"), [](const Quote &quote) { return midOf(quote); });
  cache.start();
  Disruptor ring("quotes", RingSlots, sizeof(Quote));
  Disruptor::Publisher ringOut = ring.addPublisher("w");
  Disruptor::Subscriber ringIn = ring.addSubscriber("push");
  ring.start();
  LvcLocal<double> local(test.cells);

  // On a line of their own: the writer loads stop in its loop
  struct alignas(CacheLineSize) Flags {
    std::atomic<bool> stop{false}, started{false};
  } flags;
  uint64_t handled = 0;
  const auto drain = [&] {
    return ringIn.poll([&](const Frame &frame) {
      Quote quote;
      std::memcpy(&quote, frame.data, sizeof(quote));
      local.set(frame.type, midOf(quote));
      ++handled;
    });
  };
  // Every cell once, before the clock
  for (uint32_t cell = 0; cell < test.cells; ++cell) {
    const Quote quote{double(cell), double(cell + 1), {}};
    if (test.method == Method::Pull) {
      lvcOut.publish(cell, quote);
    } else {
      ringOut.publish(cell, quote);
      if (cell % (RingSlots / 2) == RingSlots / 2 - 1) {
        drain();
      }
    }
  }
  drain();
  handled = 0;

  std::thread writer;
  std::atomic<uint64_t> writes{0};
  std::atomic<int64_t> writeTime{0};
  if (test.writer != Writer::Idle) {
    writer = std::thread([&] {
      flags.started.store(true, std::memory_order_release);
      const int64_t start = now();
      uint64_t n;
      if (test.method == Method::Pull) {
        n = writeLoop(test, flags.stop, [&](uint32_t cell, const Quote &quote) {
          lvcOut.publish(cell, quote);
          return true;
        });
      } else {
        n = writeLoop(test, flags.stop, [&](uint32_t cell, const Quote &quote) {
          while (!ringOut.tryPublish(cell, quote)) {
            if (flags.stop.load(std::memory_order_relaxed)) {
              return false;
            }
            cpuRelax();
          }
          return true;
        });
      }
      writeTime.store(now() - start, std::memory_order_relaxed);
      writes.store(n, std::memory_order_relaxed);
    });
    while (!flags.started.load(std::memory_order_acquire)) {
    }
  }

  uint64_t cycles = 0, kept = 0;
  const int64_t start = now(), end = start + duration;
  int64_t at = start;
  while (at < end) {
    for (uint32_t c = 0; c < Batch; ++c) {
      if (test.method == Method::Pull) {
        auto cycle = mids.begin();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < test.cells; ++cell) {
            kept ^= bitsOf(cycle.get(cell));
          }
        }
      } else {
        drain();
        for (uint32_t m = 0; m < test.reads; ++m) {
          for (uint32_t cell = 0; cell < test.cells; ++cell) {
            kept ^= bitsOf(local.get(cell));
          }
        }
      }
    }
    cycles += Batch;
    at = now();
  }
  flags.stop.store(true, std::memory_order_relaxed);
  Result result;
  if (writer.joinable()) {
    writer.join();
    result.mpubPerSecond = double(writes.load()) * 1000.0 / double(std::max<int64_t>(writeTime.load(), 1));
  }
  sink ^= kept;
  result.nsPerCycle = double(at - start) / double(cycles);
  result.nsPerRead = result.nsPerCycle / double(test.cells * test.reads);
  result.perCycle = double(handled) / double(cycles);
  return result;
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const int64_t duration = (argc > 2 ? std::atoll(argv[2]) : 200) * 1000000;
  std::vector<Case> cases;
  for (const uint32_t cells : {16u, 4096u}) {
    for (const Writer writer : {Writer::Idle, Writer::Sparse, Writer::Busy}) {
      for (const uint32_t reads : {1u, 4u}) {
        for (const Method method : {Method::Pull, Method::Push}) {
          cases.push_back({cells, reads, writer, method});
        }
      }
    }
  }
  std::vector<std::vector<Result>> results(cases.size());
  std::printf("round\tcells\treads\tcase\tns/cycle\tns/read\tMpub/s\tquotes/cycle\n");
  for (int round = 1; round <= rounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      const Result result = run(cases[i], duration);
      results[i].push_back(result);
      std::printf("%d\t%u\t%u\t%s\t%.1f\t%.2f\t%.2f\t%.2f\n", round, cases[i].cells, cases[i].reads,
                  nameOf(cases[i]).c_str(), result.nsPerCycle, result.nsPerRead, result.mpubPerSecond, result.perCycle);
    }
  }
  std::printf(
      "\nmedian of %d rounds (min-max), a cycle reads each cell `reads` times\n%5s %5s %-12s %-28s %-20s %-20s %s\n",
      rounds, "cells", "reads", "case", "ns/cycle", "ns/read", "Mpub/s", "quotes/cycle");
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
    std::printf("%5u %5u %-12s %-28s %-20s %-20s %s\n", test.cells, test.reads, nameOf(test).c_str(),
                column(&Result::nsPerCycle, "%.1f (%.1f-%.1f)").c_str(),
                column(&Result::nsPerRead, "%.2f (%.2f-%.2f)").c_str(),
                test.writer != Writer::Idle ? column(&Result::mpubPerSecond, "%.1f (%.1f-%.1f)").c_str() : "-",
                test.method == Method::Push ? column(&Result::perCycle, "%.1f (%.1f-%.1f)").c_str() : "-");
  }
  return sink == 42 ? 1 : 0; // never: keeps the reads
}
