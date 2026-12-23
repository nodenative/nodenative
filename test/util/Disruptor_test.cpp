#include <gtest/gtest.h>
#include <native/util/Disruptor.hpp>

#include "util_test.hpp"

#include <latch>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace native::util;
using native::util::test::Iterations;

TEST(Disruptor, Modes) {
  {
    Disruptor ring("book", 8, 32);
    ring.addPublisher("feed");
    auto in = ring.addSubscriber("strategy");
    ring.start();
    EXPECT_EQ(ring.usesSpsc(), bool(NNATIVE_DISRUPTOR_SPSC)) << "1 publisher, 1 subscriber: slots, unless built so";
    EXPECT_FALSE(ring.usesCas());
  }
  {
    Disruptor ring("book", 8, 32);
    ring.addPublisher("feed");
    auto strategy = ring.addSubscriber("strategy");
    auto risk = ring.addSubscriber("risk");
    ring.start();
    EXPECT_FALSE(ring.usesSpsc());
    EXPECT_FALSE(ring.usesCas()) << "one publisher needs no CAS";
    EXPECT_EQ(ring.describe(), "disruptor book: publishers feed; subscribers strategy, risk");
  }
  {
    Disruptor ring("book", 5, 32);
    EXPECT_EQ(ring.slots(), 8u);
    ring.addPublisher("feed");
    ring.addPublisher("replay");
    EXPECT_THROW(ring.addPublisher("feed"), std::logic_error) << "two publishers named feed";
    auto in = ring.addSubscriber("strategy");
    ring.start();
    EXPECT_FALSE(ring.usesSpsc());
    EXPECT_TRUE(ring.usesCas());
    EXPECT_THROW(ring.addPublisher("late"), std::logic_error);
  }
  EXPECT_THROW(Disruptor("book", 8, 0), std::logic_error);
}

// Every subscriber sees every frame; the slowest one holds the publisher back.
TEST(Disruptor, Subscribers) {
  for (int publishers : {1, 2}) {
    Disruptor ring("book", 4, 16);
    std::vector<Disruptor::Publisher> outs;
    for (int p = 0; p < publishers; ++p) {
      outs.push_back(ring.addPublisher("feed" + std::to_string(p)));
    }
    auto fast = ring.addSubscriber("fast");
    auto slow = ring.addSubscriber("slow");
    ring.start();
    for (uint64_t i = 0; i < 4; ++i) {
      EXPECT_TRUE(outs[i % publishers].tryPublish(1, i));
    }
    EXPECT_EQ(outs[0].tryClaim(1, 8), nullptr) << "full";
    std::vector<uint64_t> got;
    EXPECT_EQ(fast.poll([&](const Frame &f) { got.push_back(f.as<uint64_t>()); }), 4u);
    EXPECT_TRUE(fast.empty());
    EXPECT_FALSE(outs[0].tryPublish(1, uint64_t(4))) << "still full: slow didn't read";
    EXPECT_EQ(slow.poll([&](const Frame &f) { got.push_back(f.as<uint64_t>()); }, 1), 1u);
    EXPECT_TRUE(outs[0].tryPublish(1, uint64_t(4))) << "one slot free";
    EXPECT_FALSE(outs[0].tryPublish(1, uint64_t(5)));
    EXPECT_EQ(slow.poll([&](const Frame &f) { got.push_back(f.as<uint64_t>()); }), 4u);
    EXPECT_EQ(fast.poll([&](const Frame &f) { got.push_back(f.as<uint64_t>()); }), 1u);
    EXPECT_EQ(got, (std::vector<uint64_t>{0, 1, 2, 3, 0, 1, 2, 3, 4, 4}));
    EXPECT_THROW(outs[0].tryClaim(1, 17), std::length_error);
  }
}

// Publishers and subscribers on their own threads: each subscriber gets all the frames of each publisher, in the
// order they were published.
TEST(Disruptor, Threads) {
  for (auto [publishers, subscribers] : {std::pair{1, 1}, {1, 3}, {3, 1}, {3, 3}}) {
    SCOPED_TRACE(std::to_string(publishers) + " publishers, " + std::to_string(subscribers) + " subscribers");
    Disruptor ring("book", 64, 24);
    std::vector<Disruptor::Publisher> outs;
    std::vector<Disruptor::Subscriber> ins;
    for (int p = 0; p < publishers; ++p) {
      outs.push_back(ring.addPublisher("feed" + std::to_string(p)));
    }
    for (int s = 0; s < subscribers; ++s) {
      ins.push_back(ring.addSubscriber("reader" + std::to_string(s)));
    }
    ring.start();
    const uint64_t perPublisher = Iterations;
    std::latch go(publishers + subscribers);
    std::vector<uint64_t> bad(subscribers, 0);
    std::vector<std::thread> threads;
    for (int p = 0; p < publishers; ++p) {
      threads.emplace_back([&, p] {
        go.arrive_and_wait();
        for (uint64_t i = 0; i < perPublisher; ++i) {
          const uint64_t frame[3] = {i, i * 3, i * 7};
          outs[p].publish(uint32_t(p), frame, sizeof(frame));
        }
      });
    }
    for (int s = 0; s < subscribers; ++s) {
      threads.emplace_back([&, s] {
        go.arrive_and_wait();
        std::vector<uint64_t> next(publishers, 0);
        uint64_t received = 0;
        while (received < perPublisher * publishers) {
          received += ins[s].poll([&](const Frame &f) {
            const auto *words = static_cast<const uint64_t *>(f.data);
            uint64_t &expected = next[f.type];
            bad[s] += f.size != 24 || words[0] != expected || words[1] != expected * 3 || words[2] != expected * 7;
            ++expected;
          });
        }
      });
    }
    for (auto &t : threads) {
      t.join();
    }
    for (int s = 0; s < subscribers; ++s) {
      EXPECT_EQ(bad[s], 0u);
      EXPECT_TRUE(ins[s].empty());
    }
  }
}

// The destructor of a subscriber removes it: before start() it doesn't count, after start() nobody waits for it.
TEST(Disruptor, RemoveSubscribers) {
  {
    Disruptor ring("book", 4, 16);
    auto out = ring.addPublisher("feed");
    auto in = ring.addSubscriber("strategy");
    {
      auto gone = ring.addSubscriber("risk");
      EXPECT_EQ(ring.subscriberCount(), 2u);
    }
    EXPECT_EQ(ring.subscribers(), std::vector<std::string>{"strategy"});
    auto again = ring.addSubscriber("risk");
    again.reset();
    ring.start();
    EXPECT_EQ(ring.usesSpsc(), bool(NNATIVE_DISRUPTOR_SPSC)) << "one subscriber left";
    for (uint64_t i = 0; out.tryPublish(1, i); ++i) {
    }
    in.reset();
    EXPECT_EQ(ring.subscriberCount(), 0u);
    for (uint64_t i = 0; i < 100; ++i) {
      EXPECT_TRUE(out.tryPublish(1, i)) << "no subscriber: frames are dropped";
    }
  }
  for (int publishers : {1, 2}) {
    Disruptor ring("book", 4, 16);
    std::vector<Disruptor::Publisher> outs;
    for (int p = 0; p < publishers; ++p) {
      outs.push_back(ring.addPublisher("feed" + std::to_string(p)));
    }
    auto fast = ring.addSubscriber("fast");
    auto slow = ring.addSubscriber("slow");
    auto removed = ring.addSubscriber("removed");
    removed.reset();
    ring.start();
    EXPECT_FALSE(ring.usesSpsc());
    for (uint64_t i = 0; i < 4; ++i) {
      EXPECT_TRUE(outs[0].tryPublish(1, i));
    }
    EXPECT_EQ(fast.poll([](const Frame &) {}), 4u);
    EXPECT_FALSE(outs[0].tryPublish(1, uint64_t(4))) << "slow holds the ring";
    slow.reset();
    EXPECT_EQ(ring.subscribers(), std::vector<std::string>{"fast"});
    uint64_t sum = 0;
    for (uint64_t i = 4; i < 100; ++i) {
      ASSERT_TRUE(outs[i % publishers].tryPublish(1, i));
      fast.poll([&](const Frame &f) { sum += f.as<uint64_t>(); });
    }
    EXPECT_EQ(sum, 99u * 100 / 2 - 6);
    fast.reset();
    for (uint64_t i = 0; i < 100; ++i) {
      EXPECT_TRUE(outs[0].tryPublish(1, i)) << "no subscriber: frames are dropped";
    }
  }
}

TEST(Disruptor, Batches) {
  for (int subscribers : {1, 2}) { // 1 subscriber: an SpscRing when built with NNATIVE_DISRUPTOR_SPSC
    SCOPED_TRACE(std::to_string(subscribers) + " subscribers");
    Disruptor ring("book", 8, 16);
    auto out = ring.addPublisher("feed");
    std::vector<Disruptor::Subscriber> ins;
    for (int s = 0; s < subscribers; ++s) {
      ins.push_back(ring.addSubscriber("s" + std::to_string(s)));
    }
    ring.start();
    for (uint64_t i = 0; i < 6; ++i) {
      out.publish(1, i);
    }
    for (auto &in : ins) {
      std::vector<uint64_t> seen;
      const auto handler = [&](const Frame &frame) { seen.push_back(frame.as<uint64_t>()); };
      EXPECT_EQ(in.poll(handler, 2), 2u) << "a batch of 2";
      EXPECT_EQ(in.poll(handler, 0), 4u) << "0: all pending";
      EXPECT_EQ(in.poll(handler), 0u);
      EXPECT_EQ(seen, (std::vector<uint64_t>{0, 1, 2, 3, 4, 5}));
    }
  }
}

TEST(Disruptor, FullAndSlowest) {
  for (int subscribers : {1, 2}) { // 1 subscriber: an SpscRing when built with NNATIVE_DISRUPTOR_SPSC
    SCOPED_TRACE(std::to_string(subscribers) + " subscribers");
    Disruptor ring("book", 2, 8);
    auto out = ring.addPublisher("feed");
    std::vector<Disruptor::Subscriber> ins;
    for (int s = 0; s < subscribers; ++s) {
      ins.push_back(ring.addSubscriber(s == 0 ? "fast" : "slow"));
    }
    ring.start();
    uint64_t published = 0;
    while (out.tryPublish(1, published)) {
      ++published;
    }
    EXPECT_GE(published, 1u);
    const auto handler = [](const Frame &) {};
    ins[0].poll(handler);
    EXPECT_EQ(ring.slowestSubscriber(), subscribers == 1 ? "fast" : "slow");
    std::thread publisher([&] { out.publish(1, published); }); // waits for slow, then publishes
    if (subscribers == 2) {
      ins[1].poll(handler);
    }
    publisher.join();
    uint64_t last = 0;
    EXPECT_GE(ins[0].poll([&](const Frame &frame) { last = frame.as<uint64_t>(); }), 1u);
    EXPECT_EQ(last, published);
    ins.clear();
    EXPECT_EQ(ring.slowestSubscriber(), "") << "no subscriber left";
  }
}
