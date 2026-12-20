#include "native/util/ThreadAffinity.hpp"

#include <algorithm>
#include <string>

#include <pthread.h>
#include <unistd.h>

#if defined(__linux__)
#include <sched.h>
#endif

namespace native::util {

unsigned cpuCount() {
  long count = ::sysconf(_SC_NPROCESSORS_ONLN);
  if (count < 1) {
    count = long(std::thread::hardware_concurrency());
  }
  return count < 1 ? 1u : unsigned(count);
}

namespace {

std::error_code pin(pthread_t thread, std::span<const unsigned> cpus) {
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
#else
  (void)thread;
  return std::make_error_code(std::errc::not_supported);
#endif
}

} // namespace

std::error_code pinThread(unsigned cpu) { return pin(::pthread_self(), std::span(&cpu, 1)); }

std::error_code pinThread(std::span<const unsigned> cpus) { return pin(::pthread_self(), cpus); }

std::error_code pinThread(std::thread &thread, unsigned cpu) { return pin(thread.native_handle(), std::span(&cpu, 1)); }

std::error_code pinThread(std::thread &thread, std::span<const unsigned> cpus) {
  return pin(thread.native_handle(), cpus);
}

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
#endif
  for (unsigned cpu = 0, count = cpuCount(); cpu < count; ++cpu) {
    cpus.push_back(cpu);
  }
  return cpus;
}

int currentCpu() {
#if defined(__linux__)
  return ::sched_getcpu();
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
#else
  (void)name;
#endif
}

} // namespace native::util
