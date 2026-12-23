#include <gtest/gtest.h>
#include <native/util/LvcCycleCache.hpp>

#include "util_test.hpp"

#include <atomic>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

using namespace native::util;
using native::util::test::Iterations;

namespace {

struct Price {
  double bid, ask;
  uint32_t venue;
};

// What the reader writes at each read stays off the lines of its neighbours (the LastValueCache next to it)
static_assert(alignof(LvcCycleCache) == CacheLineSize && sizeof(LvcCycleCache) % CacheLineSize == 0);

} // namespace

TEST(LvcCycleCache, Values) {
  LastValueCache cache("prices", 3, sizeof(Price));
  auto out = cache.addPublisher("feed");
  LvcCycleCache prices(cache.addSubscriber("strategy"));
  cache.start();
  EXPECT_EQ(prices.cells(), 3u);
  EXPECT_EQ(prices.valueSize(), sizeof(Price));

  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.version(0), 0u) << "never published";
    EXPECT_FALSE(cycle.changed(0));
    EXPECT_EQ(cycle.get(0).size, 0u);
    out.publish(0, Price{1.5, 1.6, 1});
    EXPECT_EQ(cycle.version(0), 0u) << "the cycle read the cell already";
  }
  {
    auto cycle = prices.begin();
    const Price &price = cycle.get<Price>(0);
    EXPECT_EQ(cycle.version(0), 1u);
    EXPECT_TRUE(cycle.changed(0));
    EXPECT_EQ(price.bid, 1.5);
    out.publish(0, Price{2.5, 2.6, 2});
    EXPECT_EQ(cycle.get<Price>(0).bid, 1.5) << "the value of the cycle";
    EXPECT_EQ(&cycle.get<Price>(0), &price);
  }
  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.get<Price>(0).venue, 2u);
    EXPECT_EQ(cycle.version(0), 2u);
    EXPECT_TRUE(cycle.changed(0));
  }
  const uint64_t copies = prices.copies();
  EXPECT_EQ(copies, 2u);
  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.get<Price>(0).venue, 2u);
    EXPECT_FALSE(cycle.changed(0)) << "nothing published since the last cycle";
  }
  EXPECT_EQ(prices.copies(), copies) << "an unchanged cell is not copied";
  EXPECT_EQ(prices.unchanged(), 2u) << "cell 0 in the first cycle (never published) and now";

  // A cell not read for some cycles: changed since the last cycle that read it
  out.publish(0, Price{3.5, 3.6, 3});
  for (int i = 0; i < 3; ++i) {
    auto cycle = prices.begin();
    out.publish(0, Price{4.5, 4.6, 4});
  }
  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.version(0), 6u);
    EXPECT_TRUE(cycle.changed(0));
  }

  // A shorter value: its size, and the bytes of the cell
  out.publish(2, "abcdefghijk", 11);
  {
    auto cycle = prices.begin();
    const auto view = cycle.get(2);
    EXPECT_EQ(view.size, 11u);
    EXPECT_EQ(view.version, 1u);
    EXPECT_EQ(std::string(static_cast<const char *>(view.data), view.size), "abcdefghijk");
    EXPECT_EQ(reinterpret_cast<uintptr_t>(view.data) % 8, 0u);
    EXPECT_EQ(cycle.version(1), 0u) << "cells are separate";
  }
}

// A cell whose version didn't change is not copied again: its bytes in the cache's memory are changed behind the
// version's back, and the cycle cache keeps the ones it has. With 1 copy, the value of cell 0 is at byte 32: the cell's
// state and lock (16 bytes), then the copy's sequence and size (16 bytes).
TEST(LvcCycleCache, UnchangedNotCopied) {
  LastValueCache cache("prices", 1, 8, 1);
  auto out = cache.addPublisher("feed");
  LvcCycleCache prices(cache.addSubscriber("strategy"));
  auto memory = detail::alignedBytes(cache.memoryBytes());
  cache.start(memory.get());
  out.publish(0, uint64_t(41));
  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.get<uint64_t>(0), 41u);
  }
  uint64_t changed = 99;
  std::memcpy(memory.get() + 32, &changed, sizeof(changed));
  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.get<uint64_t>(0), 41u) << "not copied: the version is the same";
  }
  out.publish(0, uint64_t(42));
  {
    auto cycle = prices.begin();
    EXPECT_EQ(cycle.get<uint64_t>(0), 42u);
  }
}

TEST(LvcCycleCache, Errors) {
  LastValueCache cache("prices", 2, 8);
  auto out = cache.addPublisher("feed");
  LvcCycleCache prices(cache.addSubscriber("strategy"));
  cache.start();
  {
    auto cycle = prices.begin();
    EXPECT_THROW(
        {
          try {
            auto inner = prices.begin();
          } catch (const std::logic_error &e) {
            EXPECT_STREQ(e.what(), "cycle cache of last value cache prices: a cycle begins while another one is open");
            throw;
          }
        },
        std::logic_error);
    EXPECT_THROW(
        {
          try {
            (void)cycle.get<Price>(0);
          } catch (const std::length_error &e) {
            EXPECT_STREQ(e.what(), "cycle cache of last value cache prices: a value of 24 bytes, cells of 8");
            throw;
          }
        },
        std::length_error);
    EXPECT_EQ(cycle.get<uint64_t>(1), 0u);
  }
  auto next = prices.begin(); // the first one ended
  EXPECT_EQ(next.get<uint64_t>(0), 0u);
}

// A publisher writes every word of 2 cells all the time. In a cycle, each read of a cell gives the same value and
// version; values are never mixed, versions never go back, and the value is the one of its version.
TEST(LvcCycleCache, Threads) {
  for (uint32_t copies : {1u, 2u, 4u}) {
    SCOPED_TRACE(std::to_string(copies) + " copies");
    constexpr uint32_t Words = 9, Cells = 2;
    LastValueCache cache("prices", Cells, Words * 8, copies);
    auto out = cache.addPublisher("feed");
    LvcCycleCache prices(cache.addSubscriber("strategy"));
    cache.start();

    std::atomic<bool> writing{true};
    std::thread publisher([&] {
      uint64_t words[Words];
      for (uint64_t i = 1; i <= uint64_t(Iterations); ++i) {
        std::fill(words, words + Words, i);
        out.publish(uint32_t(i % Cells), words, sizeof(words));
      }
      writing = false;
    });
    uint64_t torn = 0, moved = 0, backwards = 0, mismatched = 0, last[Cells] = {};
    do {
      auto cycle = prices.begin();
      for (uint32_t cell = 0; cell < Cells; ++cell) {
        const auto first = cycle.get(cell);
        if (first.version == 0) {
          continue;
        }
        const auto *words = static_cast<const uint64_t *>(first.data);
        const uint64_t value = words[0];
        for (uint32_t k = 1; k < Words; ++k) {
          torn += words[k] != value;
        }
        // publish i is version i / Cells (rounded up) of cell i % Cells
        mismatched += value != Cells * first.version - (Cells - cell) % Cells;
        backwards += first.version < last[cell];
        last[cell] = first.version;
        for (int again = 0; again < 3; ++again) {
          const auto view = cycle.get(cell);
          moved += view.version != first.version || static_cast<const uint64_t *>(view.data)[0] != value;
        }
      }
    } while (writing);
    publisher.join();
    EXPECT_EQ(torn, 0u);
    EXPECT_EQ(moved, 0u);
    EXPECT_EQ(backwards, 0u);
    EXPECT_EQ(mismatched, 0u);
    auto cycle = prices.begin();
    for (uint32_t cell = 0; cell < Cells; ++cell) {
      EXPECT_EQ(cycle.version(cell), uint64_t(Iterations) / Cells) << "the last versions, after the publisher";
    }
  }
}

namespace {

struct Quote {
  double bid, ask;
  uint64_t exchangeTime;
  uint32_t status;
};

} // namespace

// The function runs once per new value of a cell, at its first read in a cycle
TEST(LvcCycleTransform, Values) {
  LastValueCache cache("quotes", 3, sizeof(Quote));
  auto out = cache.addPublisher("feed");
  int calls = 0;
  auto mids = lvcCycleTransform<Quote>(cache.addSubscriber("strategy"), [&calls](const Quote &q) {
    ++calls;
    return (q.bid + q.ask) / 2;
  });
  static_assert(std::is_same_v<decltype(mids)::Out, double>);
  static_assert(alignof(decltype(mids)) == CacheLineSize);
  cache.start();
  EXPECT_EQ(mids.cells(), 3u);

  {
    auto cycle = mids.begin();
    EXPECT_EQ(cycle.get(0), 0.0) << "never published: Out{}";
    EXPECT_EQ(cycle.version(0), 0u);
    EXPECT_FALSE(cycle.changed(0));
    out.publish(0, Quote{1.0, 2.0, 7, 0});
    EXPECT_EQ(cycle.get(0), 0.0) << "the cycle read the cell already";
  }
  EXPECT_EQ(calls, 0);
  {
    auto cycle = mids.begin();
    EXPECT_EQ(cycle.get(0), 1.5);
    EXPECT_EQ(cycle.version(0), 1u);
    EXPECT_TRUE(cycle.changed(0));
    out.publish(0, Quote{3.0, 4.0, 8, 0});
    EXPECT_EQ(cycle.get(0), 1.5);
    EXPECT_EQ(&cycle.get(0), &cycle.get(0));
  }
  EXPECT_EQ(calls, 1) << "once, for 4 reads";
  {
    auto cycle = mids.begin();
    EXPECT_EQ(cycle.get(0), 3.5);
    EXPECT_TRUE(cycle.changed(0));
  }
  for (int i = 0; i < 3; ++i) {
    auto cycle = mids.begin();
    EXPECT_EQ(cycle.get(0), 3.5);
    EXPECT_FALSE(cycle.changed(0));
  }
  EXPECT_EQ(calls, 2) << "not called for an unchanged cell";
  EXPECT_EQ(mids.copies(), 2u);
  EXPECT_EQ(uint64_t(calls), mids.copies());

  // A shorter value reaches the function with zeros after its size
  const double bidOnly = 5.0;
  out.publish(1, &bidOnly, sizeof(bidOnly));
  out.publish(2, Quote{9.0, 9.0, 1, 1}); // _input holds a full quote before
  {
    auto cycle = mids.begin();
    EXPECT_EQ(cycle.get(2), 9.0);
    EXPECT_EQ(cycle.get(1), 2.5) << "ask 0";
  }
}

// A function that takes the cell too, and one that throws: the cell keeps its last result, the next get() calls again
TEST(LvcCycleTransform, CellAndErrors) {
  LastValueCache cache("quotes", 2, sizeof(Quote));
  auto out = cache.addPublisher("feed");
  bool fail = false;
  auto scaled = lvcCycleTransform<Quote>(cache.addSubscriber("strategy"), [&fail](uint32_t cell, const Quote &q) {
    if (fail) {
      throw std::runtime_error("bad quote");
    }
    return q.bid * (cell + 1);
  });
  cache.start();
  out.publish(0, Quote{2.0, 0, 0, 0});
  out.publish(1, Quote{2.0, 0, 0, 0});
  {
    auto cycle = scaled.begin();
    EXPECT_EQ(cycle.get(0), 2.0);
    EXPECT_EQ(cycle.get(1), 4.0);
  }
  out.publish(1, Quote{3.0, 0, 0, 0});
  {
    auto cycle = scaled.begin();
    fail = true;
    EXPECT_THROW((void)cycle.get(1), std::runtime_error);
    EXPECT_EQ(scaled.copies(), 2u);
    fail = false;
    EXPECT_EQ(cycle.get(1), 6.0) << "called again";
    EXPECT_EQ(cycle.version(1), 2u);
    EXPECT_TRUE(cycle.changed(1));
    EXPECT_THROW(
        {
          try {
            auto inner = scaled.begin();
          } catch (const std::logic_error &e) {
            EXPECT_STREQ(e.what(), "cycle cache of last value cache quotes: a cycle begins while another one is open");
            throw;
          }
        },
        std::logic_error);
  }

  LastValueCache small("small", 2, 8);
  (void)small.addPublisher("feed");
  EXPECT_THROW(
      {
        try {
          auto mids = lvcCycleTransform<Quote>(small.addSubscriber("strategy"), [](const Quote &q) { return q.bid; });
        } catch (const std::length_error &e) {
          EXPECT_STREQ(e.what(), "cycle cache of last value cache small: a value of 32 bytes, cells of 8");
          throw;
        }
      },
      std::length_error);
}

// A publisher writes every word of 2 cells all the time; the function sees whole values only, once per version, and a
// cycle sees one result per cell.
TEST(LvcCycleTransform, Threads) {
  for (uint32_t copies : {1u, 2u, 4u}) {
    SCOPED_TRACE(std::to_string(copies) + " copies");
    constexpr uint32_t Words = 9, Cells = 2;
    struct Words9 {
      uint64_t words[Words];
    };
    LastValueCache cache("prices", Cells, Words * 8, copies);
    auto out = cache.addPublisher("feed");
    uint64_t torn = 0;
    auto firsts = lvcCycleTransform<Words9>(cache.addSubscriber("strategy"), [&torn](const Words9 &v) {
      for (uint32_t k = 1; k < Words; ++k) {
        torn += v.words[k] != v.words[0];
      }
      return v.words[0];
    });
    cache.start();

    std::atomic<bool> writing{true};
    std::thread publisher([&] {
      Words9 value;
      for (uint64_t i = 1; i <= uint64_t(Iterations); ++i) {
        std::fill(value.words, value.words + Words, i);
        out.publish(uint32_t(i % Cells), value);
      }
      writing = false;
    });
    uint64_t moved = 0, backwards = 0, mismatched = 0, last[Cells] = {};
    do {
      auto cycle = firsts.begin();
      for (uint32_t cell = 0; cell < Cells; ++cell) {
        const uint64_t version = cycle.version(cell);
        if (version == 0) {
          continue;
        }
        const uint64_t value = cycle.get(cell);
        // publish i is version i / Cells (rounded up) of cell i % Cells
        mismatched += value != Cells * version - (Cells - cell) % Cells;
        backwards += version < last[cell];
        last[cell] = version;
        for (int again = 0; again < 3; ++again) {
          moved += cycle.get(cell) != value || cycle.version(cell) != version;
        }
      }
    } while (writing);
    publisher.join();
    EXPECT_EQ(torn, 0u);
    EXPECT_EQ(moved, 0u);
    EXPECT_EQ(backwards, 0u);
    EXPECT_EQ(mismatched, 0u);
  }
}
