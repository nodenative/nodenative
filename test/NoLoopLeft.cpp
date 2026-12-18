#include <gtest/gtest.h>
#include <native/native.hpp>

namespace {

/// Fails a test that leaves the loop of its thread alive. A handle that is not closed (a server, a socket, a timer)
/// and its loop keep each other, so nothing of the test is freed. LeakSanitizer doesn't see it when the test runs
/// alone: the loop stays reachable from the weak pointer of the current loop. This check works on all platforms.
class NoLoopLeft : public ::testing::EmptyTestEventListener {
  void OnTestEnd(const ::testing::TestInfo &) override {
    EXPECT_FALSE(native::Loop::GetInstance())
        << "the loop is still alive after the test: close its handles and run it until they are closed";
  }
};

const bool registered = [] {
  ::testing::TestEventListeners &listeners = ::testing::UnitTest::GetInstance()->listeners();
  // Before the printer, so that the failure is printed with the test
  ::testing::TestEventListener *printer = listeners.Release(listeners.default_result_printer());
  listeners.Append(new NoLoopLeft);
  if (printer != nullptr) {
    listeners.Append(printer);
  }
  return true;
}();

} // namespace
