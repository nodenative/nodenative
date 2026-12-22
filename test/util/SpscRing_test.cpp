#include <gtest/gtest.h>
#include <native/util/SpscRing.hpp>

#include "util_test.hpp"

#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace native::util;
using native::util::test::Iterations;

namespace {

struct Quote {
  uint64_t sequence;
  double price;
};

std::string text(const Frame &frame) { return {static_cast<const char *>(frame.data), frame.size}; }

} // namespace

TEST(SpscRing, Endpoints) {
  SpscRing ring("book", 100);
  EXPECT_EQ(ring.capacity(), 128u) << "a power of 2";
  EXPECT_EQ(ring.maxFrameSize(), 56u);
  EXPECT_THROW(ring.start(), std::logic_error) << "no publisher";
  ring.addPublisher("feed");
  EXPECT_THROW(
      {
        try {
          ring.addPublisher("feed2");
        } catch (const std::logic_error &e) {
          EXPECT_STREQ(e.what(), "SPSC ring book: has publisher feed already, feed2 is one too many");
          throw;
        }
      },
      std::logic_error);
  EXPECT_THROW(
      {
        try {
          ring.start();
        } catch (const std::logic_error &e) {
          EXPECT_STREQ(e.what(), "SPSC ring book: has no subscriber");
          throw;
        }
      },
      std::logic_error);
  auto in = ring.addSubscriber("strategy");
  EXPECT_THROW((void)ring.addSubscriber("risk"), std::logic_error);
  EXPECT_EQ(ring.describe(), "SPSC ring book: publishers feed; subscribers strategy");
  ring.start();
  EXPECT_TRUE(ring.started());
  EXPECT_THROW(
      {
        try {
          (void)ring.addSubscriber("late");
        } catch (const std::logic_error &e) {
          EXPECT_STREQ(e.what(), "SPSC ring book: subscriber late is added after start()");
          throw;
        }
      },
      std::logic_error);
  EXPECT_EQ(ring.publishers(), std::vector<std::string>{"feed"});
  EXPECT_EQ(ring.subscribers(), std::vector<std::string>{"strategy"});
}

TEST(SpscRing, Frames) {
  SpscRing ring("book", 128);
  auto out = ring.addPublisher("feed");
  auto in = ring.addSubscriber("strategy");
  ring.start();

  EXPECT_TRUE(in.empty());
  EXPECT_EQ(in.poll([](const Frame &) { FAIL(); }), 0u);

  EXPECT_TRUE(out.tryPublish(1, Quote{7, 101.5}));
  EXPECT_TRUE(out.tryPublish(2, "abc", 3));
  void *frame = out.tryClaim(3, 0);
  ASSERT_NE(frame, nullptr) << "an empty frame";
  out.commit();
  EXPECT_FALSE(in.empty());

  std::vector<uint32_t> types;
  EXPECT_EQ(in.poll(
                [&](const Frame &f) {
                  types.push_back(f.type);
                  if (f.type == 1) {
                    EXPECT_EQ(f.size, sizeof(Quote));
                    EXPECT_EQ(f.as<Quote>().sequence, 7u);
                    EXPECT_EQ(f.as<Quote>().price, 101.5);
                  } else if (f.type == 2) {
                    EXPECT_EQ(text(f), "abc");
                  } else {
                    EXPECT_EQ(f.size, 0u);
                  }
                },
                2),
            2u)
      << "at most limit frames";
  EXPECT_EQ(in.poll([&](const Frame &f) { types.push_back(f.type); }), 1u);
  EXPECT_EQ(types, (std::vector<uint32_t>{1, 2, 3}));
  EXPECT_TRUE(in.empty());

  EXPECT_THROW(
      {
        try {
          out.tryClaim(1, 57);
        } catch (const std::length_error &e) {
          EXPECT_STREQ(e.what(), "SPSC ring book: frame of 57 bytes, at most 56");
          throw;
        }
      },
      std::length_error);
}

TEST(SpscRing, FullAndWrap) {
  SpscRing ring("book", 64);
  auto out = ring.addPublisher("feed");
  auto in = ring.addSubscriber("strategy");
  ring.start();
  // 24 bytes per frame with its header: two fit, the third doesn't
  const std::string a(16, 'a'), b(16, 'b'), c(16, 'c'), d(24, 'd');
  EXPECT_TRUE(out.tryPublish(1, a.data(), 16));
  EXPECT_TRUE(out.tryPublish(1, b.data(), 16));
  EXPECT_FALSE(out.tryPublish(1, c.data(), 16)) << "full";
  std::vector<std::string> got;
  auto take = [&](const Frame &f) { got.push_back(text(f)); };
  EXPECT_EQ(in.poll(take, 1), 1u);
  // 24 bytes free at the start, 16 at the end: the frame goes to the start after a padding frame
  EXPECT_TRUE(out.tryPublish(1, c.data(), 16));
  EXPECT_FALSE(out.tryPublish(1, d.data(), 24));
  EXPECT_EQ(in.poll(take), 2u) << "the padding frame is not delivered";
  EXPECT_EQ(got, (std::vector<std::string>{a, b, c}));
  // A frame of maxFrameSize() fits wherever the ring is when it is empty
  for (int i = 0; i < 5; ++i) {
    const std::string big(ring.maxFrameSize(), char('0' + i));
    EXPECT_TRUE(out.tryPublish(2, big.data(), uint32_t(big.size())));
    EXPECT_EQ(in.poll([&](const Frame &f) { EXPECT_EQ(text(f), big); }), 1u);
    EXPECT_TRUE(out.tryPublish(1, a.data(), uint32_t(8 * (i % 3))));
    EXPECT_EQ(in.poll([](const Frame &) {}), 1u);
  }
}

TEST(SpscRing, HandlerThrows) {
  SpscRing ring("book", 256);
  auto out = ring.addPublisher("feed");
  auto in = ring.addSubscriber("strategy");
  ring.start();
  for (uint64_t i = 0; i < 3; ++i) {
    ASSERT_TRUE(out.tryPublish(1, i));
  }
  std::vector<uint64_t> got;
  EXPECT_THROW(in.poll([&](const Frame &f) {
    got.push_back(f.as<uint64_t>());
    if (f.as<uint64_t>() == 1) {
      throw std::runtime_error("bad frame");
    }
  }),
               std::runtime_error);
  EXPECT_EQ(in.poll([&](const Frame &f) { got.push_back(f.as<uint64_t>()); }), 1u)
      << "the frame that threw is consumed";
  EXPECT_EQ(got, (std::vector<uint64_t>{0, 1, 2}));
}

TEST(SpscRing, Threads) {
  SpscRing ring("book", 1024);
  auto out = ring.addPublisher("feed");
  auto in = ring.addSubscriber("strategy");
  ring.start();
  const uint64_t count = Iterations * 4;
  std::thread producer([&] {
    uint64_t words[8];
    for (uint64_t i = 0; i < count; ++i) {
      // 1 to 8 words, each holding the sequence: the consumer checks every byte it gets
      const uint32_t n = uint32_t(i % 8) + 1;
      std::fill(words, words + n, i);
      out.publish(uint32_t(n), words, n * 8);
    }
  });
  uint64_t expected = 0, bad = 0;
  while (expected < count) {
    in.poll([&](const Frame &f) {
      const auto *words = static_cast<const uint64_t *>(f.data);
      bad += f.type != expected % 8 + 1 || f.size != f.type * 8;
      for (uint32_t k = 0; k < f.size / 8; ++k) {
        bad += words[k] != expected;
      }
      ++expected;
    });
  }
  producer.join();
  EXPECT_EQ(bad, 0u);
  EXPECT_TRUE(in.empty());
}

TEST(SpscRing, Batches) {
  SpscRing ring("book", 1024);
  auto out = ring.addPublisher("feed");
  auto in = ring.addSubscriber("strategy");
  ring.start();
  for (uint64_t i = 0; i < 5; ++i) {
    out.publish(1, i);
  }
  std::vector<uint64_t> seen;
  const auto handler = [&](const Frame &frame) { seen.push_back(frame.as<uint64_t>()); };
  EXPECT_EQ(in.poll(handler, 2), 2u) << "a batch of 2";
  EXPECT_EQ(in.poll(handler, 0), 3u) << "0: all pending";
  EXPECT_EQ(in.poll(handler), 0u);
  EXPECT_EQ(seen, (std::vector<uint64_t>{0, 1, 2, 3, 4}));
}
