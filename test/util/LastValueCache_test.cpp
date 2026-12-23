#include <gtest/gtest.h>
#include <native/util/LastValueCache.hpp>

#include "util_test.hpp"

#include <atomic>
#include <cstring>
#include <iterator>
#include <latch>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace native::util;
using native::util::test::Iterations;

namespace {

struct Price {
  double bid, ask;
  uint32_t venue;
};

} // namespace

TEST(LastValueCache, Errors) {
  EXPECT_THROW(LastValueCache("prices", 4, 16, 0), std::logic_error);
  EXPECT_THROW(
      {
        try {
          LastValueCache("prices", 4, 16, 5);
        } catch (const std::logic_error &e) {
          EXPECT_STREQ(e.what(), "last value cache prices: 5 copies of a value, from 1 to 4");
          throw;
        }
      },
      std::logic_error);
  EXPECT_THROW(LastValueCache("prices", 0, 16), std::logic_error);
  EXPECT_THROW(LastValueCache("prices", 4, 0), std::logic_error);

  LastValueCache cache("prices", 4, 16);
  EXPECT_THROW(cache.start(), std::logic_error) << "no publisher";
  auto out = cache.addPublisher("feed");
  cache.start();
  EXPECT_FALSE(cache.locksCells());
  EXPECT_THROW((void)cache.addSubscriber("late"), std::logic_error);
  EXPECT_THROW(out.publish(0, "12345678901234567", 17), std::length_error);
}

TEST(LastValueCache, Values) {
  for (uint32_t copies = 1; copies <= LastValueCache::MaxCopies; ++copies) {
    SCOPED_TRACE(std::to_string(copies) + " copies");
    LastValueCache cache("prices", 3, sizeof(Price), copies);
    auto out = cache.addPublisher("feed");
    auto in = cache.addSubscriber("strategy");
    cache.start();
    EXPECT_EQ(cache.describe(), "last value cache prices: publishers feed; subscribers strategy");

    Price price{};
    EXPECT_EQ(in.read(1, price).version, 0u) << "never published";
    EXPECT_EQ(in.version(1), 0u);

    for (uint32_t i = 1; i <= 10; ++i) {
      out.publish(1, Price{100.0 + i, 101.0 + i, i});
      auto value = in.read(1, price);
      EXPECT_EQ(value.version, i);
      EXPECT_EQ(value.size, sizeof(Price));
      EXPECT_EQ(price.bid, 100.0 + i);
      EXPECT_EQ(price.venue, i);
    }
    EXPECT_EQ(in.version(0), 0u) << "cells are separate";
    EXPECT_EQ(in.version(2), 0u);

    // A shorter value, and a read into a smaller buffer
    out.publish(2, "abcdefghijk", 11);
    char text[16] = {};
    auto value = in.read(2, text, 4);
    EXPECT_EQ(value.size, 11u) << "the size published";
    EXPECT_EQ(std::string(text), "abcd");
    value = in.read(2, text, sizeof(text));
    EXPECT_EQ(std::string(text, value.size), "abcdefghijk");
    // A buffer that ends inside the second word: nothing is written after it
    char ten[11];
    std::fill(std::begin(ten), std::end(ten), '-');
    in.read(2, ten, 10);
    EXPECT_EQ(std::string(ten, sizeof(ten)), "abcdefghij-");
  }
}

// readChanged() copies only a version it wasn't given
TEST(LastValueCache, ReadChanged) {
  LastValueCache cache("prices", 2, 16);
  auto out = cache.addPublisher("feed");
  auto in = cache.addSubscriber("strategy");
  cache.start();
  EXPECT_EQ(&in.cache(), &cache);
  uint64_t value[2] = {7, 7};
  auto read = in.readChanged(0, value, sizeof(value), 0);
  EXPECT_EQ(read.version, 0u) << "never published";
  EXPECT_EQ(value[0], 7u);

  out.publish(0, uint64_t(41));
  read = in.readChanged(0, value, sizeof(value), 0);
  EXPECT_EQ(read.version, 1u);
  EXPECT_EQ(read.size, 8u);
  EXPECT_EQ(value[0], 41u);

  value[0] = 99;
  read = in.readChanged(0, value, sizeof(value), 1);
  EXPECT_EQ(read.version, 1u) << "the version known";
  EXPECT_EQ(read.size, 0u);
  EXPECT_EQ(value[0], 99u) << "not copied";

  out.publish(0, uint64_t(42));
  read = in.readChanged(0, value, sizeof(value), 1);
  EXPECT_EQ(read.version, 2u);
  EXPECT_EQ(value[0], 42u);
}

// The versions of cells published in turns stay apart, and start from 1 whatever the memory held before start().
TEST(LastValueCache, VersionsOfCells) {
  for (uint32_t copies = 1; copies <= LastValueCache::MaxCopies; ++copies) {
    SCOPED_TRACE(std::to_string(copies) + " copies");
    LastValueCache cache("prices", 3, 8, copies);
    auto out = cache.addPublisher("feed");
    auto in = cache.addSubscriber("strategy");
    auto memory = detail::alignedBytes(cache.memoryBytes());
    std::memset(memory.get(), 0xff, cache.memoryBytes());
    cache.start(memory.get());
    ASSERT_FALSE(cache.locksCells());

    uint64_t published[3] = {};
    const uint32_t order[] = {0, 2, 2, 1, 0, 2, 0, 0, 1, 2, 2, 2};
    for (uint32_t i = 0; i < std::size(order); ++i) {
      const uint32_t cell = order[i];
      out.publish(cell, uint64_t(i));
      ++published[cell];
      for (uint32_t k = 0; k < 3; ++k) {
        EXPECT_EQ(in.version(k), published[k]) << "cell " << k << " after publish " << i;
      }
      uint64_t value = 0;
      EXPECT_EQ(in.read(cell, value).version, published[cell]);
      EXPECT_EQ(value, i);
    }
  }
}

// One publisher changes every word of a value at once; readers must never see a mix of two values, versions never go
// back, and the version of a read is the one of its value.
TEST(LastValueCache, Threads) {
  for (uint32_t copies : {1u, 2u, 4u}) {
    for (int publishers : {1, 2}) {
      SCOPED_TRACE(std::to_string(copies) + " copies, " + std::to_string(publishers) + " publishers");
      constexpr uint32_t Words = 9, Cells = 2, Readers = 3;
      LastValueCache cache("prices", Cells, Words * 8, copies);
      std::vector<LastValueCache::Publisher> outs;
      for (int p = 0; p < publishers; ++p) {
        outs.push_back(cache.addPublisher("feed" + std::to_string(p)));
      }
      std::vector<LastValueCache::Subscriber> ins;
      for (uint32_t r = 0; r < Readers; ++r) {
        ins.push_back(cache.addSubscriber("reader" + std::to_string(r)));
      }
      cache.start();
      EXPECT_EQ(cache.locksCells(), publishers > 1);

      std::atomic<int> writing{publishers};
      std::latch go(publishers + Readers);
      std::vector<uint64_t> torn(Readers, 0), backwards(Readers, 0), mismatched(Readers, 0), reads(Readers, 0);
      std::vector<std::thread> threads;
      for (int p = 0; p < publishers; ++p) {
        threads.emplace_back([&, p] {
          go.arrive_and_wait();
          uint64_t words[Words];
          for (uint64_t i = 1; i <= uint64_t(Iterations); ++i) {
            std::fill(words, words + Words, i * 2 + uint64_t(p));
            outs[p].publish(uint32_t(i % Cells), words, sizeof(words));
          }
          --writing;
        });
      }
      for (uint32_t r = 0; r < Readers; ++r) {
        threads.emplace_back([&, r] {
          go.arrive_and_wait();
          uint64_t last[Cells] = {};
          do {
            for (uint32_t cell = 0; cell < Cells; ++cell) {
              uint64_t words[Words];
              auto value = ins[r].read(cell, words, sizeof(words));
              if (value.version == 0) {
                continue;
              }
              ++reads[r];
              for (uint32_t k = 1; k < Words; ++k) {
                torn[r] += words[k] != words[0];
              }
              backwards[r] += value.version < last[cell];
              if (publishers == 1) { // publish i, of value 2i, is version i / Cells (rounded up) of cell i % Cells
                const uint64_t i = Cells * value.version - (Cells - cell) % Cells;
                mismatched[r] += words[0] != 2 * i;
              }
              last[cell] = value.version;
            }
          } while (writing > 0);
        });
      }
      for (auto &t : threads) {
        t.join();
      }
      for (uint32_t r = 0; r < Readers; ++r) {
        EXPECT_EQ(torn[r], 0u);
        EXPECT_EQ(backwards[r], 0u);
        EXPECT_EQ(mismatched[r], 0u);
      }
      for (uint32_t cell = 0; cell < Cells; ++cell) {
        EXPECT_EQ(ins[0].version(cell), uint64_t(Iterations) * publishers / Cells) << "every publish counts";
      }
    }
  }
}
