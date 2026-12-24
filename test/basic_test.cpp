#include "native/native.hpp"
#include "gtest/gtest.h"

#include <chrono>
#include <functional>
#include <thread>

TEST(TestGTest, EqConstInt) { EXPECT_EQ(1, 1); }

TEST(TestGTest, EqConstDouble) { EXPECT_EQ(1.0, 1.0); }

#ifndef _WIN32
#include <csignal>

// A write to a socket closed by the peer must fail with EPIPE instead of ending the process (Linux)
TEST(LoopTest, IgnoresSigpipe) {
  std::shared_ptr<native::Loop> loop = native::Loop::Create();
  struct sigaction current{};
  ASSERT_EQ(0, sigaction(SIGPIPE, nullptr, &current));
  EXPECT_EQ(SIG_IGN, current.sa_handler);
}
#endif

namespace {

/// run_nowait() until done() or a second passed, without sleeping
bool runUntil(const std::shared_ptr<native::Loop> &loop, const std::function<bool()> &done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  while (!done()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    loop->run_nowait();
  }
  return true;
}

} // namespace

// run_nowait() runs what is ready. On macOS it first checks that the loop has something, without libuv's poll: each
// kind of event must still be seen
TEST(LoopTest, RunNowaitRunsWhatIsReady) {
  std::shared_ptr<native::Loop> loop = native::Loop::Create();
  int count = 0;
  const auto increment = [](uv_timer_t *timer) { ++*static_cast<int *>(timer->data); };

  uv_timer_t due;
  uv_timer_init(loop->get(), &due);
  due.data = &count;
  uv_timer_start(&due, increment, 0, 0);
  loop->run_nowait();
  EXPECT_EQ(count, 1) << "a timer due now";

  // libuv's timers are not in its kqueue: only the time says that this one is due
  uv_timer_start(&due, increment, 5, 0);
  EXPECT_TRUE(runUntil(loop, [&] { return count == 2; })) << "a timer due later";

  bool posted = false;
  std::thread([&] { loop->post([&posted] { posted = true; }); }).join();
  EXPECT_TRUE(runUntil(loop, [&] { return posted; })) << "a task from another thread";

  // A socket that becomes readable after the loop registered it
  struct Receiver {
    uv_udp_t udp;
    int received = 0;
  } receiver;
  uv_udp_init(loop->get(), &receiver.udp);
  receiver.udp.data = &receiver;
  sockaddr_in address{};
  uv_ip4_addr("127.0.0.1", 0, &address);
  ASSERT_EQ(uv_udp_bind(&receiver.udp, reinterpret_cast<const sockaddr *>(&address), 0), 0);
  int size = sizeof(address);
  ASSERT_EQ(uv_udp_getsockname(&receiver.udp, reinterpret_cast<sockaddr *>(&address), &size), 0);
  uv_udp_recv_start(
      &receiver.udp,
      [](uv_handle_t *, size_t, uv_buf_t *buf) {
        static char data[64];
        *buf = uv_buf_init(data, sizeof(data));
      },
      [](uv_udp_t *udp, ssize_t read, const uv_buf_t *, const sockaddr *, unsigned) {
        static_cast<Receiver *>(udp->data)->received += read > 0;
      });
  loop->run_nowait();
  uv_udp_t sender;
  uv_udp_init(loop->get(), &sender);
  char text[] = "x";
  uv_buf_t buf = uv_buf_init(text, 1);
  ASSERT_EQ(uv_udp_try_send(&sender, &buf, 1, reinterpret_cast<const sockaddr *>(&address)), 1);
  EXPECT_TRUE(runUntil(loop, [&] { return receiver.received == 1; })) << "a packet";

  int closed = 0;
  const auto onClose = [](uv_handle_t *handle) { ++*static_cast<int *>(handle->data); };
  due.data = &closed;
  receiver.udp.data = &closed;
  sender.data = &closed;
  uv_close(reinterpret_cast<uv_handle_t *>(&due), onClose);
  uv_close(reinterpret_cast<uv_handle_t *>(&receiver.udp), onClose);
  uv_close(reinterpret_cast<uv_handle_t *>(&sender), onClose);
  EXPECT_TRUE(runUntil(loop, [&] { return closed == 3; })) << "handles closing";
}
