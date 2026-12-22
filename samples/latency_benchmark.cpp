// The cost of measuring latencies on the hot path: a read of the clocks, and util::LatencyReporter::record(), alone
// and while another thread collects every millisecond (a handover of the histogram each time).
//
// For comparison, LockedReporter: the other design, one histogram behind a SpinMutex. record() takes it with
// try_lock() (an atomic exchange) and skips the latency when the collector holds it.
//
// usage: latency_benchmark [ROUNDS]
// Each row is the median of ROUNDS (default 5) runs of 10 million operations. The machine must be idle: check uptime.

#include <native/util/CpuTicks.hpp>
#include <native/util/LatencyReporter.hpp>
#include <native/util/SpinMutex.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

using namespace native::util;

namespace {

constexpr uint64_t Operations = 10'000'000;

/// The same histogram as LatencyReporter's, but one, which record() writes under a SpinMutex
class LockedReporter {
public:
  explicit LockedReporter(LatencyBuckets options = {})
      : _start(uint64_t(options.startOffset.count())), _buckets(options.bucketCount),
        _shift(uint64_t(std::countr_zero(uint64_t(options.bucketSize.count())))),
        _nanosPerTick(uint64_t(std::llround(1e9 / cpuTicksPerSecond() * double(1 << TickShift)))),
        _maxTicks(UINT64_MAX / _nanosPerTick), _counts(std::make_unique<uint64_t[]>(_buckets + Slots)),
        _copy(std::make_unique<uint64_t[]>(_buckets + Slots)) {
    clear(_counts.get());
  }

  void recordNanos(uint64_t nanos) noexcept {
    if (!_lock.try_lock()) [[unlikely]] {
      ++_skipped;
      return;
    }
    uint64_t *h = _counts.get();
    const uint64_t buckets = _buckets;
    uint64_t slot = (nanos - _start) >> _shift;
    slot = slot < buckets ? slot : buckets + Upper;
    slot = nanos < _start ? buckets + Lower : slot;
    ++h[slot];
    uint64_t *tail = h + buckets;
    tail[Sum] += nanos;
    if (nanos < tail[Min]) [[unlikely]] {
      tail[Min] = nanos;
    }
    if (nanos > tail[Max]) [[unlikely]] {
      tail[Max] = nanos;
    }
    _lock.unlock();
  }
  void record(uint64_t ticks) noexcept {
    ticks = ticks < _maxTicks ? ticks : _maxTicks;
    recordNanos((ticks * _nanosPerTick) >> TickShift);
  }
  void recordSince(uint64_t start) noexcept {
    const uint64_t now = cpuTicks();
    record(now > start ? now - start : 0);
  }
  void service() noexcept {}

  /// Copies the histogram and clears it under the lock, then counts the copy (as statsOf() would scan it)
  void collect() {
    _lock.lock();
    std::memcpy(_copy.get(), _counts.get(), (_buckets + Slots) * sizeof(uint64_t));
    clear(_counts.get());
    _lock.unlock();
    uint64_t count = _copy[_buckets + Upper] + _copy[_buckets + Lower];
    for (uint64_t i = 0; i < _buckets; ++i) {
      count += _copy[i];
    }
    _collected.store(_collected.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
  }
  uint64_t collected() const { return _collected.load(std::memory_order_relaxed); }
  /// The latencies record() skipped: read it after the recording thread is done
  uint64_t skipped() const { return _skipped; }

private:
  enum Slot : uint64_t { Upper, Lower, Sum, Min, Max, Slots };
  static constexpr uint32_t TickShift = 20;

  void clear(uint64_t *h) const {
    std::fill_n(h, _buckets + Slots, 0);
    h[_buckets + Min] = UINT64_MAX;
  }

  alignas(CacheLineSize) SpinMutex _lock;
  uint64_t _start, _buckets, _shift, _nanosPerTick, _maxTicks;
  uint64_t _skipped = 0;
  std::unique_ptr<uint64_t[]> _counts, _copy;
  alignas(CacheLineSize) std::atomic<uint64_t> _collected{0};
};

/// Latencies the last run of record() skipped
uint64_t skippedLatencies = 0;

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

template <typename Reporter> double record(bool collecting) {
  const std::vector<uint64_t> values = latencies();
  Reporter reporter;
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
  // The last interval: this thread records, so it answers
  reporter.collect();
  reporter.service();
  reporter.collect();
  reporter.service();
  reporter.collect();
  skippedLatencies = 0;
  if constexpr (requires { reporter.skipped(); }) {
    skippedLatencies = reporter.skipped();
  }
  if (reporter.collected() + skippedLatencies != Operations) {
    std::fprintf(stderr, "lost records\n");
    std::exit(1);
  }
  return ns;
}

/// Without the conversion of the ticks
template <typename Reporter> double recordNanos() {
  const std::vector<uint64_t> values = latencies();
  Reporter reporter;
  return nanosPerOperation([&] {
    for (uint64_t i = 0; i < Operations; ++i) {
      reporter.recordNanos(values[i & 4095] / 4);
    }
  });
}

template <typename Reporter> double recordSince() {
  Reporter reporter;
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
      {"record()", [] { return record<LatencyReporter>(false); }},
      {"record(), collect() every 1 ms", [] { return record<LatencyReporter>(true); }},
      {"recordNanos()", &recordNanos<LatencyReporter>},
      {"recordSince(cpuTicks())", &recordSince<LatencyReporter>},
      {"locked record()", [] { return record<LockedReporter>(false); }},
      {"locked record(), collect() every 1 ms", [] { return record<LockedReporter>(true); }},
      {"locked recordNanos()", &recordNanos<LockedReporter>},
      {"locked recordSince(cpuTicks())", &recordSince<LockedReporter>},
  };
  std::printf("%-38s %10s %10s\n", "operation", "ns", "skipped");
  for (const Row &row : rows) {
    std::vector<double> results;
    uint64_t skipped = 0;
    for (int i = 0; i < rounds; ++i) {
      skippedLatencies = 0;
      results.push_back(row.run());
      skipped += skippedLatencies;
    }
    std::printf("%-38s %10.2f %10llu\n", row.name, median(results), (unsigned long long)skipped);
  }
  return 0;
}
