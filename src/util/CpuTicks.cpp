#include "native/util/CpuTicks.hpp"

#include <cmath>
#include <thread>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if (defined(__x86_64__) || defined(__i386__)) && !defined(_MSC_VER)
#include <cpuid.h>
#endif

namespace native::util {

namespace {

uint64_t steadyNanos() {
  return uint64_t(
      std::chrono::duration_cast<NanoDuration>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// The ticks in a second, against steady_clock: two reads of the counter around each read of the clock, so the error
/// is that of one pair of reads over 10 ms
double measureTicksPerSecond() {
  const auto sample = [](uint64_t &ticks, uint64_t &nanos) {
    const uint64_t before = cpuTicks();
    nanos = steadyNanos();
    ticks = before + (cpuTicks() - before) / 2;
  };
  uint64_t ticks0, nanos0, ticks1, nanos1;
  sample(ticks0, nanos0);
  const uint64_t end = nanos0 + 10'000'000;
  do {
    std::this_thread::yield();
    sample(ticks1, nanos1);
  } while (nanos1 < end);
  return double(ticks1 - ticks0) * 1e9 / double(nanos1 - nanos0);
}

double systemTicksPerSecond() {
#if defined(__aarch64__)
  uint64_t frequency;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
  if (frequency != 0) {
    return double(frequency);
  }
#elif defined(__APPLE__) && (defined(__x86_64__) || defined(__i386__))
  uint64_t frequency = 0;
  size_t size = sizeof(frequency);
  if (sysctlbyname("machdep.tsc.frequency", &frequency, &size, nullptr, 0) == 0 && frequency != 0) {
    return double(frequency);
  }
#elif !defined(__x86_64__) && !defined(__i386__) && !defined(_M_X64) && !defined(_M_IX86)
  return 1e9; // steady_clock in nanoseconds
#endif
  return measureTicksPerSecond();
}

} // namespace

double cpuTicksPerSecond() {
  static const double perSecond = systemTicksPerSecond();
  return perSecond;
}

bool cpuTicksInvariant() {
#if (defined(__x86_64__) || defined(__i386__)) && !defined(_MSC_VER)
  unsigned eax, ebx, ecx, edx;
  if (__get_cpuid(0x80000007, &eax, &ebx, &ecx, &edx) == 0) {
    return false;
  }
  return (edx & (1u << 8)) != 0;
#else
  return true;
#endif
}

const char *cpuTicksSource() {
#if defined(__x86_64__) || defined(__i386__) || (defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86)))
  return "rdtsc";
#elif defined(__aarch64__)
  return "cntvct_el0";
#else
  return "steady_clock";
#endif
}

NanoDuration ticksToDuration(uint64_t ticks) {
  static const double nanosPerTick = 1e9 / cpuTicksPerSecond();
  return NanoDuration(int64_t(std::llround(double(ticks) * nanosPerTick)));
}

} // namespace native::util
