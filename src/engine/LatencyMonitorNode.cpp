#include "native/engine/LatencyMonitorNode.hpp"

#include "native/Timer.hpp"
#include "native/engine/Engine.hpp"

#include <algorithm>
#include <cstring>

namespace native::engine {

namespace {

template <size_t N> void copyText(char (&to)[N], const std::string &from) {
  const size_t size = std::min(from.size(), N - 1);
  std::memcpy(to, from.data(), size);
  std::memset(to + size, 0, N - size);
}

} // namespace

LatencyMonitorNode::LatencyMonitorNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _interval(engine.latencyConfig().interval) {
  if (!params().isNull()) {
    throw ConfigError(params().location(),
                      "a LatencyMonitor has no params: the latency section of the config has them");
  }
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(), "the LatencyMonitor collects on a thread of its own: give it a thread");
  }
}

LatencyMonitorNode::~LatencyMonitorNode() = default;

void LatencyMonitorNode::init() {
  // The last node: every other node added its latencies in its constructor or init()
  for (const LatencyEntry &entry : engine().latencies()) {
    _stages.push_back({&entry, NanoTimestamp{}});
    _publishes = _publishes || entry.options.publish;
  }
  if (_publishes) {
    _publisher = registerMsg<LatencyMsg>(publishName("latency", engine().latencyConfig().message));
  }
}

void LatencyMonitorNode::startPublish() {
  NN_LOG_INFO(logger(), "latencies of {} stage{} every {}; clock {} at {:.6f} GHz{}", _stages.size(),
              _stages.size() == 1 ? "" : "s", util::formatDuration(_interval), util::cpuTicksSource(),
              util::cpuTicksPerSecond() / 1e9,
              util::cpuTicksInvariant() ? "" : ", NOT INVARIANT: the latencies are wrong when the frequency changes");
  const NanoTimestamp now = util::nanoNow();
  for (Stage &stage : _stages) {
    stage.since = now;
    stage.entry->reporter->collect(); // what was measured before the start
  }
  _timer = engineThread()->startTimer(_interval, [this] { collect(); });
}

void LatencyMonitorNode::preStopPublish() {
  if (_timer) {
    _timer->close();
    _timer.reset();
    collect();
  }
}

void LatencyMonitorNode::collect() {
  const NanoTimestamp now = util::nanoNow();
  for (Stage &stage : _stages) {
    const LatencyEntry &entry = *stage.entry;
    const util::LatencyStats stats = entry.reporter->collect();
    const NanoDuration interval = now - stage.since;
    stage.since = now;
    if (stats.count == 0) {
      continue;
    }
    if (entry.options.log) {
      NN_LOG_INFO(logger(), "{} {} in {}: {}", entry.node, entry.stage,
                  util::formatDuration(std::chrono::duration_cast<std::chrono::milliseconds>(interval)),
                  stats.format());
      _logged.fetch_add(1, std::memory_order_relaxed);
    }
    if (entry.options.publish) {
      LatencyMsg msg{};
      msg.time = now;
      msg.interval = interval;
      msg.count = stats.count;
      msg.min = stats.min;
      msg.max = stats.max;
      msg.mean = stats.mean;
      NanoDuration *percentiles[] = {&msg.p1,  &msg.p5,  &msg.p10, &msg.p25, &msg.p50,
                                     &msg.p75, &msg.p90, &msg.p95, &msg.p99, &msg.p999};
      static_assert(std::size(percentiles) == util::LatencyStats::Percentiles.size());
      for (size_t i = 0; i < std::size(percentiles); ++i) {
        *percentiles[i] = stats.percentiles[i];
      }
      copyText(msg.node, entry.node);
      copyText(msg.stage, entry.stage);
      _publisher.publish(UndefinedSymbol, msg);
      _published.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

} // namespace native::engine
