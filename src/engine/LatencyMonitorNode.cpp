#include "native/engine/LatencyMonitorNode.hpp"

#include "native/Timer.hpp"
#include "native/engine/Engine.hpp"

#include <algorithm>
#include <cstring>
#include <map>
#include <thread>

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
  // A thread that records rarely answers within servicePeriod(); collect() waits a little more for it
  _servicePeriod = std::clamp<NanoDuration>(_interval / 4, std::chrono::milliseconds(1), std::chrono::milliseconds(50));
  _wait = std::clamp<NanoDuration>(_interval / 2, std::chrono::milliseconds(1), std::chrono::milliseconds(200));
}

LatencyMonitorNode::~LatencyMonitorNode() = default;

void LatencyMonitorNode::init() {
  // The last node: every other node added its latencies in its constructor or init()
  for (const LatencyEntry &entry : engine().latencies()) {
    _stages.push_back({&entry, {}});
    _publishes = _publishes || entry.options.publish;
  }
  if (_publishes) {
    _publisher = registerMsg<LatencyMsg, NoSymbol>(publishName("latency", engine().latencyConfig().message));
  }
}

void LatencyMonitorNode::startPublish() {
  NN_LOG_INFO(logger(), "latencies of {} stage{} every {}; clock {} at {:.6f} GHz{}", _stages.size(),
              _stages.size() == 1 ? "" : "s", util::formatDuration(_interval), util::cpuTicksSource(),
              util::cpuTicksPerSecond() / 1e9,
              util::cpuTicksInvariant() ? "" : ", NOT INVARIANT: the latencies are wrong when the frequency changes");
  const auto now = std::chrono::steady_clock::now();
  std::map<std::string, std::vector<util::LatencyReporter *>> byThread;
  for (Stage &stage : _stages) {
    stage.since = now;
    if (!stage.entry->thread.empty()) {
      byThread[stage.entry->thread].push_back(stage.entry->reporter.get());
    }
  }
  // On the thread of each node that records: a timer that answers the requests when the node records nothing
  for (auto &[name, reporters] : byThread) {
    EngineThread *thread = engine().findThread(name);
    thread->call([&, thread, reporters] {
      _services.push_back({thread, thread->startTimer(_servicePeriod, [reporters] {
                             for (util::LatencyReporter *reporter : reporters) {
                               reporter->service();
                             }
                           })});
    });
  }
  _timer = engineThread()->startTimer(_interval, [this] { collect(); });
}

void LatencyMonitorNode::preStopPublish() {
  if (_timer) {
    _timer->close();
    _timer.reset();
    collect(); // the nodes still run: they answer
  }
  for (Service &service : _services) {
    service.thread->call([&] { service.timer->close(); });
  }
  _services.clear();
}

void LatencyMonitorNode::collect() {
  // Ask every reporter, then wait for their threads to hand over their histograms; the late ones are reported at the
  // next collect(), nothing is lost
  std::vector<std::optional<util::LatencyStats>> results(_stages.size());
  size_t missing = 0;
  for (size_t i = 0; i < _stages.size(); ++i) {
    results[i] = _stages[i].entry->reporter->collect();
    missing += results[i] ? 0 : 1;
  }
  const auto deadline = std::chrono::steady_clock::now() + _wait;
  while (missing != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::microseconds(50));
    for (size_t i = 0; i < _stages.size(); ++i) {
      if (!results[i] && _stages[i].entry->reporter->ready()) {
        results[i] = _stages[i].entry->reporter->collect();
        --missing;
      }
    }
  }

  const NanoTimestamp time = util::nanoNow();
  const auto now = std::chrono::steady_clock::now();
  for (size_t i = 0; i < _stages.size(); ++i) {
    if (!results[i]) {
      continue; // its thread didn't answer in time: the next time
    }
    Stage &stage = _stages[i];
    const LatencyEntry &entry = *stage.entry;
    const util::LatencyStats &stats = *results[i];
    const auto interval = std::chrono::duration_cast<NanoDuration>(now - stage.since);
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
      msg.time = time;
      msg.interval = interval;
      msg.count = stats.count;
      msg.lowerOutliers = stats.lowerOutliers;
      msg.upperOutliers = stats.upperOutliers;
      msg.min = stats.min;
      msg.max = stats.max;
      msg.mean = stats.mean;
      NanoDuration *percentiles[] = {&msg.p1,  &msg.p5,  &msg.p10, &msg.p25, &msg.p50,
                                     &msg.p75, &msg.p90, &msg.p95, &msg.p99, &msg.p999};
      static_assert(std::size(percentiles) == util::LatencyStats::Percentiles.size());
      for (size_t k = 0; k < std::size(percentiles); ++k) {
        *percentiles[k] = stats.percentiles[k];
      }
      copyText(msg.node, entry.node);
      copyText(msg.stage, entry.stage);
      _publisher.publish(UndefinedSymbol, msg);
      _published.fetch_add(1, std::memory_order_relaxed);
    }
  }
}

} // namespace native::engine
