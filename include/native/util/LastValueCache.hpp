#pragma once

#include "Cpu.hpp"
#include "Endpoints.hpp"
#include "SpinMutex.hpp"
#include "SpscRing.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace native::util {

/// The last value of each of a fixed number of cells (for example one per symbol): publishers replace it, subscribers
/// read the latest. A subscriber never waits for a publisher, never writes shared memory, and misses the values that
/// were replaced before it read: use it for prices, states, configurations, not for events.
///
/// Each cell has 1 to 4 copies of its value. The cell's state holds the version (incremented by each publish) and, in
/// its 2 low bits, the copy with the latest value. A publisher writes the next copy, so the readers of the latest copy
/// are undisturbed. Each copy has a sequence like a seqlock: 2 * version of its value, odd while it is written. A
/// reader retries only when a publisher came around to its copy while it was reading: when more than copies - 1
/// publishes happen during one read (any publish with 1 copy, a fourth with 4 copies). The version a read returns is
/// the one of the state it started from, and the copy's sequence must match it: a reader never sees the versions of a
/// cell go back, even across reads.
///
/// With one publisher, publishing takes no lock. With several, each cell has a SpinMutex that its publishers take.
/// Cells are a cache line apart, so publishing one doesn't slow the readers of another.
///
/// The cells can be in memory that other processes map (start(void *)), which read them with attach(): the publishers
/// run the same code, and the readers never write, so they don't slow them down.
class LastValueCache : public Endpoints {
public:
  static constexpr uint32_t MaxCopies = 4;

  /// valueSize in bytes, copies from 1 to 4
  LastValueCache(std::string name, uint32_t cells, uint32_t valueSize, uint32_t copies = 2);

  uint32_t cells() const { return _cells; }
  uint32_t valueSize() const { return _valueSize; }
  uint32_t copies() const { return _copies; }
  /// After start(): true when publishers lock the cell (several publishers).
  bool locksCells() const { return _locking; }

  /// What a read found: version 0 when the cell was never published.
  struct Value {
    uint64_t version;
    uint32_t size;
  };

  class Publisher {
  public:
    /// Replaces the value of a cell. Throws std::length_error above valueSize(). cell < cells(), not checked.
    void publish(uint32_t cell, const void *data, uint32_t size) { _cache->write(cell, data, size); }
    template <IsFrameValue T> void publish(uint32_t cell, const T &value) {
      publish(cell, &value, uint32_t(sizeof(T)));
    }

  private:
    friend class LastValueCache;
    explicit Publisher(LastValueCache *cache) : _cache(cache) {}
    LastValueCache *_cache;
  };

  class Subscriber {
  public:
    /// Copies the latest value of a cell to out, at most capacity bytes. Value::size is the size published.
    Value read(uint32_t cell, void *out, uint32_t capacity) const { return _cache->read(cell, out, capacity); }
    template <IsFrameValue T> Value read(uint32_t cell, T &value) const {
      return read(cell, &value, uint32_t(sizeof(T)));
    }
    /// Version of the latest value: compare it with the last one read to know if the cell changed.
    uint64_t version(uint32_t cell) const { return _cache->version(cell); }
    /// read() that gives up after attempts tries that a publisher disturbed, with version 0 and size UINT32_MAX:
    /// for a reader in another process, whose publisher may have died while it wrote.
    Value tryRead(uint32_t cell, void *out, uint32_t capacity, uint32_t attempts) const {
      return _cache->read(cell, out, capacity, attempts);
    }
    /// read() unless the cell is still at version known, the version of a value already read into out: then it returns
    /// {known, 0} at once, without loading the value, and out is unchanged.
    Value readChanged(uint32_t cell, void *out, uint32_t capacity, uint64_t known) const {
      return _cache->read(cell, out, capacity, 0, known);
    }
    /// readChanged() that gives up like tryRead()
    Value tryReadChanged(uint32_t cell, void *out, uint32_t capacity, uint32_t attempts, uint64_t known) const {
      return _cache->read(cell, out, capacity, attempts, known);
    }
    const LastValueCache &cache() const { return *_cache; }

  private:
    friend class LastValueCache;
    explicit Subscriber(LastValueCache *cache) : _cache(cache) {}
    LastValueCache *_cache;
  };

  /// The handles are used after start(), each from one thread.
  Publisher addPublisher(std::string name);
  Subscriber addSubscriber(std::string name);
  /// Needs a publisher; subscribers are optional.
  void start();
  /// The same with the cells in memory (e.g. a util::MappedFile) of memoryBytes() bytes, aligned to a cache line,
  /// that the caller keeps until the publishers and subscribers are gone.
  void start(void *memory);
  /// The bytes of the cells
  uint64_t memoryBytes() const { return uint64_t(_cells) * _cellStride; }
  /// Reads the cells that another process publishes, in memory it shares, started with the same cells, valueSize and
  /// copies: this cache has subscribers only. memory is not written.
  void attach(const void *memory);

private:
  struct Cell {
    std::atomic<uint64_t> state; ///< version << 2 | copy with the latest value
    SpinMutex lock;
  };
  struct Copy {
    std::atomic<uint64_t> sequence; ///< 2 * version of the value, 2 * version - 1 while it is written
    std::atomic<uint64_t> size;
    // then the value, in words of 8 bytes
  };
  static_assert(sizeof(Cell) == 16 && sizeof(Copy) == 16);

  Cell &cell(uint32_t index) const { return *reinterpret_cast<Cell *>(_data + uint64_t(index) * _cellStride); }
  Copy &copy(Cell &cell, uint64_t index) const {
    return *reinterpret_cast<Copy *>(reinterpret_cast<std::byte *>(&cell) + sizeof(Cell) + index * _copyStride);
  }
  static uint64_t *words(Copy &copy) { return reinterpret_cast<uint64_t *>(&copy + 1); }

  // The value is copied word by word with atomic operations, release to write, acquire to read: a reader that reads
  // a word of a newer publish then sees the sequence that publish made odd, and retries. Plain loads and stores on x86,
  // ldar/stlr on arm64, and ThreadSanitizer understands them (it doesn't understand the fences of a classic seqlock).
  // Always inlined: at -O2 clang calls it otherwise, which costs 0.5-1.2 ns of a publish (7.1 instead of 6.2 ns for
  // 32 bytes). The publisher loads the state from the cell: keeping a copy of its own was measured and gained
  // nothing, see doc/benchmarks.md.
  NN_ALWAYS_INLINE void write(uint32_t index, const void *data, uint32_t size) {
    if (size > _valueSize) [[unlikely]] {
      throwFrameTooLarge(*this, size, _valueSize);
    }
    Cell &c = cell(index);
    if (_locking) {
      c.lock.lock();
    }
    const uint64_t state = c.state.load(std::memory_order_relaxed);
    // The next copy, without a division: it would take longer than the rest of a write
    const uint64_t next = (state & 3) + 1 == _copies ? 0 : (state & 3) + 1;
    Copy &target = copy(c, next);
    const uint64_t version = (state >> 2) + 1;
    target.sequence.store(2 * version - 1, std::memory_order_relaxed);
    target.size.store(size, std::memory_order_release);
    uint64_t *out = words(target);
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
    target.sequence.store(2 * version, std::memory_order_release);
    c.state.store(version << 2 | next, std::memory_order_release);
    if (_locking) {
      c.lock.unlock();
    }
  }

  // known: a version not to copy again. UINT64_MAX, the default, is never one (a version has 62 bits), and the
  // compiler removes the comparison.
  Value read(uint32_t index, void *out, uint32_t capacity, uint32_t attempts = 0, uint64_t known = UINT64_MAX) const {
    Cell &c = cell(index);
    auto *bytes = static_cast<std::byte *>(out);
    for (uint32_t attempt = 1;; ++attempt) {
      if (attempts != 0 && attempt > attempts) [[unlikely]] {
        return {0, UINT32_MAX};
      }
      const uint64_t state = c.state.load(std::memory_order_acquire);
      if (state == 0) {
        return {0, 0};
      }
      if ((state >> 2) == known) {
        return {known, 0};
      }
      Copy &source = copy(c, state & 3);
      const uint64_t sequence = source.sequence.load(std::memory_order_acquire);
      // Odd while written; newer when a publisher came around to the copy since the state was read. Returning that
      // version is not safe: its publisher may not have stored the state yet, and the next read, which finds the
      // older state, would go back to an older version.
      if (sequence != (state >> 2) * 2) [[unlikely]] {
        cpuRelax();
        continue;
      }
      const auto size = uint32_t(source.size.load(std::memory_order_acquire));
      const uint32_t length = std::min(size, capacity);
      uint64_t *in = words(source);
      // Whole words with a copy of a constant size (a move), then the last bytes: the shorter the copy, the fewer
      // publishes can come around to this copy meanwhile and make the reader retry
      const uint32_t full = length / 8;
      for (uint32_t i = 0; i < full; ++i) {
        const uint64_t word = std::atomic_ref<uint64_t>(in[i]).load(std::memory_order_acquire);
        std::memcpy(bytes + uint64_t(i) * 8, &word, 8);
      }
      if (length % 8 != 0) {
        const uint64_t word = std::atomic_ref<uint64_t>(in[full]).load(std::memory_order_acquire);
        std::memcpy(bytes + uint64_t(full) * 8, &word, length % 8);
      }
      if (source.sequence.load(std::memory_order_relaxed) == sequence) [[likely]] {
        return {sequence / 2, size}; // the version of the state read
      }
    }
  }

  uint64_t version(uint32_t index) const { return cell(index).state.load(std::memory_order_acquire) >> 2; }

  // Read only after start()
  std::byte *_data = nullptr;
  uint32_t _cells, _valueSize, _copies;
  uint64_t _copyStride, _cellStride;
  bool _locking = false;
  detail::AlignedBytes _buffer;
};

} // namespace native::util
