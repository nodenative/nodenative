// LastValueCache: what a read costs while a publisher writes the same cell all the time, by value size and number of
// copies. A reader retries when a publisher came around to its copy during the read, so the copies decide how often.
//   read      one thread reads a cell that nobody writes
//   busy      one thread reads a cell that another thread publishes in a loop: ns and tries per read, and the
//             writer's ns per publish meanwhile
//   write     one thread publishes a cell that nobody reads
// Each case runs for a fixed time. The cases run in turns, ROUNDS times, so that a change of the machine's load hits
// them all: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: lvc_benchmark [ROUNDS] [MS per case]   (5, 200). The machine must be idle: check uptime before and after.

#include <native/util/LastValueCache.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using native::util::LastValueCache;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

enum class Mode { Read, Busy, Write };
const char *nameOf(Mode mode) { return mode == Mode::Read ? "read" : mode == Mode::Busy ? "busy" : "write"; }

struct Case {
  uint32_t size;
  uint32_t copies;
  Mode mode;
};

struct Result {
  double nsPerRead = 0, triesPerRead = 0, nsPerWrite = 0;
};

// Between two looks at the clock: the clock costs about 20 ns, a read 3 ns or more
constexpr uint32_t Batch = 256;

uint64_t sink = 0; // what the reads copied, so that no copy is optimized away

Result run(const Case &test, int64_t duration) {
  LastValueCache cache("bench", 4, test.size, test.copies);
  LastValueCache::Publisher out = cache.addPublisher("w");
  LastValueCache::Subscriber in = cache.addSubscriber("r");
  cache.start();
  std::vector<uint64_t> value(test.size / 8, 1);
  out.publish(0, value.data(), test.size);
  Result result;
  if (test.mode == Mode::Write) {
    uint64_t writes = 0;
    const int64_t start = now(), end = start + duration;
    int64_t at = start;
    while (at < end) {
      for (uint32_t i = 0; i < Batch; ++i) {
        value[0] = ++writes;
        out.publish(0, value.data(), test.size);
      }
      at = now();
    }
    result.nsPerWrite = double(at - start) / double(writes);
    return result;
  }
  std::atomic<bool> stop{false}, started{false};
  std::atomic<uint64_t> writes{0};
  std::atomic<int64_t> writeTime{0};
  std::thread writer;
  if (test.mode == Mode::Busy) {
    writer = std::thread([&] {
      started.store(true, std::memory_order_release);
      const int64_t start = now();
      uint64_t n = 0;
      while (!stop.load(std::memory_order_relaxed)) {
        value[0] = ++n;
        out.publish(0, value.data(), test.size);
      }
      writeTime.store(now() - start, std::memory_order_relaxed);
      writes.store(n, std::memory_order_relaxed);
    });
    while (!started.load(std::memory_order_acquire)) {
    }
  }
  std::vector<uint64_t> buffer(test.size / 8);
  uint64_t reads = 0, tries = 0, copied = 0;
  const int64_t start = now(), end = start + duration;
  int64_t at = start;
  while (at < end) {
    for (uint32_t i = 0; i < Batch; ++i) {
      do {
        ++tries;
      } while (in.tryRead(0, buffer.data(), test.size, 1).version == 0); // 1 try: count each one
      copied ^= buffer[0];
    }
    reads += Batch;
    at = now();
  }
  stop.store(true, std::memory_order_relaxed);
  if (writer.joinable()) {
    writer.join();
    result.nsPerWrite = double(writeTime.load()) / double(writes.load());
  }
  sink ^= copied;
  result.nsPerRead = double(at - start) / double(reads);
  result.triesPerRead = double(tries) / double(reads);
  return result;
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const int64_t duration = (argc > 2 ? std::atoll(argv[2]) : 200) * 1000000;
  std::vector<Case> cases;
  for (const uint32_t size : {32u, 64u, 256u}) {
    for (const uint32_t copies : {1u, 2u, 4u}) {
      for (const Mode mode : {Mode::Read, Mode::Busy, Mode::Write}) {
        cases.push_back({size, copies, mode});
      }
    }
  }
  std::vector<std::vector<Result>> results(cases.size());
  std::printf("round\tbytes\tcopies\tcase\tns/read\ttries/read\tns/write\n");
  for (int round = 1; round <= rounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      const Result result = run(cases[i], duration);
      results[i].push_back(result);
      std::printf("%d\t%u\t%u\t%s\t%.1f\t%.2f\t%.1f\n", round, cases[i].size, cases[i].copies, nameOf(cases[i].mode),
                  result.nsPerRead, result.triesPerRead, result.nsPerWrite);
    }
  }
  std::printf("\nmedian of %d rounds (min-max)\n%5s %6s %5s  %-26s %-20s %s\n", rounds, "bytes", "copies", "case",
              "ns/read", "tries/read", "ns/write");
  for (size_t i = 0; i < cases.size(); ++i) {
    const auto column = [&](double Result::*field) {
      std::vector<double> values;
      for (const Result &result : results[i]) {
        values.push_back(result.*field);
      }
      const auto [min, max] = std::minmax_element(values.begin(), values.end());
      char text[64];
      std::snprintf(text, sizeof(text), "%.1f (%.1f-%.1f)", median(values), *min, *max);
      return std::string(text);
    };
    const Case &test = cases[i];
    const bool reads = test.mode != Mode::Write, writes = test.mode != Mode::Read;
    std::printf("%5u %6u %5s  %-26s %-20s %s\n", test.size, test.copies, nameOf(test.mode),
                reads ? column(&Result::nsPerRead).c_str() : "-", reads ? column(&Result::triesPerRead).c_str() : "-",
                writes ? column(&Result::nsPerWrite).c_str() : "-");
  }
  return sink == 42 ? 1 : 0; // never: keeps the reads
}
