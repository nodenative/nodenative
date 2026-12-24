#include <gtest/gtest.h>
#include <native/util/ThreadAffinity.hpp>

#include <algorithm>
#include <atomic>
#include <thread>

using namespace native::util;

TEST(ThreadAffinity, CpuCount) {
  EXPECT_GE(cpuCount(), 1u);
  auto cpus = threadAffinity();
  ASSERT_FALSE(cpus.empty());
  EXPECT_TRUE(std::is_sorted(cpus.begin(), cpus.end()));
}

TEST(ThreadAffinity, Pin) {
  EXPECT_EQ(pinThread(cpuCount()), std::errc::invalid_argument) << "a CPU that doesn't exist";
  EXPECT_EQ(pinThread(std::span<const unsigned>{}), std::errc::invalid_argument);

  // Pin a new thread, so that the test thread stays free
  const unsigned cpu = threadAffinity().back();
  std::error_code result;
  int ranOn = -2;
  std::vector<unsigned> affinity;
  std::thread thread([&] {
    setThreadName("nn.pinned");
    result = pinThread(cpu);
    ranOn = currentCpu();
    affinity = threadAffinity();
  });
  thread.join();
#if defined(__linux__) || defined(_WIN32)
  EXPECT_FALSE(result) << result.message();
  EXPECT_EQ(ranOn, int(cpu));
  EXPECT_EQ(affinity, std::vector<unsigned>{cpu});
#else
  EXPECT_EQ(result, std::errc::not_supported);
  EXPECT_EQ(ranOn, -1);
  EXPECT_EQ(affinity.size(), cpuCount());
#endif
}

TEST(ThreadAffinity, PinOtherThread) {
  std::atomic<bool> stop{false};
  std::thread thread([&] {
    while (!stop) {
      std::this_thread::yield();
    }
  });
  const unsigned cpus[] = {0};
  auto result = pinThread(thread, cpus);
  stop = true;
  thread.join();
#if defined(__linux__) || defined(_WIN32)
  if (threadAffinity().front() == 0) {
    EXPECT_FALSE(result) << result.message();
  }
#else
  EXPECT_EQ(result, std::errc::not_supported);
#endif
}
