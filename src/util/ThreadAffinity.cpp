#include "native/util/ThreadAffinity.hpp"

#include <algorithm>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#if defined(__MINGW32__)
#include <pthread.h>
#endif
#else
#include <pthread.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <sched.h>
#endif

namespace native::util {

unsigned cpuCount() {
#if defined(_WIN32)
  long count = long(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
#else
  long count = ::sysconf(_SC_NPROCESSORS_ONLN);
#endif
  if (count < 1) {
    count = long(std::thread::hardware_concurrency());
  }
  return count < 1 ? 1u : unsigned(count);
}

namespace {

#if defined(_WIN32)
using NativeThread = HANDLE;

HANDLE self() { return GetCurrentThread(); }

HANDLE handleOf(std::thread &thread) {
#if defined(__MINGW32__)
  return pthread_gethandle(thread.native_handle()); // winpthreads: a pthread_t
#else
  return thread.native_handle();
#endif
}
#else
using NativeThread = pthread_t;

pthread_t self() { return ::pthread_self(); }

pthread_t handleOf(std::thread &thread) { return thread.native_handle(); }
#endif

std::error_code pin(NativeThread thread, std::span<const unsigned> cpus) {
  if (cpus.empty()) {
    return std::make_error_code(std::errc::invalid_argument);
  }
  const unsigned count = cpuCount();
  for (unsigned cpu : cpus) {
    if (cpu >= count) {
      return std::make_error_code(std::errc::invalid_argument);
    }
  }
#if defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  for (unsigned cpu : cpus) {
    if (cpu >= CPU_SETSIZE) {
      return std::make_error_code(std::errc::invalid_argument);
    }
    CPU_SET(cpu, &set);
  }
  if (int error = ::pthread_setaffinity_np(thread, sizeof(set), &set)) {
    return {error, std::system_category()};
  }
  return {};
#elif defined(_WIN32)
  // The CPUs of the first processor group: a mask of 64 bits
  DWORD_PTR mask = 0;
  for (unsigned cpu : cpus) {
    if (cpu >= 64) {
      return std::make_error_code(std::errc::not_supported);
    }
    mask |= DWORD_PTR(1) << cpu;
  }
  if (SetThreadAffinityMask(thread, mask) == 0) {
    return {int(GetLastError()), std::system_category()};
  }
  return {};
#else
  (void)thread;
  return std::make_error_code(std::errc::not_supported);
#endif
}

} // namespace

std::error_code pinThread(unsigned cpu) { return pin(self(), std::span(&cpu, 1)); }

std::error_code pinThread(std::span<const unsigned> cpus) { return pin(self(), cpus); }

std::error_code pinThread(std::thread &thread, unsigned cpu) { return pin(handleOf(thread), std::span(&cpu, 1)); }

std::error_code pinThread(std::thread &thread, std::span<const unsigned> cpus) { return pin(handleOf(thread), cpus); }

std::vector<unsigned> threadAffinity() {
  std::vector<unsigned> cpus;
#if defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  if (::pthread_getaffinity_np(::pthread_self(), sizeof(set), &set) == 0) {
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
      if (CPU_ISSET(cpu, &set)) {
        cpus.push_back(cpu);
      }
    }
    return cpus;
  }
#elif defined(_WIN32)
  GROUP_AFFINITY affinity{};
  if (GetThreadGroupAffinity(GetCurrentThread(), &affinity) && affinity.Group == 0) {
    for (unsigned cpu = 0; cpu < 64; ++cpu) {
      if (affinity.Mask & (KAFFINITY(1) << cpu)) {
        cpus.push_back(cpu);
      }
    }
    return cpus;
  }
#endif
  for (unsigned cpu = 0, count = cpuCount(); cpu < count; ++cpu) {
    cpus.push_back(cpu);
  }
  return cpus;
}

int currentCpu() {
#if defined(__linux__)
  return ::sched_getcpu();
#elif defined(_WIN32)
  PROCESSOR_NUMBER number{};
  GetCurrentProcessorNumberEx(&number);
  return number.Group == 0 ? int(number.Number) : -1;
#else
  return -1;
#endif
}

void setThreadName(std::string_view name) {
#if defined(__linux__)
  std::string text(name.substr(0, 15));
  ::pthread_setname_np(::pthread_self(), text.c_str());
#elif defined(__APPLE__)
  std::string text(name.substr(0, 63));
  ::pthread_setname_np(text.c_str());
#elif defined(_WIN32)
  const std::string text(name);
  std::wstring wide(size_t(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0)), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), int(wide.size()));
  SetThreadDescription(GetCurrentThread(), wide.c_str());
#else
  (void)name;
#endif
}

} // namespace native::util
