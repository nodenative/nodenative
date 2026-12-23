// LastValueCache: what a read costs while a publisher writes the same cell all the time, by value size and number of
// copies. A reader retries when a publisher came around to its copy during the read, so the copies decide how often.
// "seq" is a plain seqlock written here, for comparison: one copy, its sequence and its value, without the cell's state
// and the code that picks a copy (what LastValueCache with 1 copy has on top of it).
//   read      one thread reads a cell that nobody writes
//   busy      one thread reads a cell that another thread publishes in a loop: ns and tries per read, and the
//             writer's ns per publish meanwhile
//   write     one thread publishes a cell that nobody reads
// Each case runs for a fixed time. The cases run in turns, ROUNDS times, so that a change of the machine's load hits
// them all: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: lvc_benchmark [ROUNDS] [MS per case]   (5, 200). The machine must be idle: check uptime before and after.

#include <native/util/Cpu.hpp>
#include <native/util/LastValueCache.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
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

// A seqlock of one value, one publisher: the sequence is odd while the value is written. The words are copied with
// atomic operations, release to write and acquire to read, as in LastValueCache.
class SeqLock {
public:
  explicit SeqLock(uint32_t valueSize)
      : _memory(new (std::align_val_t(native::util::CacheLineSize)) Cell[cellsFor(valueSize)]) {}

  void publish(const void *data, uint32_t size) {
    Cell &c = _memory[0];
    const uint64_t sequence = c.sequence.load(std::memory_order_relaxed);
    c.sequence.store(sequence + 1, std::memory_order_relaxed);
    c.size.store(size, std::memory_order_release);
    uint64_t *out = words();
    const auto *in = static_cast<const std::byte *>(data);
    const uint32_t full = size / 8;
    for (uint32_t i = 0; i < full; ++i) {
      uint64_t word;
      std::memcpy(&word, in + i * 8, 8);
      std::atomic_ref<uint64_t>(out[i]).store(word, std::memory_order_release);
    }
    if (size % 8 != 0) {
      uint64_t word = 0;
      std::memcpy(&word, in + full * 8, size % 8);
      std::atomic_ref<uint64_t>(out[full]).store(word, std::memory_order_release);
    }
    c.sequence.store(sequence + 2, std::memory_order_release);
  }

  /// One try: version 0 when a publisher wrote meanwhile (or never published)
  LastValueCache::Value tryRead(void *out, uint32_t capacity) const {
    Cell &c = _memory[0];
    const uint64_t sequence = c.sequence.load(std::memory_order_acquire);
    if (sequence % 2 != 0) [[unlikely]] {
      native::util::cpuRelax();
      return {0, 0};
    }
    const auto size = uint32_t(c.size.load(std::memory_order_acquire));
    const uint32_t length = std::min(size, capacity);
    uint64_t *in = words();
    auto *bytes = static_cast<std::byte *>(out);
    const uint32_t full = length / 8;
    for (uint32_t i = 0; i < full; ++i) {
      const uint64_t word = std::atomic_ref<uint64_t>(in[i]).load(std::memory_order_acquire);
      std::memcpy(bytes + uint64_t(i) * 8, &word, 8);
    }
    if (length % 8 != 0) {
      const uint64_t word = std::atomic_ref<uint64_t>(in[full]).load(std::memory_order_acquire);
      std::memcpy(bytes + uint64_t(full) * 8, &word, length % 8);
    }
    if (c.sequence.load(std::memory_order_relaxed) != sequence) [[unlikely]] {
      return {0, 0};
    }
    return {sequence / 2, size};
  }

private:
  struct alignas(native::util::CacheLineSize) Cell {
    std::atomic<uint64_t> sequence{0};
    std::atomic<uint64_t> size{0};
  };
  static size_t cellsFor(uint32_t valueSize) {
    return (sizeof(std::atomic<uint64_t>) * 2 + valueSize + sizeof(Cell) - 1) / sizeof(Cell);
  }
  uint64_t *words() const { return reinterpret_cast<uint64_t *>(&_memory[0].size + 1); }

  struct Free {
    void operator()(Cell *cells) const { ::operator delete[](cells, std::align_val_t(native::util::CacheLineSize)); }
  };
  std::unique_ptr<Cell[], Free> _memory;
};

struct Result {
  double nsPerRead = 0, triesPerRead = 0, nsPerWrite = 0;
};

// Between two looks at the clock: the clock costs about 20 ns, a read 3 ns or more
constexpr uint32_t Batch = 256;

uint64_t sink = 0; // what the reads copied, so that no copy is optimized away

// publish(data, size) and tryRead(out, capacity) (one try) of the cache measured
template <class Publish, class TryRead>
Result measure(const Case &test, int64_t duration, Publish publish, TryRead tryRead) {
  std::vector<uint64_t> value(test.size / 8, 1);
  publish(value.data(), test.size);
  Result result;
  if (test.mode == Mode::Write) {
    uint64_t writes = 0;
    const int64_t start = now(), end = start + duration;
    int64_t at = start;
    while (at < end) {
      for (uint32_t i = 0; i < Batch; ++i) {
        value[0] = ++writes;
        publish(value.data(), test.size);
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
        publish(value.data(), test.size);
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
      } while (tryRead(buffer.data(), test.size).version == 0); // 1 try: count each one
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

Result run(const Case &test, int64_t duration) {
  if (test.copies == 0) {
    SeqLock lock(test.size);
    return measure(
        test, duration, [&](const void *data, uint32_t size) { lock.publish(data, size); },
        [&](void *out, uint32_t capacity) { return lock.tryRead(out, capacity); });
  }
  LastValueCache cache("bench", 4, test.size, test.copies);
  LastValueCache::Publisher out = cache.addPublisher("w");
  LastValueCache::Subscriber in = cache.addSubscriber("r");
  cache.start();
  return measure(
      test, duration, [&](const void *data, uint32_t size) { out.publish(0, data, size); },
      [&](void *data, uint32_t capacity) { return in.tryRead(0, data, capacity, 1); });
}

const char *copiesOf(const Case &test) {
  static const char *names[] = {"seq", "1", "2", "3", "4"};
  return names[test.copies];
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
    for (const uint32_t copies : {0u, 1u, 2u, 4u}) { // 0: the seqlock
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
      std::printf("%d\t%u\t%s\t%s\t%.1f\t%.2f\t%.1f\n", round, cases[i].size, copiesOf(cases[i]), nameOf(cases[i].mode),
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
    std::printf("%5u %6s %5s  %-26s %-20s %s\n", test.size, copiesOf(test), nameOf(test.mode),
                reads ? column(&Result::nsPerRead).c_str() : "-", reads ? column(&Result::triesPerRead).c_str() : "-",
                writes ? column(&Result::nsPerWrite).c_str() : "-");
  }
  return sink == 42 ? 1 : 0; // never: keeps the reads
}
