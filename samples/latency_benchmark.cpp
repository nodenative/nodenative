// The cost of measuring latencies on the hot path: a read of the clocks, and util::LatencyReporter::record(), alone
// and while another thread collects every millisecond (its loads take the cache lines of the histogram away).
//
// usage: latency_benchmark [ROUNDS]
// Each row is the median of ROUNDS (default 5) runs of 10 million operations. The machine must be idle: check uptime.

#include <native/util/CpuTicks.hpp>
#include <native/util/LatencyReporter.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

using namespace native::util;

namespace {

constexpr uint64_t Operations = 10'000'000;

double nanosPerOperation(auto &&body) {
  const auto start = std::chrono::steady_clock::now();
  body();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  return double(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) / double(Operations);
}

double median(std::vector<double> values) {
  std::ranges::sort(values);
  return values[values.size() / 2];
}

/// Latencies from 100 ticks to 1 million, about log-normal, so that record() touches many buckets
std::vector<uint64_t> latencies() {
  std::vector<uint64_t> values(4096);
  uint64_t state = 88172645463325252ull;
  for (uint64_t &value : values) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    value = uint64_t(100) << (state % 14);
    value += state % value;
  }
  return values;
}

template <typename Clock> double clockRead(Clock clock) {
  uint64_t sink = 0;
  const double ns = nanosPerOperation([&] {
    for (uint64_t i = 0; i < Operations; ++i) {
      sink += clock();
    }
  });
  if (sink == 42) {
    std::puts("");
  }
  return ns;
}

double record(bool collecting) {
  const std::vector<uint64_t> values = latencies();
  LatencyReporter reporter;
  std::atomic<bool> done{false};
  std::thread collector;
  if (collecting) {
    collector = std::thread([&] {
      while (!done.load(std::memory_order_relaxed)) {
        reporter.collect();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    });
  }
  const double ns = nanosPerOperation([&] {
    for (uint64_t i = 0; i < Operations; ++i) {
      reporter.record(values[i & 4095]);
    }
  });
  done = true;
  if (collector.joinable()) {
    collector.join();
  }
  if (reporter.count() != Operations) {
    std::fprintf(stderr, "lost records\n");
    std::exit(1);
  }
  return ns;
}

double recordSince() {
  LatencyReporter reporter;
  return nanosPerOperation([&] {
    for (uint64_t i = 0; i < Operations; ++i) {
      reporter.recordSince(cpuTicks());
    }
  });
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  std::printf("clock %s at %.6f GHz, invariant %s\n", cpuTicksSource(), cpuTicksPerSecond() / 1e9,
              cpuTicksInvariant() ? "yes" : "no");
  struct Row {
    const char *name;
    double (*run)();
  };
  const Row rows[] = {
      {"cpuTicks()", [] { return clockRead([] { return cpuTicks(); }); }},
      {"steady_clock::now()",
       [] { return clockRead([] { return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()); }); }},
#if defined(__APPLE__)
      {"mach_absolute_time()", [] { return clockRead([] { return mach_absolute_time(); }); }},
#endif
      {"record()", [] { return record(false); }},
      {"record(), collect() every 1 ms", [] { return record(true); }},
      {"recordSince(cpuTicks())", &recordSince},
  };
  std::printf("%-34s %10s\n", "operation", "ns");
  for (const Row &row : rows) {
    std::vector<double> results;
    for (int i = 0; i < rounds; ++i) {
      results.push_back(row.run());
    }
    std::printf("%-34s %10.2f\n", row.name, median(results));
  }
  return 0;
}
