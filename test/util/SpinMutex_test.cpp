#include <gtest/gtest.h>
#include <native/util/SpinMutex.hpp>

#include <atomic>
#include <latch>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

using namespace native::util;

namespace {

// Fewer iterations under the sanitizers: they make every atomic operation slow.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr int Iterations = 2000;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr int Iterations = 2000;
#else
constexpr int Iterations = 50000;
#endif
#else
constexpr int Iterations = 50000;
#endif

constexpr int Threads = 4;

template <class F> void runThreads(int count, F f) {
  std::vector<std::thread> threads;
  for (int i = 0; i < count; ++i) {
    threads.emplace_back(f, i);
  }
  for (auto &t : threads) {
    t.join();
  }
}

// Spins until the condition holds; fails the test after a few seconds instead of hanging.
template <class F> bool eventually(F condition) {
  auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

} // namespace

static_assert(sizeof(SpinMutex) == 1);
static_assert(sizeof(SpinMutexRW) == 8);

TEST(SpinMutex, TryLock) {
  SpinMutex m;
  EXPECT_FALSE(m.isLocked());
  EXPECT_TRUE(m.try_lock());
  EXPECT_TRUE(m.isLocked());
  EXPECT_FALSE(m.try_lock()) << "not recursive";
  m.unlock();
  EXPECT_FALSE(m.isLocked());
  {
    std::lock_guard guard(m);
    EXPECT_TRUE(m.isLocked());
  }
  EXPECT_FALSE(m.isLocked());
}

TEST(SpinMutex, Counter) {
  SpinMutex m;
  long counter = 0; // not atomic: only the lock protects it, ThreadSanitizer checks that
  runThreads(Threads, [&](int) {
    for (int i = 0; i < Iterations; ++i) {
      std::scoped_lock lock(m);
      ++counter;
    }
  });
  EXPECT_EQ(counter, long(Threads) * Iterations);
}

TEST(SpinMutex, WaiterGetsTheLock) {
  SpinMutex m;
  m.lock();
  std::atomic<bool> started{false}, locked{false};
  std::thread waiter([&] {
    started = true;
    std::lock_guard guard(m);
    locked = true;
  });
  ASSERT_TRUE(eventually([&] { return started.load(); }));
  std::this_thread::sleep_for(std::chrono::milliseconds(20)); // long enough to reach the yields
  EXPECT_FALSE(locked);
  m.unlock();
  waiter.join();
  EXPECT_TRUE(locked);
  EXPECT_FALSE(m.isLocked());
}

TEST(SpinMutex, SpinWait) {
  SpinWait spin;
  for (unsigned i = 0; i < SpinWait::YieldAfter; ++i) {
    EXPECT_FALSE(spin.yielding());
    spin.wait();
  }
  EXPECT_TRUE(spin.yielding());
  spin.reset();
  EXPECT_FALSE(spin.yielding());
}

TEST(SpinMutexRW, TryLock) {
  SpinMutexRW m;
  EXPECT_TRUE(m.try_lock_shared());
  EXPECT_TRUE(m.try_lock_shared()) << "readers share the lock";
  EXPECT_EQ(m.readers(), 2u);
  EXPECT_FALSE(m.try_lock()) << "no writer while there are readers";
  EXPECT_FALSE(m.isLocked()) << "a failed try_lock leaves no trace";
  m.unlock_shared();
  m.unlock_shared();
  EXPECT_EQ(m.readers(), 0u);

  EXPECT_TRUE(m.try_lock());
  EXPECT_TRUE(m.isLocked());
  EXPECT_FALSE(m.try_lock());
  EXPECT_FALSE(m.try_lock_shared()) << "no reader while there is a writer";
  EXPECT_EQ(m.readers(), 0u) << "a failed try_lock_shared leaves no trace";
  m.unlock();

  {
    std::shared_lock reader(m);
    EXPECT_EQ(m.readers(), 1u);
  }
  {
    std::unique_lock writer(m);
    EXPECT_TRUE(m.isLocked());
  }
  EXPECT_FALSE(m.isLocked());
  EXPECT_EQ(m.readers(), 0u);
}

TEST(SpinMutexRW, WritersGoFirst) {
  SpinMutexRW m;
  m.lock_shared();
  std::atomic<bool> written{false};
  std::thread writer([&] {
    std::lock_guard guard(m);
    written = true;
  });
  // The writer took the SpinMutex and waits for the reader to leave
  ASSERT_TRUE(eventually([&] { return m.isLocked(); }));
  EXPECT_FALSE(written);
  EXPECT_FALSE(m.try_lock_shared()) << "a waiting writer stops new readers";
  EXPECT_EQ(m.readers(), 1u);
  m.unlock_shared();
  writer.join();
  EXPECT_TRUE(written);
  EXPECT_TRUE(m.try_lock_shared());
  m.unlock_shared();
}

TEST(SpinMutexRW, ReadersSeeWholeWrites) {
  SpinMutexRW m;
  // Not atomic: only the lock protects them. A writer changes both; a reader must never see one changed without the
  // other.
  long a = 0, b = 0;
  std::atomic<long> reads{0}, torn{0};
  std::atomic<int> writersLeft{2};
  std::latch start(2 + Threads);

  std::vector<std::thread> threads;
  for (int w = 0; w < 2; ++w) {
    threads.emplace_back([&] {
      start.arrive_and_wait();
      for (int i = 0; i < Iterations / 4; ++i) {
        std::lock_guard guard(m);
        ++a;
        ++b;
      }
      --writersLeft;
    });
  }
  for (int r = 0; r < Threads; ++r) {
    threads.emplace_back([&] {
      start.arrive_and_wait();
      do {
        std::shared_lock guard(m);
        if (a != b) {
          ++torn;
        }
        ++reads;
      } while (writersLeft > 0);
    });
  }
  for (auto &t : threads) {
    t.join();
  }
  EXPECT_EQ(a, 2L * (Iterations / 4));
  EXPECT_EQ(b, a);
  EXPECT_EQ(torn, 0);
  EXPECT_GE(reads, Threads);
  EXPECT_EQ(m.readers(), 0u);
  EXPECT_FALSE(m.isLocked());
}

TEST(SpinMutexRW, Writers) {
  SpinMutexRW m;
  long counter = 0;
  runThreads(Threads, [&](int id) {
    for (int i = 0; i < Iterations; ++i) {
      if ((i + id) % 4 == 0) {
        std::lock_guard guard(m);
        ++counter;
      } else {
        std::shared_lock guard(m);
        EXPECT_GE(counter, 0);
      }
    }
  });
  long writes = 0;
  for (int id = 0; id < Threads; ++id) {
    for (int i = 0; i < Iterations; ++i) {
      writes += (i + id) % 4 == 0;
    }
  }
  EXPECT_EQ(counter, writes);
}
