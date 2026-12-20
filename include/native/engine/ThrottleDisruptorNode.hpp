#pragma once

#include "DisruptorNode.hpp"

#include <atomic>
#include <deque>
#include <memory>

namespace native::engine {

/// A Disruptor node that forwards at most one message per interval for each message name and symbol, and drops the
/// others. The interval is measured with the field `NanoTimestamp time` of the messages, not with a clock: a message
/// passes if its time is at least the interval after the time of the last message that passed, for the same name and
/// symbol. A message name whose type has no such field can't be carried: its registerMsg() fails.
///
///   nodes:
///     - type: ThrottleDisruptor
///       name: throttled
///       params:
///         capacity: 1024
///         symbols: main            # the symbol type: the capacity of its table is the number of symbols tracked
///         messages:                # message name or /regular expression/: its interval
///           Quotes: 100ms
///           "/Book.*/": 1s
///         fullDisruptorReport: true    # optional, as for a Disruptor node
///         fullDisruptorInterval: 10m
///
/// The first entry that matches a name gives its interval. Messages of symbols outside the table share one slot. The
/// throttle runs on the thread of the publisher, before the ring: dropped messages cost no slot. Subscribers are those
/// of a Disruptor node (Engine::addDisruptorSubscriber).
class ThrottleDisruptorNode : public DisruptorNode {
public:
  ThrottleDisruptorNode(Engine &engine, const NodeConfig &config);
  const char *kindName() const override { return "throttle disruptor"; }

  /// The interval of a message name it carries, nullopt if it doesn't carry it
  std::optional<NanoDuration> interval(std::string_view message) const;
  /// Messages of a name dropped so far. Read from any thread; exact once the publishers stopped.
  uint64_t dropped(std::string_view message) const;
  /// Symbols tracked: the capacity of the symbol table
  uint64_t symbols() const { return _symbols; }

protected:
  bool carries(const Dispatcher &dispatcher) override;
  void subscribeCarried(Dispatcher &dispatcher, Carried &carried) override;

private:
  struct Throttle {
    Carried *carried;
    NanoDuration interval;
    uint32_t timeOffset;
    uint64_t symbols;
    std::unique_ptr<NanoTimestamp[]> last; ///< by symbol, the last one for symbols outside the table
    std::atomic<uint64_t> dropped{0};      ///< written by the publishing thread only
  };
  template <bool Report> static void throttle(void *context, SymbolId symbol, const void *msg);
  const Throttle *find(std::string_view message) const;

  std::vector<NanoDuration> _intervals; // by entry of the filter
  uint64_t _symbols;
  std::deque<Throttle> _throttles; // stable: the dispatchers keep pointers to them
};

} // namespace native::engine
