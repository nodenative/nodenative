#pragma once

#include "NanoTime.hpp"

#include <chrono>
#include <cstdint>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace native::util {

/// The fastest clock of the CPU, for measuring short durations: the time stamp counter (rdtsc) on x86-64, the virtual
/// counter (cntvct_el0) on arm64, else steady_clock in nanoseconds. A read costs about 6 ns on an x86-64 of 2019
/// (steady_clock: 37 ns, mach_absolute_time: 15 ns). The ticks count at a fixed rate (cpuTicksPerSecond()), whatever
/// the frequency of the core, if the CPU has an invariant TSC (all x86-64 since 2008, see cpuTicksInvariant()), and the
/// cores share it: a difference of two reads on two threads is a duration.
///
/// Not ordered with the instructions around it: the CPU may read it a few cycles early or late, which matters only for
/// durations of a few nanoseconds.
inline uint64_t cpuTicks() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  return __builtin_ia32_rdtsc();
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
  return __rdtsc();
#elif defined(__aarch64__)
  uint64_t ticks;
  asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
  return ticks;
#else
  return uint64_t(
      std::chrono::duration_cast<NanoDuration>(std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

/// The ticks of cpuTicks() in a second: from the system (macOS: machdep.tsc.frequency, arm64: cntfrq_el0), or measured
/// once against steady_clock, for 10 ms, at the first call (Linux on x86-64): call it at the start.
double cpuTicksPerSecond();

/// Whether the ticks count at a fixed rate on every core: false only on an x86 without an invariant TSC
bool cpuTicksInvariant();

/// "rdtsc", "cntvct_el0" or "steady_clock"
const char *cpuTicksSource();

/// Ticks to a duration, with the rate of cpuTicksPerSecond()
NanoDuration ticksToDuration(uint64_t ticks);

} // namespace native::util
