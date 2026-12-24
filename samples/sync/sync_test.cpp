// The Checker of the sync sample: what it counts, and when a mirror is complete. run.sh, a test of ctest too, runs the
// processes together.
#include "sync.hpp"

#include <native/engine/ConfigFile.hpp>

#include <gtest/gtest.h>

using namespace native::engine;
using namespace syncsample;

namespace {

/// Publishes the ticks a test gives it, on the test's thread: the Checker gets them at once
class TickSource : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _ticks = registerMsg<TickMsg, MainSymbol>("Ticks"); }
  void send(SymbolId symbol, uint64_t seq, double value) {
    TickMsg tick{};
    tick.seq = seq;
    tick.value = value;
    tick.ticks = native::util::cpuTicks();
    _ticks.publish(symbol, tick);
  }

private:
  Publisher _ticks;
};
NN_REGISTER_NODE(TickSource)

/// Two symbols, A and B, and a Checker that expects 3 ticks of each
struct Mirror {
  Mirror() {
    engine.configure(parseYaml(R"(
tables:
  - { name: symbols, rows: [{ name: A }, { name: B }] }
symbols:
  - { type: main, capacity: 4, table: symbols }
nodes:
  - { name: source, type: TickSource }
  - { name: checker, type: Checker, params: { symbols: 2, count: 3 } }
)",
                               "test.yaml"));
    engine.start();
    source = &dynamic_cast<TickSource &>(*engine.findNode("source"));
    checker = &dynamic_cast<Checker &>(*engine.findNode("checker"));
  }
  ~Mirror() { engine.stop(); }

  Engine engine;
  TickSource *source = nullptr;
  Checker *checker = nullptr;
};

Latest latestOf(double a, double b) {
  Latest latest;
  latest["A"].seq = 3;
  latest["A"].value = a;
  latest["B"].seq = 3;
  latest["B"].value = b;
  return latest;
}

} // namespace

TEST(SyncChecker, CompleteWithTheChecksumOfTheLatestValues) {
  Mirror m;
  for (uint64_t seq = 1; seq <= 3; ++seq) {
    m.source->send(0, seq, 10.0 + double(seq));
    m.source->send(1, seq, 20.0 + double(seq));
  }
  EXPECT_TRUE(m.checker->complete());
  EXPECT_EQ(m.checker->received(), 6u);
  EXPECT_EQ(m.checker->holes(), 0u);
  EXPECT_EQ(m.checker->old(), 0u);
  EXPECT_EQ(m.checker->checksum(), checksum(latestOf(13, 23)));
  EXPECT_NE(m.checker->checksum(), checksum(latestOf(13, 23.5))) << "another value";
}

TEST(SyncChecker, CountsMissedAndLateTicks) {
  Mirror m;
  m.source->send(0, 1, 1);
  m.source->send(0, 3, 3); // 2 missed
  m.source->send(0, 2, 2); // late: dropped
  m.source->send(1, 3, 5); // 1 and 2 missed: B at its last tick
  EXPECT_TRUE(m.checker->complete()) << "both at count, whatever was missed";
  EXPECT_EQ(m.checker->received(), 3u);
  EXPECT_EQ(m.checker->holes(), 3u);
  EXPECT_EQ(m.checker->old(), 1u);
  EXPECT_EQ(m.checker->checksum(), checksum(latestOf(3, 5)));
}

TEST(SyncChecker, NotCompleteBeforeEverySymbol) {
  Mirror m;
  m.source->send(0, 3, 3);
  EXPECT_FALSE(m.checker->complete());
  m.source->send(1, 2, 2);
  EXPECT_FALSE(m.checker->complete()) << "B is not at count yet";
  m.source->send(1, 3, 3);
  EXPECT_TRUE(m.checker->complete());
}
