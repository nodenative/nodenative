#pragma once

#include <span>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

// Pinning threads to CPU cores. A pinned thread keeps its caches and is not moved by the scheduler, which removes a
// source of latency spikes. Pin the busy threads of an engine to cores that nothing else uses (isolcpus or cgroups on
// Linux).
//
// Linux and Windows can pin; Windows the CPUs of the first processor group only, 0 to 63 (std::errc::not_supported for
// the others). macOS has no API for it (THREAD_AFFINITY_POLICY is a hint that Apple Silicon ignores): the pin functions
// return std::errc::not_supported there, and the program runs unpinned.
namespace native::util {

/// Number of CPUs the system has online. At least 1.
unsigned cpuCount();

/// Pins the calling thread to one CPU (0 .. cpuCount() - 1). Returns an empty error_code on success,
/// std::errc::invalid_argument for a CPU that doesn't exist, std::errc::not_supported where pinning isn't possible, or
/// the error of the system.
std::error_code pinThread(unsigned cpu);

/// Pins the calling thread to a set of CPUs: the scheduler can move it between them only.
std::error_code pinThread(std::span<const unsigned> cpus);

/// Pins another thread.
std::error_code pinThread(std::thread &thread, unsigned cpu);
std::error_code pinThread(std::thread &thread, std::span<const unsigned> cpus);

/// The CPUs the calling thread may run on, in increasing order. Where that can't be known: all of them.
std::vector<unsigned> threadAffinity();

/// The CPU that runs the calling thread right now, or -1 where that can't be known.
int currentCpu();

/// Names the calling thread for debuggers, top -H and perf. Linux keeps the first 15 bytes.
void setThreadName(std::string_view name);

} // namespace native::util
