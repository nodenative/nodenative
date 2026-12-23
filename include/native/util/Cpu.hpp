#pragma once

#include <atomic>
#include <cstddef>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

// Inlines a function also where the compiler would call it (clang at -O2): for a hot function whose call costs a
// noticeable part of its body. GCC and clang refuse to compile a call they can't inline; MSVC takes it as a strong
// hint.
#if defined(_MSC_VER) && !defined(__clang__)
#define NN_ALWAYS_INLINE __forceinline
#else
#define NN_ALWAYS_INLINE [[gnu::always_inline]] inline
#endif

namespace native::util {

// Size of the block that caches move between cores. Put locks or counters that different threads write at this
// alignment (alignas(CacheLineSize)), or they slow each other down (false sharing). Apple's arm64 chips use 128.
#if defined(__APPLE__) && defined(__aarch64__)
inline constexpr std::size_t CacheLineSize = 128;
#else
inline constexpr std::size_t CacheLineSize = 64;
#endif

// Tells the CPU that this thread is waiting in a loop: it saves power, gives the other hardware thread of the core
// its resources, and avoids the pipeline flush when the awaited value changes.
inline void cpuRelax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
  _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
  asm volatile("yield" ::: "memory");
#else
  std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Backoff of a waiting loop: 1, 2, 4 ... MaxPauses pause instructions, then, after YieldAfter rounds, it gives the
// CPU to another thread. Without the yield, more spinning threads than cores wait for a holder that doesn't run.
class SpinWait {
public:
  static constexpr unsigned MaxPauses = 64;
  static constexpr unsigned YieldAfter = 16;

  void wait() noexcept {
    if (_round >= YieldAfter) {
      std::this_thread::yield();
      return;
    }
    for (unsigned i = 0; i < _pauses; ++i) {
      cpuRelax();
    }
    if (_pauses < MaxPauses) {
      _pauses *= 2;
    }
    ++_round;
  }

  void reset() noexcept {
    _pauses = 1;
    _round = 0;
  }

  bool yielding() const noexcept { return _round >= YieldAfter; }

private:
  unsigned _pauses = 1;
  unsigned _round = 0;
};

} // namespace native::util
