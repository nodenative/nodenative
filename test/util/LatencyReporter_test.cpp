#include <gtest/gtest.h>
#include <native/util/LatencyReporter.hpp>

#include "util_test.hpp"

#include <atomic>
#include <thread>

using namespace native::util;
using native::util::test::Iterations;

namespace {

NanoDuration ticks(uint64_t count) { return ticksToDuration(count); }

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
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const NanoDuration measured = ticksToDuration(cpuTicks() - start);
  const auto steady = std::chrono::steady_clock::now() - steadyStart;
  EXPECT_GE(measured, std::chrono::microseconds(19900));
  EXPECT_NEAR(double(measured.count()), double(std::chrono::duration_cast<NanoDuration>(steady).count()),
              double(steady.count()) * 0.01 + 50000);
}

TEST(LatencyReporter, Buckets) {
  // Exact below 128 ticks
  for (uint64_t v = 0; v < 2 * LatencyReporter::SubBuckets; ++v) {
    EXPECT_EQ(LatencyReporter::bucketOf(v), v);
    EXPECT_EQ(LatencyReporter::bucketLow(uint32_t(v)), v);
    EXPECT_EQ(LatencyReporter::bucketHigh(uint32_t(v)), v);
  }
  // The buckets follow each other, each at most 1/64 of its values wide
  for (uint32_t b = 0; b + 1 < LatencyReporter::Buckets; ++b) {
    const uint64_t low = LatencyReporter::bucketLow(b), high = LatencyReporter::bucketHigh(b);
    ASSERT_EQ(LatencyReporter::bucketLow(b + 1), high + 1) << b;
    ASSERT_EQ(LatencyReporter::bucketOf(low), b);
    ASSERT_EQ(LatencyReporter::bucketOf(high), b);
    ASSERT_LE(high - low + 1, std::max<uint64_t>(1, low / LatencyReporter::SubBuckets)) << b;
  }
  EXPECT_EQ(LatencyReporter::bucketOf(LatencyReporter::MaxTicks), LatencyReporter::Buckets - 1);
  EXPECT_EQ(LatencyReporter::bucketHigh(LatencyReporter::Buckets - 1), LatencyReporter::MaxTicks);
  EXPECT_EQ(LatencyReporter::bucketOf(1'000'000), LatencyReporter::bucketOf(1'000'000 | 0xff));
}

TEST(LatencyReporter, Percentiles) {
  LatencyReporter latency;
  EXPECT_EQ(latency.collect().count, 0u);
  for (uint64_t v = 100; v >= 1; --v) {
    latency.record(v);
  }
  LatencyStats stats = latency.collect();
  EXPECT_EQ(stats.count, 100u);
  EXPECT_EQ(stats.min, ticks(1));
  EXPECT_EQ(stats.max, ticks(100));
  EXPECT_EQ(stats.mean, ticks(50)); // 50.5, the integer part
  // The measure of rank ceil(p * count), exact below 128 ticks
  const uint64_t expected[] = {1, 5, 10, 25, 50, 75, 90, 95, 99, 100};
  for (size_t k = 0; k < LatencyStats::Percentiles.size(); ++k) {
    EXPECT_EQ(stats.percentiles[k], ticks(expected[k])) << LatencyStats::Percentiles[k];
  }
  EXPECT_EQ(stats.p50(), ticks(50));
  EXPECT_EQ(stats.p999(), ticks(100));
  EXPECT_NE(stats.format().find("100 measures, min "), std::string::npos) << stats.format();
  EXPECT_NE(stats.format().find(", p99.9 "), std::string::npos) << stats.format();

  // The next interval has only what came after
  EXPECT_EQ(latency.collect().count, 0u);
  latency.record(30);
  stats = latency.collect();
  EXPECT_EQ(stats.count, 1u);
  EXPECT_EQ(stats.min, ticks(30));
  EXPECT_EQ(stats.max, ticks(30));
  for (NanoDuration p : stats.percentiles) {
    EXPECT_EQ(p, ticks(30));
  }
  EXPECT_EQ(latency.count(), 101u);

  // Ranks without a rounding error of floating point: 0.1 * 30 is 3.0000000000000004
  for (uint64_t v = 1; v <= 30; ++v) {
    latency.record(v);
  }
  EXPECT_EQ(latency.collect().percentiles[2], ticks(3));
}

TEST(LatencyReporter, LargeLatencies) {
  LatencyReporter latency;
  latency.record(1'000'000);
  latency.record(1'000'000'000);
  latency.record(UINT64_MAX); // counts as the largest
  LatencyStats stats = latency.collect();
  EXPECT_EQ(stats.count, 3u);
  EXPECT_EQ(stats.min, ticks(1'000'000));
  EXPECT_EQ(stats.max, ticks(LatencyReporter::MaxTicks));
  // The middle of the bucket of 1e6: within 1/128 of it
  EXPECT_NEAR(double(stats.p1().count()), double(ticks(1'000'000).count()), double(ticks(1'000'000).count()) / 128);
  EXPECT_NEAR(double(stats.p50().count()), double(ticks(1'000'000'000).count()),
              double(ticks(1'000'000'000).count()) / 128);
  EXPECT_EQ(stats.p999(), stats.max);

  // A start after now: another core's counter, counted as 0
  latency.recordSince(cpuTicks() + 1'000'000'000);
  stats = latency.collect();
  EXPECT_EQ(stats.count, 1u);
  EXPECT_EQ(stats.max, NanoDuration(0));
}

// One thread records while another collects: every latency counts in one interval, and each interval's min, max and
// percentiles are in order and within the values recorded
TEST(LatencyReporter, CollectWhileRecording) {
  LatencyReporter latency;
  std::atomic<bool> done{false};
  const uint64_t total = uint64_t(Iterations) * 4;
  std::thread writer([&] {
    for (uint64_t i = 0; i < total; ++i) {
      latency.record(100 + i % 5000);
    }
    done.store(true, std::memory_order_release);
  });
  uint64_t counted = 0;
  const auto check = [&](const LatencyStats &stats) {
    counted += stats.count;
    if (stats.count == 0) {
      return;
    }
    EXPECT_GE(stats.min, ticks(100));
    EXPECT_LE(stats.max, ticks(LatencyReporter::bucketHigh(LatencyReporter::bucketOf(5099))));
    NanoDuration last = stats.min;
    for (NanoDuration p : stats.percentiles) {
      EXPECT_GE(p, last);
      last = p;
    }
    EXPECT_LE(last, stats.max);
    EXPECT_GE(stats.mean, stats.min);
    EXPECT_LE(stats.mean, stats.max);
  };
  while (!done.load(std::memory_order_acquire)) {
    check(latency.collect());
  }
  writer.join();
  check(latency.collect());
  EXPECT_EQ(counted, total);
}
