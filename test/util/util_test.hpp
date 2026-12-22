#pragma once

#include <chrono>
#include <thread>

namespace native::util::test {

// Fewer iterations under the sanitizers: they make every atomic operation slow.
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
inline constexpr int Iterations = 2000;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
inline constexpr int Iterations = 2000;
#else
inline constexpr int Iterations = 50000;
#endif
#else
inline constexpr int Iterations = 50000;
#endif

// Spins until the condition holds; false after 10 seconds instead of hanging.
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

} // namespace native::util::test
