// The nodes of the sync sample: a Ticker in the feed process, a Checker in each mirror process. The configs are
// feed.yaml and mirror-*.yaml, run together by run.sh; see README.md.
#include "sync.hpp"

#include <native/Timer.hpp>
#include <native/engine/EngineThread.hpp>
#include <native/engine/Symbol.hpp>
#include <native/util/CpuTicks.hpp>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <random>
#include <vector>

using namespace native::engine;

namespace syncsample {

NN_REGISTER_MSG(TickMsg)

/// Publishes count ticks of every symbol of the table main, burst ticks every interval, in turns, then logs the
/// checksum of the latest ones. Params: count (ticks per symbol), burst (100), interval (1ms), start (the wait before
/// the first tick, 0s: the subscribers connect meanwhile), seed (1).
class Ticker : public NodeBase {
public:
  using NodeBase::NodeBase;

  void init() override {
    _ticks = registerMsg<TickMsg, MainSymbol>(publishName("ticks", "Ticks"));
    const ConfigValue &p = params();
    _count = p.at("count").asUnsigned();
    _burst = p.has("burst") ? p["burst"].asUnsigned(1'000'000) : 100;
    _interval = p.has("interval") ? p["interval"].asDuration() : std::chrono::milliseconds(1);
    _start = p.has("start") ? p["start"].asDuration() : native::util::NanoDuration{};
    _random.seed(p.has("seed") ? uint32_t(p["seed"].asUnsigned(UINT32_MAX)) : 1);
    SymbolTable<MainSymbol> symbols = engine().getSymbolTable<MainSymbol>();
    for (SymbolId id = 0; id < symbols.size(); ++id) {
      _symbols.push_back({id, std::string(symbols.at(id).nameView()), TickMsg{}});
      _symbols.back().tick.value = 100;
    }
  }
  void startPublish() override {
    _begin = std::chrono::steady_clock::now() + _start;
    _timer = engineThread()->startTimer(_interval, [this] { step(); });
  }
  void stopPublish() override { stopTimer(); }

  bool done() const { return _done.load(std::memory_order_acquire); }
  uint64_t checksum() const { return _checksum.load(std::memory_order_acquire); }

private:
  struct State {
    SymbolId id;
    std::string name;
    TickMsg tick;
  };

  void step() {
    if (std::chrono::steady_clock::now() < _begin) {
      return;
    }
    for (uint64_t i = 0; i < _burst && !_symbols.empty(); ++i) {
      State &state = _symbols[_next];
      _next = (_next + 1) % _symbols.size();
      if (state.tick.seq == _count) {
        finish();
        return;
      }
      state.tick.time = native::util::nanoNow();
      state.tick.seq += 1;
      state.tick.value = std::round(state.tick.value * std::exp(0.001 * _normal(_random)) * 1e4) / 1e4;
      state.tick.ticks = native::util::cpuTicks();
      _ticks.publish(state.id, state.tick);
    }
  }

  void finish() {
    Latest latest;
    for (const State &state : _symbols) {
      latest[state.name] = state.tick;
    }
    _checksum.store(syncsample::checksum(latest), std::memory_order_relaxed);
    _done.store(true, std::memory_order_release);
    NN_LOG_INFO(logger(), "done: {} symbols at seq {}, checksum {}", _symbols.size(), _count, checksumText(checksum()));
    stopTimer();
  }
  void stopTimer() {
    if (_timer) {
      _timer->close();
      _timer.reset();
    }
  }

  Publisher _ticks;
  uint64_t _count = 0;
  uint64_t _burst = 0;
  native::util::NanoDuration _interval{};
  native::util::NanoDuration _start{};
  std::chrono::steady_clock::time_point _begin{};
  std::vector<State> _symbols;
  size_t _next = 0;
  std::mt19937 _random;
  std::normal_distribution<double> _normal{0, 1};
  std::shared_ptr<native::Timer> _timer;
  std::atomic<bool> _done{false};
  std::atomic<uint64_t> _checksum{0};
};
NN_REGISTER_NODE(Ticker)

NN_REGISTER_NODE(Checker)

} // namespace syncsample
