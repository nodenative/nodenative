#include <gtest/gtest.h>
#include <native/util/LatencyReporter.hpp>

#include "util_test.hpp"

#include <atomic>
#include <thread>

using namespace native::util;
using namespace std::chrono_literals;
using native::util::test::Iterations;

namespace {

/// collect() on the recording thread: the request, the answer of service(), then the stats
LatencyStats collectNow(LatencyReporter &latency) {
  if (std::optional<LatencyStats> stats = latency.collect()) {
    return *stats;
  }
  EXPECT_FALSE(latency.ready());
  latency.service();
  EXPECT_TRUE(latency.ready());
  std::optional<LatencyStats> stats = latency.collect();
  EXPECT_TRUE(stats.has_value());
  return stats.value_or(LatencyStats{});
}

std::string errorOf(LatencyReporter::Options options) {
  try {
    LatencyReporter latency(options);
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

} // namespace

TEST(CpuTicks, Clock) {
  EXPECT_GT(cpuTicksPerSecond(), 1e6);
  EXPECT_TRUE(cpuTicksInvariant());
  EXPECT_NE(std::string(cpuTicksSource()), "");
  uint64_t last = cpuTicks();
  for (int i = 0; i < 1000; ++i) {
    const uint64_t now = cpuTicks();
    EXPECT_GE(now, last);
    last = now;
  }
  // A sleep of 20 ms, measured in ticks: at least 20 ms, and not much more on a busy machine
  const uint64_t start = cpuTicks();
  const auto steadyStart = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(20ms);
  const NanoDuration measured = ticksToDuration(cpuTicks() - start);
  const auto steady = std::chrono::steady_clock::now() - steadyStart;
  EXPECT_GE(measured, 19900us);
  EXPECT_NEAR(double(measured.count()), double(std::chrono::duration_cast<NanoDuration>(steady).count()),
              double(steady.count()) * 0.01 + 50000);
}

TEST(LatencyReporter, Options) {
  EXPECT_EQ(errorOf({.bucketSize = 100ns}), "bucketSize: a power of 2 nanoseconds (1ns, 2ns, 4ns ... 32ns, 64ns ...), "
                                            "not 100ns");
  EXPECT_EQ(errorOf({.bucketSize = 0ns}), "bucketSize: a power of 2 nanoseconds (1ns, 2ns, 4ns ... 32ns, 64ns ...), "
                                          "not 0s");
  EXPECT_EQ(errorOf({.bucketCount = 0}), "bucketCount: 1 to 16777216, not 0");
  EXPECT_EQ(errorOf({.bucketCount = (1u << 24) + 1}), "bucketCount: 1 to 16777216, not 16777217");
  EXPECT_EQ(errorOf({.startOffset = -1ns}), "startOffset: 0 or more, not -1ns");
  EXPECT_EQ(errorOf({.startOffset = 1us, .bucketSize = 1024ns, .bucketCount = 1u << 24}), "no error");
  LatencyReporter latency;
  EXPECT_EQ(latency.options().end(), 131072ns) << "the default: 4096 buckets of 32ns from 0";
}

TEST(LatencyReporter, Percentiles) {
  LatencyReporter latency({.bucketSize = 1ns, .bucketCount = 1000});
  EXPECT_EQ(collectNow(latency).count, 0u);
  for (uint64_t v = 100; v >= 1; --v) {
    latency.recordNanos(v);
  }
  LatencyStats stats = collectNow(latency);
  EXPECT_EQ(stats.count, 100u);
  EXPECT_EQ(stats.lowerOutliers + stats.upperOutliers, 0u);
  EXPECT_EQ(stats.min, 1ns);
  EXPECT_EQ(stats.max, 100ns);
  EXPECT_EQ(stats.mean, 50ns); // 50.5, the integer part
  // The measure of rank ceil(p * count), exact with buckets of 1ns
  const int64_t expected[] = {1, 5, 10, 25, 50, 75, 90, 95, 99, 100};
  for (size_t k = 0; k < LatencyStats::Percentiles.size(); ++k) {
    EXPECT_EQ(stats.percentiles[k], NanoDuration(expected[k])) << LatencyStats::Percentiles[k];
  }
  EXPECT_EQ(stats.format().substr(0, 26), "100 measures, min 1ns, p1 ") << stats.format();
  EXPECT_NE(stats.format().find(", p99.9 100ns, max 100ns, mean 50ns"), std::string::npos) << stats.format();

  // The next interval has only what came after
  EXPECT_EQ(collectNow(latency).count, 0u);
  latency.recordNanos(30);
  stats = collectNow(latency);
  EXPECT_EQ(stats.count, 1u);
  EXPECT_EQ(stats.min, 30ns);
  EXPECT_EQ(stats.max, 30ns);
  for (NanoDuration p : stats.percentiles) {
    EXPECT_EQ(p, 30ns);
  }
  EXPECT_EQ(latency.collected(), 101u);

  // Ranks without a rounding error of floating point: 0.1 * 30 is 3.0000000000000004
  for (uint64_t v = 1; v <= 30; ++v) {
    latency.recordNanos(v);
  }
  EXPECT_EQ(collectNow(latency).percentiles[2], 3ns);
}

// Buckets of 8ns from 100ns to 180ns: what is below or above counts as an outlier, with its exact min and max
TEST(LatencyReporter, Outliers) {
  LatencyReporter latency({.startOffset = 100ns, .bucketSize = 8ns, .bucketCount = 10});
  latency.recordNanos(50); // below
  latency.recordNanos(60); // below
  for (uint64_t v = 100; v < 180; ++v) {
    latency.recordNanos(v); // 8 in each bucket
  }
  latency.recordNanos(180); // above: the end is excluded
  for (uint64_t v = 5000; v <= 9000; v += 1000) {
    latency.recordNanos(v);
  }
  const LatencyStats stats = collectNow(latency);
  EXPECT_EQ(stats.count, 88u);
  EXPECT_EQ(stats.lowerOutliers, 2u);
  EXPECT_EQ(stats.upperOutliers, 6u);
  EXPECT_EQ(stats.min, 50ns);
  EXPECT_EQ(stats.max, 9000ns);
  // p1: rank 1, the min. p5: rank 5, in the first bucket [100, 107], its middle. p50: rank 44, bucket 5 [140, 147].
  EXPECT_EQ(stats.p1(), 50ns);
  EXPECT_EQ(stats.percentiles[1], 103ns);
  EXPECT_EQ(stats.p50(), 143ns);
  // p90: rank 80, the last bucket [172, 179]. p95: rank 84, the second upper outlier: between the end and the max.
  // p99: rank 88, the max.
  EXPECT_EQ(stats.percentiles[6], 175ns);
  EXPECT_EQ(stats.percentiles[7], 180ns + (9000ns - 180ns) / 2);
  EXPECT_EQ(stats.p99(), 9000ns);
  EXPECT_EQ(stats.mean, NanoDuration((50 + 60 + (100 + 179) * 40 + 180 + 35000) / 88));
  EXPECT_NE(stats.format().find("88 measures (2 below the buckets, 6 above), min 50ns"), std::string::npos)
      << stats.format();

  // Lower outliers: a percentile among them is between the min and the start, or the max if lower
  LatencyReporter low({.startOffset = 1000ns, .bucketSize = 1ns, .bucketCount = 10});
  for (int i = 0; i < 10; ++i) {
    low.recordNanos(uint64_t(100 + i));
  }
  EXPECT_EQ(collectNow(low).p50(), 104ns);
  low.recordNanos(100);
  low.recordNanos(110);
  low.recordNanos(5000);
  EXPECT_EQ(collectNow(low).p50(), 100ns + (999ns - 100ns) / 2);
}

TEST(LatencyReporter, Ticks) {
  LatencyReporter latency;
  const auto second = uint64_t(cpuTicksPerSecond());
  EXPECT_NEAR(double(latency.toNanos(second)), 1e9, 1e3);
  EXPECT_NEAR(double(latency.toNanos(second / 1000)), 1e6, 2);
  EXPECT_EQ(latency.toNanos(0), 0u);
  // Longer than the product holds: clamped, not wrapped
  EXPECT_GE(latency.toNanos(UINT64_MAX), uint64_t(60e9));
  EXPECT_GE(latency.toNanos(UINT64_MAX), latency.toNanos(second * 60));
  latency.record(second / 1'000'000); // 1us
  // A start after now: another core's counter, counted as 0
  latency.recordSince(cpuTicks() + 1'000'000'000);
  const LatencyStats stats = collectNow(latency);
  EXPECT_EQ(stats.count, 2u);
  EXPECT_EQ(stats.min, 0ns);
  EXPECT_NEAR(double(stats.max.count()), 1000, 2);
}

// The scale of toNanos(): within a millionth for any rate of x86-64 counters (calibrated on Linux, e.g. 2.397348 GHz)
// and arm64's (24 MHz on Apple Silicon). 2.49991 GHz is the worst near 2.4: 1.19 millionths with a scale of 2^20
TEST(LatencyReporter, TickScale) {
  for (const double rate : {24e6, 1e9, 2.397348e9, 2.4e9, 2.49991e9, 3.7e9, 5e9}) {
    const uint64_t second = uint64_t(rate);
    const uint64_t nanos = (second * LatencyReporter::nanosPerTickOf(rate)) >> LatencyReporter::TickShift;
    EXPECT_NEAR(double(nanos), 1e9, 1e3) << rate;
  }
}

// The collector asks; the recording thread answers at its next record or service. Until then collect() waits, and
// nothing is lost.
TEST(LatencyReporter, IdleRecorder) {
  LatencyReporter latency;
  latency.recordNanos(10);
  std::optional<LatencyStats> stats;
  std::thread([&] { stats = latency.collect(); }).join(); // another thread: asks
  EXPECT_FALSE(stats.has_value());
  latency.recordNanos(20); // the answer: the histogram with 10 goes, 20 counts in the next
  std::thread([&] { stats = latency.collect(); }).join();
  ASSERT_TRUE(stats.has_value());
  EXPECT_EQ(stats->count, 1u);
  EXPECT_EQ(stats->max, 10ns);
  std::thread([&] { stats = latency.collect(); }).join();
  EXPECT_FALSE(stats.has_value());
  latency.service();
  std::thread([&] { stats = latency.collect(); }).join();
  ASSERT_TRUE(stats.has_value());
  EXPECT_EQ(stats->count, 1u);
  EXPECT_EQ(stats->min, 20ns);
}

// One thread records while another collects: every latency counts in one interval, and each interval's min, max and
// percentiles are in order and within the values recorded
TEST(LatencyReporter, CollectWhileRecording) {
  LatencyReporter latency({.startOffset = 200ns, .bucketSize = 16ns, .bucketCount = 256});
  std::atomic<bool> done{false};
  const uint64_t total = uint64_t(Iterations) * 4;
  std::thread writer([&] {
    for (uint64_t i = 0; i < total; ++i) {
      latency.recordNanos(100 + i % 5000); // outliers on both sides
    }
    done.store(true, std::memory_order_release);
  });
  uint64_t counted = 0, intervals = 0;
  const auto check = [&](const std::optional<LatencyStats> &stats) {
    if (!stats || stats->count == 0) {
      return;
    }
    ++intervals;
    counted += stats->count;
    EXPECT_GE(stats->min, 100ns);
    EXPECT_LE(stats->max, 5099ns);
    NanoDuration last = stats->min;
    for (NanoDuration p : stats->percentiles) {
      EXPECT_GE(p, last);
      last = p;
    }
    EXPECT_LE(last, stats->max);
    EXPECT_GE(stats->mean, stats->min);
    EXPECT_LE(stats->mean, stats->max);
  };
  while (!done.load(std::memory_order_acquire)) {
    check(latency.collect());
  }
  writer.join();
  // The last interval: this thread records now, so it answers
  check(latency.collect());
  latency.service();
  check(latency.collect());
  latency.service();
  check(latency.collect());
  EXPECT_EQ(counted, total);
  EXPECT_EQ(latency.collected(), total);
  EXPECT_GE(intervals, 1u);
}
