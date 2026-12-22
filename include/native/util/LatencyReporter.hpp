#pragma once

#include "Cpu.hpp"
#include "CpuTicks.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace native::util {

/// What a LatencyReporter measured in an interval: durations in nanoseconds
struct LatencyStats {
  /// The percentiles, in percent, and in tenths of a percent for exact ranks
  static constexpr std::array<double, 10> Percentiles = {1, 5, 10, 25, 50, 75, 90, 95, 99, 99.9};
  static constexpr std::array<uint32_t, 10> PerMille = {10, 50, 100, 250, 500, 750, 900, 950, 990, 999};

  uint64_t count = 0;
  /// Measures below startOffset, and from startOffset + bucketSize * bucketCount on (see LatencyReporter::Options)
  uint64_t lowerOutliers = 0, upperOutliers = 0;
  NanoDuration min{}, max{}, mean{};
  /// One for each of Percentiles: the latency of the measure of rank ceil(p * count)
  std::array<NanoDuration, Percentiles.size()> percentiles{};

  NanoDuration p1() const { return percentiles[0]; }
  NanoDuration p50() const { return percentiles[4]; }
  NanoDuration p99() const { return percentiles[8]; }
  NanoDuration p999() const { return percentiles[9]; }
  /// "1000 measures (2 below 1us, 3 above 132.072us), min 120ns, p1 130ns, ..., p99.9 2.1us, max 15us, mean 180ns",
  /// without the parenthesis when there is no outlier
  std::string format() const;
};

/// The buckets of a LatencyReporter's histogram
struct LatencyBuckets {
  NanoDuration startOffset{0}; ///< the first bucket starts here: below are lower outliers
  NanoDuration bucketSize{32}; ///< a power of 2 nanoseconds, 1ns at least
  uint32_t bucketCount = 4096; ///< 1 to 2^24; from startOffset + bucketSize * bucketCount: upper outliers
  NanoDuration end() const { return startOffset + bucketSize * bucketCount; }
};

/** Latencies of one stage of the hot path, recorded by one thread, and collected every interval by another thread,
 * which gets their count, min, max, mean and percentiles (LatencyStats).
 *
 *   util::LatencyReporter latency({.startOffset = 0ns, .bucketSize = 32ns, .bucketCount = 4096});
 *   const uint64_t start = util::cpuTicks();   // hot path, one thread
 *   send(...);
 *   latency.recordSince(start);
 *   std::optional<LatencyStats> stats = latency.collect();   // another thread, every interval
 *
 * A linear histogram counts the latencies, in nanoseconds: bucketCount buckets of bucketSize from startOffset. A
 * latency below startOffset is a lower outlier, one from startOffset + bucketSize * bucketCount on an upper outlier:
 * both are counted, and min, max and mean are exact. bucketSize is a power of 2, so a bucket is a shift, not a
 * division.
 *
 * Each thread has its own memory: no atomic read-modify-write, no cache line written by both. The recording thread
 * writes plain counters in its histogram, and its only atomic is a relaxed load (a plain mov) of the collector's
 * request. collect() asks for the histogram; at its next record() or service(), the recording thread switches to a
 * second histogram, cleared by the collector, and hands over the full one (a release store). So collect() waits for
 * the recording thread: a thread that records rarely calls service() now and then, e.g. on a timer of its loop. A
 * latency is counted in one interval, never lost.
 */
class LatencyReporter {
public:
  using Options = LatencyBuckets;

  /// Throws std::invalid_argument for wrong options. Allocates the two histograms: 16 bytes per bucket.
  explicit LatencyReporter(Options options = {});
  /// Throws std::invalid_argument for wrong options
  static void check(const Options &options);
  LatencyReporter(const LatencyReporter &) = delete;
  LatencyReporter &operator=(const LatencyReporter &) = delete;
  const Options &options() const { return _options; }

  // On the one thread that records

  /// A latency in nanoseconds. The outliers have a slot each after the buckets.
  void recordNanos(uint64_t nanos) noexcept {
    const uint64_t requested = _requested.load(std::memory_order_relaxed);
    if (requested != _writer.handled) [[unlikely]] {
      handOver(requested);
    }
    uint64_t *h = _writer.active;
    const uint64_t buckets = _writer.buckets;
    uint64_t slot = (nanos - _writer.start) >> _writer.shift; // huge below the start: wrapped
    slot = slot < buckets ? slot : buckets + Upper;
    slot = nanos < _writer.start ? buckets + Lower : slot;
    ++h[slot];
    uint64_t *tail = h + buckets;
    tail[Sum] += nanos;
    // Stored only when they change, rarely: a store each time would chain every record to the previous one
    if (nanos < tail[Min]) [[unlikely]] {
      tail[Min] = nanos;
    }
    if (nanos > tail[Max]) [[unlikely]] {
      tail[Max] = nanos;
    }
  }
  /// A latency in ticks of cpuTicks(): a multiply and a shift make it nanoseconds
  void record(uint64_t ticks) noexcept { recordNanos(toNanos(ticks)); }
  /// The latency from start (cpuTicks()) to now. A start later than now (two cores whose counters differ) counts as 0.
  void recordSince(uint64_t start) noexcept {
    const uint64_t now = cpuTicks();
    record(now > start ? now - start : 0);
  }
  /// Answers a collect() that waits, without recording: call it now and then on a thread that records rarely
  void service() noexcept {
    const uint64_t requested = _requested.load(std::memory_order_relaxed);
    if (requested != _writer.handled) {
      handOver(requested);
    }
  }
  /// Ticks of cpuTicks() in nanoseconds, with the rate of cpuTicksPerSecond(), within a millionth. Ticks beyond
  /// 2^(64 - TickShift) ns (18 minutes), which the 64 bits of the product hold, count as that.
  uint64_t toNanos(uint64_t ticks) const noexcept {
    ticks = ticks < _writer.maxTicks ? ticks : _writer.maxTicks;
    return (ticks * _writer.nanosPerTick) >> TickShift;
  }

  /// toNanos() multiplies by nanoseconds per tick scaled by 2^TickShift, then shifts: this scale for a rate
  static uint64_t nanosPerTickOf(double ticksPerSecond);
  static constexpr uint32_t TickShift = 24;

  // On one other thread, the collector

  /// The latencies since the previous collect(), or since the start: asks the recording thread for its histogram, and
  /// returns its stats if it handed it over (at once if it did already). Otherwise nullopt: the request stays, and a
  /// later call gets the histogram.
  std::optional<LatencyStats> collect();
  /// Whether the recording thread handed over its histogram: collect() then returns its stats
  bool ready() const;
  /// The latencies collected since the start: from any thread
  uint64_t collected() const { return _collected.load(std::memory_order_relaxed); }

private:
  /// A histogram is one array: the buckets, then these slots
  enum Slot : uint64_t { Upper, Lower, Sum, Min, Max, Slots };

  [[gnu::noinline, gnu::cold]] void handOver(uint64_t requested) noexcept;
  void clear(uint64_t *histogram) const;
  LatencyStats statsOf(const uint64_t *histogram) const;

  Options _options;
  std::unique_ptr<uint64_t[]> _histograms[2];
  /// The recording thread's, on a line of its own: what record() reads and the histogram it writes
  struct alignas(CacheLineSize) Writer {
    uint64_t *active;
    uint64_t handled = 0; // the last request it answered
    uint64_t start;       // startOffset in ns
    uint64_t buckets;
    uint64_t shift;        // log2 of bucketSize in ns
    uint64_t nanosPerTick; // * 2^TickShift
    uint64_t maxTicks;     // the product of ticks and nanosPerTick holds in 64 bits
  } _writer;
  /// Written by the collector once per collect(), read by every record()
  alignas(CacheLineSize) std::atomic<uint64_t> _requested{0};
  /// Written by the recording thread once per collect()
  alignas(CacheLineSize) std::atomic<uint64_t> _answered{0};
  // The collector's
  alignas(CacheLineSize) uint64_t _requests = 0; // the last request it made
  uint64_t _taken = 0;                           // the last request whose histogram it took
  uint32_t _full = 0;                            // the histogram the recording thread hands over next
  std::atomic<uint64_t> _collected{0};           // written by the collector, read by any thread
};

} // namespace native::util
