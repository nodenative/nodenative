#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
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

class SpinMutexRW;

// A mutex that waits by spinning instead of sleeping in the kernel: lock and unlock are one atomic instruction each,
// and a thread that waits starts the moment the lock is free. Use it for short critical sections between threads
// that run on their own cores. A holder that is descheduled makes the others spin (they yield after a while), so
// never wait for I/O, allocate much or call unknown code while holding it.
//
// Not fair and not recursive. One byte: give it its own cache line (alignas(CacheLineSize)) if other threads write
// next to it. Meets Lockable: works with std::lock_guard, std::unique_lock and std::scoped_lock.
class SpinMutex {
public:
  SpinMutex() noexcept = default;
  SpinMutex(const SpinMutex &) = delete;
  SpinMutex &operator=(const SpinMutex &) = delete;

  void lock() noexcept { acquire<std::memory_order_acquire>(); }

  bool try_lock() noexcept { return tryAcquire<std::memory_order_acquire>(); }

  void unlock() noexcept { _locked.store(false, std::memory_order_release); }

  // For checks and tests: the answer can be stale as soon as it is returned.
  bool isLocked() const noexcept { return _locked.load(std::memory_order_relaxed); }

private:
  friend class SpinMutexRW;

  template <std::memory_order Order> void acquire() noexcept {
    // The fast path is one exchange; only a contended lock enters the loop.
    if (!_locked.exchange(true, Order)) [[likely]] {
      return;
    }
    acquireSlow<Order>();
  }

  // Waits by reading: the cache line stays shared by the waiters until the holder writes it. An exchange in the loop
  // would take the line away from the holder on every iteration.
  template <std::memory_order Order> [[gnu::noinline]] void acquireSlow() noexcept {
    SpinWait spin;
    do {
      while (_locked.load(std::memory_order_relaxed)) {
        spin.wait();
      }
    } while (_locked.exchange(true, Order));
  }

  template <std::memory_order Order> bool tryAcquire() noexcept {
    return !_locked.load(std::memory_order_relaxed) && !_locked.exchange(true, Order);
  }

  std::atomic<bool> _locked{false};
};

// A readers-writer lock built on SpinMutex: one writer or many readers. Readers only increment and decrement a counter,
// so they don't wait for each other. A writer takes the SpinMutex, which also stops new readers, then waits until the
// readers that are in have left.
//
// Writers go first: while a writer holds or waits for the lock, new readers wait. A steady stream of writers can
// therefore starve the readers, never the other way around. Not recursive: a reader that takes the lock again while a
// writer waits deadlocks. Meets SharedLockable: works with std::shared_lock, and as a Lockable for writers.
class SpinMutexRW {
public:
  SpinMutexRW() noexcept = default;
  SpinMutexRW(const SpinMutexRW &) = delete;
  SpinMutexRW &operator=(const SpinMutexRW &) = delete;

  // Writer. The flag of the writer and the counter of the readers are used like Dekker's algorithm: each side writes
  // its own, then reads the other's. Only sequentially consistent operations promise that at least one side sees the
  // other, so both sides use them (an atomic_thread_fence would do too, but ThreadSanitizer doesn't understand fences).
  void lock() noexcept {
    _writer.acquire<std::memory_order_seq_cst>();
    waitForReaders();
  }

  bool try_lock() noexcept {
    if (!_writer.tryAcquire<std::memory_order_seq_cst>()) {
      return false;
    }
    if (_readers.load(std::memory_order_seq_cst) == 0) {
      return true;
    }
    _writer.unlock();
    return false;
  }

  void unlock() noexcept { _writer.unlock(); }

  // Reader
  void lock_shared() noexcept {
    if (try_lock_shared()) [[likely]] {
      return;
    }
    lockSharedSlow();
  }

  bool try_lock_shared() noexcept {
    if (_writer.isLocked()) {
      return false;
    }
    _readers.fetch_add(1, std::memory_order_seq_cst);
    // Reading false here synchronizes with the unlock() of the last writer: its writes are visible.
    if (!_writer._locked.load(std::memory_order_seq_cst)) [[likely]] {
      return true;
    }
    // A writer came in between: step back, it waits for the counter to reach 0.
    _readers.fetch_sub(1, std::memory_order_release);
    return false;
  }

  void unlock_shared() noexcept { _readers.fetch_sub(1, std::memory_order_release); }

  // For checks and tests: the answers can be stale as soon as they are returned.
  // True while a writer holds the lock or waits for the readers to leave.
  bool isLocked() const noexcept { return _writer.isLocked(); }
  std::uint32_t readers() const noexcept { return _readers.load(std::memory_order_relaxed); }

private:
  [[gnu::noinline]] void lockSharedSlow() noexcept {
    SpinWait spin;
    do {
      while (_writer.isLocked()) {
        spin.wait();
      }
    } while (!try_lock_shared());
  }

  void waitForReaders() noexcept {
    // Acquire, through the fetch_sub (release) of each reader: their reads are done before the writer writes.
    if (_readers.load(std::memory_order_seq_cst) == 0) [[likely]] {
      return;
    }
    SpinWait spin;
    while (_readers.load(std::memory_order_seq_cst) != 0) {
      spin.wait();
    }
  }

  SpinMutex _writer;
  std::atomic<std::uint32_t> _readers{0};
};

} // namespace native::util
