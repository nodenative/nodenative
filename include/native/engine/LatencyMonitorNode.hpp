#pragma once

#include "Msg.hpp"
#include "Node.hpp"

#include <memory>

namespace native {
class Timer;
}

namespace native::engine {

/// The latencies of a stage of a node in an interval, published by the LatencyMonitor node: durations in nanoseconds
/// (util::LatencyStats). Without a measure in the interval, none is published.
struct LatencyMsg {
  NN_MSG("nn.Latency", 1)
  NanoTimestamp time;    ///< the end of the interval
  NanoDuration interval; ///< since the previous message of the stage, or the start
  uint64_t count;        ///< measures in the interval
  NanoDuration min, p1, p5, p10, p25, p50, p75, p90, p95, p99, p999, max, mean;
  char node[48]; ///< the node that measures, cut to 47 characters
  char stage[16];
  NN_FIELDS(
      LatencyMsg, time, interval, count, min, p1, p5, p10, p25, p50, p75, p90, p95, p99, p999, max, mean, node, stage)
};

/** Collects the latencies that the nodes measure (Engine::addLatency, `latency:` in their params), every interval, on a
 * thread of its own, so that the threads that measure only count them in a histogram (util::LatencyReporter). Then it
 * logs them, or publishes a LatencyMsg each, as each node asks. The engine adds it at the start, as the last node,
 * named latency, if a node measures latencies or the config has the latency section:
 *
 *   latency:                # optional: the defaults
 *     interval: 10s         # how often it collects, logs and publishes
 *     thread: latency       # its thread: a libuv thread by default, the threads section may set it
 *     message: Latency      # the name of the LatencyMsg it publishes
 *
 *   INFO latency  tcpOut send in 10s: 120000 measures, min 1.2us, p1 1.3us, ... p99.9 9.8us, max 25us, mean 1.6us
 *
 * The node also logs the clock of the measures, at the start: rdtsc and its rate.
 */
class LatencyMonitorNode : public NodeBase {
public:
  LatencyMonitorNode(Engine &engine, const NodeConfig &config);
  ~LatencyMonitorNode() override;

  void init() override;
  void startPublish() override;
  /// Collects one last time, then stops
  void preStopPublish() override;

  /// LatencyMsg published, intervals logged
  uint64_t published() const { return _published.load(std::memory_order_relaxed); }
  uint64_t logged() const { return _logged.load(std::memory_order_relaxed); }
  /// On the node's thread, also from tests: collects, logs and publishes now
  void collect();

private:
  struct Stage {
    const LatencyEntry *entry;
    NanoTimestamp since; // the start of its interval
  };

  NanoDuration _interval;
  std::vector<Stage> _stages;
  Publisher _publisher;
  bool _publishes = false;
  std::shared_ptr<Timer> _timer;
  std::atomic<uint64_t> _published{0}, _logged{0};
};

} // namespace native::engine
