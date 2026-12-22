#include "native/util/LatencyReporter.hpp"

#include <algorithm>
#include <format>

namespace native::util {

std::string LatencyStats::format() const {
  std::string text = std::format("{} measures, min {}", count, formatDuration(min));
  for (size_t i = 0; i < Percentiles.size(); ++i) {
    text += std::format(", p{} {}", Percentiles[i], formatDuration(percentiles[i]));
  }
  text += std::format(", max {}, mean {}", formatDuration(max), formatDuration(mean));
  return text;
}

LatencyReporter::LatencyReporter()
    : _counts(std::make_unique<Counts>()), _previous(std::make_unique<uint64_t[]>(Buckets)) {
  for (std::atomic<uint64_t> &bucket : _counts->buckets) {
    bucket.store(0, std::memory_order_relaxed);
  }
}

LatencyStats LatencyReporter::collect() {
  // Min and max first: a latency recorded after this counts in the next interval, unless its bucket was counted
  // before the loop below reads it. Bounding them with the buckets of the interval handles both cases.
  uint64_t min = _hot.min.exchange(UINT64_MAX, std::memory_order_relaxed);
  uint64_t max = _hot.max.exchange(0, std::memory_order_relaxed);
  const uint64_t sum = _hot.sum.load(std::memory_order_relaxed);

  LatencyStats stats;
  uint32_t first = Buckets, last = 0;
  // The counts of this interval, in _previous's place until the end: deltas[i] = now - previous
  uint64_t deltas[Buckets];
  for (uint32_t i = 0; i < Buckets; ++i) {
    const uint64_t now = _counts->buckets[i].load(std::memory_order_relaxed);
    deltas[i] = now - _previous[i];
    _previous[i] = now;
    if (deltas[i] != 0) {
      first = std::min(first, i);
      last = i;
      stats.count += deltas[i];
    }
  }
  const uint64_t sumDelta = sum - _previousSum;
  _previousSum = sum;
  if (stats.count == 0) {
    return stats;
  }
  min = std::clamp(min, bucketLow(first), bucketHigh(first));
  max = std::clamp(max, bucketLow(last), bucketHigh(last));
  stats.min = ticksToDuration(min);
  stats.max = ticksToDuration(max);
  stats.mean = ticksToDuration(std::clamp(sumDelta / stats.count, min, max));

  // Each percentile: the measure of its rank (from 1), the middle of its bucket within min and max
  uint64_t seen = 0;
  uint32_t bucket = first;
  for (size_t k = 0; k < LatencyStats::Percentiles.size(); ++k) {
    const uint64_t rank = std::max<uint64_t>(1, (stats.count * LatencyStats::PerMille[k] + 999) / 1000);
    while (seen + deltas[bucket] < rank) {
      seen += deltas[bucket];
      ++bucket;
    }
    uint64_t value;
    if (rank == 1) {
      value = min; // the first and the last measures are known exactly
    } else if (rank == stats.count) {
      value = max;
    } else {
      const uint64_t low = bucketLow(bucket);
      value = std::clamp(low + (bucketHigh(bucket) - low) / 2, min, max);
    }
    stats.percentiles[k] = ticksToDuration(value);
  }
  return stats;
}

} // namespace native::util
