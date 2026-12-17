#include "gtest/gtest.h"
#include <native/native.hpp>

using namespace native;

namespace {

Future<int> add(std::shared_ptr<Loop> loop, int a, int b) {
  co_await delay(loop, 1);
  co_return a + b;
}

Future<void> fail(std::shared_ptr<Loop> loop) {
  co_await delay(loop, 1);
  throw std::runtime_error("failed");
}

} /* namespace */

TEST(Coroutine, ReturnsValue) {
  std::shared_ptr<Loop> loop = Loop::Create();
  int result = 0;
  [](std::shared_ptr<Loop> loop, int &result) -> Future<void> {
    result = co_await add(loop, 1, 2);
    result += co_await add(loop, 3, 4);
  }(loop, result);
  loop->run();
  EXPECT_EQ(result, 10);
}

TEST(Coroutine, ReadyFutureDoesNotSuspend) {
  std::shared_ptr<Loop> loop = Loop::Create();
  int result = 0;
  [](std::shared_ptr<Loop> loop, int &result) -> Future<void> {
    result = co_await Promise<int>::Resolve(loop, 5);
  }(loop, result);
  EXPECT_EQ(result, 5); // the loop was not started
}

TEST(Coroutine, ExceptionRejectsFuture) {
  std::shared_ptr<Loop> loop = Loop::Create();
  std::string fromFuture, fromAwait;
  fail(loop).error([&fromFuture](const FutureError &e) { fromFuture = e.message(); });
  [](std::shared_ptr<Loop> loop, std::string &message) -> Future<void> {
    try {
      co_await fail(loop);
    } catch (const FutureError &e) {
      message = e.message();
    }
  }(loop, fromAwait);
  loop->run();
  EXPECT_EQ(fromFuture, "failed");
  EXPECT_EQ(fromAwait, "failed");
}

TEST(Coroutine, WorkerResumesOnLoopThread) {
  std::shared_ptr<Loop> loop = Loop::Create();
  std::thread::id workerId, resumedId;
  [](std::shared_ptr<Loop> loop, std::thread::id &workerId, std::thread::id &resumedId) -> Future<void> {
    workerId = co_await worker(loop, []() -> std::thread::id { return std::this_thread::get_id(); });
    resumedId = std::this_thread::get_id();
  }(loop, workerId, resumedId);
  loop->run();
  EXPECT_NE(workerId, std::this_thread::get_id());
  EXPECT_EQ(resumedId, std::this_thread::get_id());
}

TEST(Coroutine, ThenReturnsCoroutine) {
  std::shared_ptr<Loop> loop = Loop::Create();
  int result = 0;
  const int offset = 10;
  delay(loop, 1)
      .then([loop, offset]() -> Future<int> {
        const int value = co_await add(loop, 1, 2);
        co_return value + offset;
      })
      .then([&result](int value) { result = value; });
  loop->run();
  EXPECT_EQ(result, 13);
}

TEST(LoopTest, PostFromManyThreads) {
  std::shared_ptr<Loop> loop = Loop::Create();
  const int threads = 4, count = 5000;
  int called = 0;
  std::shared_ptr<Timer> keepAlive = Timer::Create(loop, []() {});
  keepAlive->start(10000, 10000);
  std::vector<std::thread> pool;
  for (int i = 0; i < threads; ++i) {
    pool.emplace_back([loop, &called, &keepAlive]() {
      for (int j = 0; j < count; ++j) {
        async(loop, [&called, &keepAlive]() {
          if (++called == threads * count) {
            keepAlive->close();
          }
        });
      }
    });
  }
  loop->run();
  for (std::thread &thread : pool) {
    thread.join();
  }
  EXPECT_EQ(called, threads * count);
}
