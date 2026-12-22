#pragma once

#include "Cpu.hpp"
#include "CpuTicks.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <memory>
#include <string>

namespace native::util {

/// What a LatencyReporter measured in an interval: durations in nanoseconds
struct LatencyStats {
  /// The percentiles, in percent, and in tenths of a percent for exact ranks
  static constexpr std::array<double, 10> Percentiles = {1, 5, 10, 25, 50, 75, 90, 95, 99, 99.9};
  static constexpr std::array<uint32_t, 10> PerMille = {10, 50, 100, 250, 500, 750, 900, 950, 990, 999};

  uint64_t count = 0;
  NanoDuration min{}, max{}, mean{};
  /// One for each of Percentiles: the smallest latency that this share of the measures doesn't exceed
  std::array<NanoDuration, Percentiles.size()> percentiles{};

  NanoDuration p1() const { return percentiles[0]; }
  NanoDuration p50() const { return percentiles[4]; }
  NanoDuration p99() const { return percentiles[8]; }
  NanoDuration p999() const { return percentiles[9]; }
  /// "1000 measures, min 120ns, p1 130ns, ..., p99.9 2.1us, max 15us, mean 180ns"
  std::string format() const;
};

/** Latencies of one stage of the hot path, counted by one thread without lock nor allocation, and read every interval
 * by another thread, which gets their min, max, mean and percentiles (LatencyStats).
 *
 *   util::LatencyReporter latency;
 *   const uint64_t start = util::cpuTicks();   // hot path, one thread
 *   send(...);
 *   latency.recordSince(start);
 *   LatencyStats stats = latency.collect();    // another thread, e.g. every 10 s
 *
 * The latencies are in ticks of cpuTicks() (rdtsc). A histogram counts them: exact below 128 ticks, then 64 buckets for
 * each power of 2, so a percentile is within 0.8% (the middle of a bucket 1/64 of its value wide). Min and max are
 * exact. A latency longer than 2^40 ticks (about 7 minutes at 2.4 GHz) counts as 2^40. A record costs a few loads and
 * stores to the bucket and three counters, without an atomic read-modify-write: they are written by one thread only.
 *
 * Every collect() gives the latencies recorded since the previous one. A latency recorded while collect() runs may
 * count in either interval, and its min or max in the other one: collect() then bounds the min and max with the
 * smallest and largest buckets of its interval. The reporter takes about 36 KiB.
 */
class LatencyReporter {
public:
  /// Buckets for each power of 2: 2^SubBits
  static constexpr uint32_t SubBits = 6;
  static constexpr uint32_t SubBuckets = 1u << SubBits;
  /// Latencies are counted up to 2^MaxBits - 1 ticks
  static constexpr uint32_t MaxBits = 40;
  static constexpr uint64_t MaxTicks = (uint64_t(1) << MaxBits) - 1;
  static constexpr uint32_t Buckets = (MaxBits - SubBits + 1) * SubBuckets;

  LatencyReporter();
  LatencyReporter(const LatencyReporter &) = delete;
  LatencyReporter &operator=(const LatencyReporter &) = delete;

  /// On the one thread that records: a latency in ticks of cpuTicks()
  void record(uint64_t ticks) noexcept {
    const uint64_t value = ticks < MaxTicks ? ticks : MaxTicks;
    bump(_counts->buckets[bucketOf(value)], 1);
    bump(_hot.count, 1);
    bump(_hot.sum, value);
    if (value < _hot.min.load(std::memory_order_relaxed)) {
      _hot.min.store(value, std::memory_order_relaxed);
    }
    if (value > _hot.max.load(std::memory_order_relaxed)) {
      _hot.max.store(value, std::memory_order_relaxed);
    }
  }
  /// The latency from start (cpuTicks()) to now. A start later than now (two cores whose counters differ) counts as 0.
  void recordSince(uint64_t start) noexcept {
    const uint64_t now = cpuTicks();
    record(now > start ? now - start : 0);
  }

  /// On one other thread (or the one that records): the latencies recorded since the last collect(), or since the
  /// start. A count of 0 without any.
  LatencyStats collect();

  /// The latencies recorded since the start
  uint64_t count() const { return _hot.count.load(std::memory_order_relaxed); }

  /// The bucket of a latency, and the smallest latency of a bucket: public for the tests
  static uint32_t bucketOf(uint64_t ticks) noexcept {
    // Below 2 * SubBuckets the bucket is the value; above, the top SubBits + 1 bits of it, after its exponent
    const uint32_t exponent = 63 - uint32_t(std::countl_zero(ticks | SubBuckets));
    const uint32_t shift = exponent - SubBits;
    return (shift << SubBits) + uint32_t(ticks >> shift);
  }
  static uint64_t bucketLow(uint32_t bucket) noexcept {
    if (bucket < 2 * SubBuckets) {
      return bucket;
    }
    const uint32_t shift = (bucket >> SubBits) - 1;
    return uint64_t(bucket - (shift << SubBits)) << shift;
  }
  /// The largest latency of a bucket
  static uint64_t bucketHigh(uint32_t bucket) noexcept {
    return bucket + 1 < Buckets ? bucketLow(bucket + 1) - 1 : MaxTicks;
  }

private:
  /// Written by one thread: a load and a store, not a read-modify-write (lock add on x86)
  static void bump(std::atomic<uint64_t> &counter, uint64_t by) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
  }

  struct Counts {
    std::atomic<uint64_t> buckets[Buckets];
  };
  /// Written by the recording thread, on a line of their own
  struct alignas(CacheLineSize) Hot {
    std::atomic<uint64_t> count{0};
    std::atomic<uint64_t> sum{0};
    std::atomic<uint64_t> min{UINT64_MAX}; // since the last collect(), which resets them
    std::atomic<uint64_t> max{0};
  };

  Hot _hot;
  std::unique_ptr<Counts> _counts;
  // The collecting thread's: the counts at the last collect()
  std::unique_ptr<uint64_t[]> _previous;
  uint64_t _previousSum = 0;
};

} // namespace native::util
