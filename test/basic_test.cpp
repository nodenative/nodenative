#include "native/native.hpp"
#include "gtest/gtest.h"

TEST(TestGTest, EqConstInt) { EXPECT_EQ(1, 1); }

TEST(TestGTest, EqConstDouble) { EXPECT_EQ(1.0, 1.0); }

#ifndef _WIN32
#include <csignal>

// A write to a socket closed by the peer must fail with EPIPE instead of ending the process (Linux)
TEST(LoopTest, IgnoresSigpipe) {
  std::shared_ptr<native::Loop> loop = native::Loop::Create();
  struct sigaction current {};
  ASSERT_EQ(0, sigaction(SIGPIPE, nullptr, &current));
  EXPECT_EQ(SIG_IGN, current.sa_handler);
}
#endif
