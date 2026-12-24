// The message of the sync sample, and the checksum that tells whether two processes hold the same latest values.
#pragma once

#include <native/engine/Engine.hpp>
#include <native/engine/Node.hpp>
#include <native/engine/Symbol.hpp>
#include <native/util/CpuTicks.hpp>
#include <native/util/LatencyReporter.hpp>
#include <native/util/NanoTime.hpp>

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace syncsample {

using native::engine::Engine;
using native::engine::MainSymbol;
using native::engine::NodeConfig;
using native::engine::SymbolId;
using native::engine::SymbolTable;

/// A value of a symbol, numbered per symbol from 1
struct TickMsg {
  NN_MSG("sync.Tick", 1)
  native::util::NanoTimestamp time;
  uint64_t seq;   ///< 1, 2, 3... per symbol
  double value;   ///< a random walk
  uint64_t ticks; ///< util::cpuTicks() at the publish: the latency between processes of one host
  NN_FIELDS(TickMsg, time, seq, value, ticks)
};

/// The latest tick of each symbol, by name: the IDs differ between processes
using Latest = std::map<std::string, TickMsg, std::less<>>;

/// FNV-1a of the names, numbers and values, in the order of the names: equal in two processes with the same values
inline uint64_t checksum(const Latest &latest) {
  uint64_t hash = 14695981039346656037ull;
  const auto add = [&hash](const void *data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
      hash = (hash ^ static_cast<const unsigned char *>(data)[i]) * 1099511628211ull;
    }
  };
  for (const auto &[name, tick] : latest) {
    add(name.data(), name.size());
    add(&tick.seq, sizeof(tick.seq));
    const uint64_t bits = std::bit_cast<uint64_t>(tick.value);
    add(&bits, sizeof(bits));
  }
  return hash;
}

/// "c158aa7303b561dc"
inline std::string checksumText(uint64_t value) {
  char text[17];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
  return text;
}

/// Checks the ticks that a mirror receives: each symbol's numbers only go up, the holes between them, and, once every
/// symbol reached count, the checksum of the latest values, which equals the feed's when the mirror is in sync.
/// Measures the latency from the feed's publish to here (stage "from-feed": the clock is the host's, rdtsc).
/// Params: symbols (how many the feed has), count (ticks per symbol). On the thread of the node that receives.
class Checker : public native::engine::NodeBase {
public:
  Checker(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config),
        _latency(&engine.addLatency(*this, "from-feed", {.log = true, .buckets = engine.latencyConfig().buckets})),
        _symbols(engine.getSymbolTable<MainSymbol>()) {}

  void init() override {
    subscribeMsg<TickMsg, MainSymbol, &Checker::onTick>(subscribeName("ticks", "Ticks"));
    _symbolCount = params().at("symbols").asUnsigned();
    _count = params().at("count").asUnsigned();
  }

  void onTick(SymbolId symbol, const TickMsg &tick) {
    _latency->recordSince(tick.ticks);
    if (symbol >= _last.size()) {
      _last.resize(symbol + 1, 0);
    }
    uint64_t &last = _last[symbol];
    if (tick.seq <= last) {
      _old.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (last == 0) {
      _names.emplace(std::string(_symbols.at(symbol).nameView()), symbol);
    }
    _holes.fetch_add(tick.seq - last - 1, std::memory_order_relaxed);
    last = tick.seq;
    _latest[symbol] = tick;
    _received.fetch_add(1, std::memory_order_relaxed);
    if (tick.seq == _count && ++_finished == _symbolCount) {
      Latest latest;
      for (const auto &[name, id] : _names) {
        latest[name] = _latest[id];
      }
      _checksum.store(syncsample::checksum(latest), std::memory_order_relaxed);
      _complete.store(true, std::memory_order_release);
      NN_LOG_INFO(logger(), "complete: {} symbols at seq {}, checksum {}; {} received, {} missed, {} late",
                  _symbolCount, _count, checksumText(checksum()), received(), holes(), old());
    }
  }

  bool complete() const { return _complete.load(std::memory_order_acquire); }
  uint64_t checksum() const { return _checksum.load(std::memory_order_acquire); }
  uint64_t received() const { return _received.load(std::memory_order_relaxed); }
  /// Numbers skipped: lost, or replaced by a later value (conflation, recovery)
  uint64_t holes() const { return _holes.load(std::memory_order_relaxed); }
  /// Ticks older than one received before: dropped
  uint64_t old() const { return _old.load(std::memory_order_relaxed); }

private:
  native::util::LatencyReporter *_latency; // the engine's
  SymbolTable<MainSymbol> _symbols;
  uint64_t _symbolCount = 0;
  uint64_t _count = 0;
  uint64_t _finished = 0;
  std::vector<uint64_t> _last; // by local symbol ID
  std::map<SymbolId, TickMsg> _latest;
  std::map<std::string, SymbolId, std::less<>> _names;
  std::atomic<uint64_t> _received{0};
  std::atomic<uint64_t> _holes{0};
  std::atomic<uint64_t> _old{0};
  std::atomic<bool> _complete{false};
  std::atomic<uint64_t> _checksum{0};
};
} // namespace syncsample
