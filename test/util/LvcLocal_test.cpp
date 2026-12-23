#include <gtest/gtest.h>
#include <native/util/Disruptor.hpp>
#include <native/util/LvcLocal.hpp>

#include "util_test.hpp"

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>

using namespace native::util;
using native::util::test::Iterations;

namespace {

struct Mid {
  double value = -1; // T{} is not all zero bytes
};

} // namespace

TEST(LvcLocal, Values) {
  LvcLocal<Mid> mids(3);
  EXPECT_EQ(mids.cells(), 3u);
  for (uint32_t cell = 0; cell < 3; ++cell) {
    EXPECT_EQ(mids.version(cell), 0u) << "never set";
    EXPECT_EQ(mids.get(cell).value, -1.0) << "T{}";
  }
  mids.set(1, Mid{1.5});
  EXPECT_EQ(mids.version(1), 1u);
  EXPECT_EQ(mids.get(1).value, 1.5);
  mids.set(1, Mid{2.5});
  EXPECT_EQ(mids.version(1), 2u);
  EXPECT_EQ(mids.get(1).value, 2.5);
  EXPECT_EQ(mids.version(0), 0u) << "cells are separate";
  EXPECT_EQ(mids.version(2), 0u);
  EXPECT_EQ(mids.get(2).value, -1.0);

  // Its own cache lines: the first entry (version, then the value) starts a line
  EXPECT_EQ((reinterpret_cast<uintptr_t>(&mids.get(0)) - sizeof(uint64_t)) % CacheLineSize, 0u);
  // Moved, it keeps its cells
  LvcLocal<Mid> moved(std::move(mids));
  EXPECT_EQ(moved.get(1).value, 2.5);
  EXPECT_EQ(moved.version(1), 2u);
}

// Fed by a Disruptor from another thread: the cell in the type of the frame, the value in its data. The reader drains
// the ring into its table, which no other thread touches: it ends with the last value and the count of each cell.
TEST(LvcLocal, FromDisruptor) {
  constexpr uint32_t Cells = 5;
  Disruptor ring("mids", 64, sizeof(double));
  auto out = ring.addPublisher("feed");
  auto in = ring.addSubscriber("strategy");
  ring.start();
  LvcLocal<double> mids(Cells);

  std::atomic<bool> writing{true};
  std::thread publisher([&] {
    for (uint64_t i = 1; i <= uint64_t(Iterations); ++i) {
      out.publish(uint32_t(i % Cells), double(i));
    }
    writing = false;
  });
  uint64_t backwards = 0;
  const auto drain = [&] {
    return in.poll([&](const Frame &frame) {
      double value;
      std::memcpy(&value, frame.data, sizeof(value));
      backwards += value < mids.get(frame.type);
      mids.set(frame.type, value);
    });
  };
  while (writing) {
    drain();
  }
  publisher.join();
  while (drain() != 0) {
  }
  EXPECT_EQ(backwards, 0u);
  for (uint32_t cell = 0; cell < Cells; ++cell) {
    const uint64_t count = uint64_t(Iterations) / Cells + (cell != 0 && cell <= uint64_t(Iterations) % Cells);
    EXPECT_EQ(mids.version(cell), count) << "cell " << cell;
    // The last i with i % Cells == cell
    const uint64_t last = (uint64_t(Iterations) - cell) / Cells * Cells + cell;
    EXPECT_EQ(mids.get(cell), double(last)) << "cell " << cell;
  }
}
