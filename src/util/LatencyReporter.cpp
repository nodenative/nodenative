#include "native/util/LatencyReporter.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <stdexcept>

namespace native::util {

std::string LatencyStats::format() const {
  std::string text = std::format("{} measures", count);
  if (lowerOutliers != 0 || upperOutliers != 0) {
    text += std::format(" ({} below the buckets, {} above)", lowerOutliers, upperOutliers);
  }
  text += std::format(", min {}", formatDuration(min));
  for (size_t i = 0; i < Percentiles.size(); ++i) {
    text += std::format(", p{} {}", Percentiles[i], formatDuration(percentiles[i]));
  }
  text += std::format(", max {}, mean {}", formatDuration(max), formatDuration(mean));
  return text;
}

void LatencyReporter::check(const Options &options) {
  const int64_t size = options.bucketSize.count();
  if (size < 1 || !std::has_single_bit(uint64_t(size))) {
    throw std::invalid_argument("bucketSize: a power of 2 nanoseconds (1ns, 2ns, 4ns ... 32ns, 64ns ...), not " +
                                formatDuration(options.bucketSize));
  }
  if (options.bucketCount < 1 || options.bucketCount > (1u << 24)) {
    throw std::invalid_argument("bucketCount: 1 to 16777216, not " + std::to_string(options.bucketCount));
  }
  if (options.startOffset < NanoDuration::zero()) {
    throw std::invalid_argument("startOffset: 0 or more, not " + formatDuration(options.startOffset));
  }
}

LatencyReporter::LatencyReporter(Options options) : _options(options) {
  check(options);
  const uint64_t size = uint64_t(options.bucketSize.count());
  _writer.start = uint64_t(options.startOffset.count());
  _writer.buckets = options.bucketCount; // before clear()
  for (std::unique_ptr<uint64_t[]> &h : _histograms) {
    h = std::make_unique<uint64_t[]>(options.bucketCount + Slots);
    clear(h.get());
  }
  _writer.active = _histograms[0].get();
  _writer.shift = uint64_t(std::countr_zero(size));
  _writer.nanosPerTick = nanosPerTickOf(cpuTicksPerSecond());
  _writer.maxTicks = UINT64_MAX / std::max<uint64_t>(_writer.nanosPerTick, 1);
}

uint64_t LatencyReporter::nanosPerTickOf(double ticksPerSecond) {
  return uint64_t(std::llround(1e9 / ticksPerSecond * double(uint64_t(1) << TickShift)));
}

void LatencyReporter::clear(uint64_t *histogram) const {
  std::fill_n(histogram, _writer.buckets + Slots, 0);
  histogram[_writer.buckets + Min] = UINT64_MAX;
}

void LatencyReporter::handOver(uint64_t requested) noexcept {
  // Pairs with the release of the request: the collector cleared the other histogram before it. A load, not a fence:
  // ThreadSanitizer doesn't see fences
  (void)_requested.load(std::memory_order_acquire);
  _writer.active = _writer.active == _histograms[0].get() ? _histograms[1].get() : _histograms[0].get();
  _writer.handled = requested;
  // The writes to the full histogram happen before the collector reads it
  _answered.store(requested, std::memory_order_release);
}

bool LatencyReporter::ready() const {
  return _taken != _requests && _answered.load(std::memory_order_acquire) == _requests;
}

std::optional<LatencyStats> LatencyReporter::collect() {
  if (_taken == _requests) {
    _requested.store(++_requests, std::memory_order_release);
  }
  if (_answered.load(std::memory_order_acquire) != _requests) {
    return std::nullopt;
  }
  uint64_t *full = _histograms[_full].get();
  LatencyStats stats = statsOf(full);
  clear(full); // the next spare of the recording thread
  _full ^= 1;
  _taken = _requests;
  _collected.store(_collected.load(std::memory_order_relaxed) + stats.count, std::memory_order_relaxed);
  return stats;
}

LatencyStats LatencyReporter::statsOf(const uint64_t *counts) const {
  const uint64_t buckets = _writer.buckets;
  const uint64_t *tail = counts + buckets;
  LatencyStats stats;
  stats.lowerOutliers = tail[Lower];
  stats.upperOutliers = tail[Upper];
  stats.count = tail[Lower] + tail[Upper];
  for (uint64_t i = 0; i < buckets; ++i) {
    stats.count += counts[i];
  }
  if (stats.count == 0) {
    return stats;
  }
  const uint64_t min = tail[Min], max = tail[Max];
  stats.min = NanoDuration(min);
  stats.max = NanoDuration(max);
  stats.mean = NanoDuration(tail[Sum] / stats.count);

  // The measures in order: the lower outliers, the buckets, the upper outliers. A percentile is the middle of the
  // range of the measure of its rank, narrowed to min and max; the first and the last are min and max.
  const uint64_t start = _writer.start;
  const uint64_t size = uint64_t(1) << _writer.shift;
  const uint64_t end = start + size * buckets;
  uint64_t seen = tail[Lower];
  uint64_t bucket = 0;
  for (size_t k = 0; k < LatencyStats::Percentiles.size(); ++k) {
    const uint64_t rank = std::max<uint64_t>(1, (stats.count * LatencyStats::PerMille[k] + 999) / 1000);
    uint64_t low, high;
    if (rank == 1) {
      low = high = min;
    } else if (rank == stats.count) {
      low = high = max;
    } else if (rank <= tail[Lower]) {
      low = min;
      high = start - 1;
    } else {
      while (bucket < buckets && seen + counts[bucket] < rank) {
        seen += counts[bucket];
        ++bucket;
      }
      if (bucket < buckets) {
        low = start + bucket * size;
        high = low + size - 1;
      } else {
        low = end;
        high = max;
      }
    }
    // Its range within min and max, then the middle
    low = std::clamp(low, min, max);
    high = std::clamp(high, low, max);
    stats.percentiles[k] = NanoDuration(low + (high - low) / 2);
  }
  return stats;
}

} // namespace native::util
