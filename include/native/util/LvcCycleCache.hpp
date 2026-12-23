#pragma once

#include "LastValueCache.hpp"

#include <cstddef>
#include <new>

namespace native::util {

/// The cells of a LastValueCache as one thread sees them during one cycle of its loop (one round of a busy loop, one
/// calculation). The first read of a cell in a cycle reads the cache, the next ones return the same value from this
/// thread's own memory: a calculation that reads a cell in several places sees one value, and pays for one read.
/// That first read copies the value only if its version changed since this cache last read the cell: a cell that
/// didn't change costs a load of its state.
///
///   util::LvcCycleCache prices(cache.addSubscriber("strategy"));   // before cache.start()
///   while (running) {
///     auto cycle = prices.begin();                     // the cycle ends with this guard
///     const Price &eur = cycle.get<Price>(eurusd);     // reads the cache
///     ...
///     const Price &again = cycle.get<Price>(eurusd);   // the same value, not read again
///   }
///
/// The cells are read when they are first asked for, at different moments: values that must agree with each other
/// belong in one cell. A value returned stays where it is after its cycle, but the next cycle may change it: don't keep
/// a reference across cycles. Reads wait for a publisher in the middle of a write, like Subscriber::read().
///
/// One thread uses it, and its cycles. It holds a copy of each cell: cells() * (32 + valueSize rounded up to 8) bytes.
/// It is aligned to a cache line: what it writes at each read never shares a line with what other threads read, such
/// as the LastValueCache next to it.
class alignas(CacheLineSize) LvcCycleCache {
public:
  /// A subscriber of a started cache, or of one that will be started before the first cycle
  explicit LvcCycleCache(LastValueCache::Subscriber subscriber);

  /// A cell as the cycle saw it: version 0 (and size 0) when it was never published
  struct View {
    const void *data; ///< valueSize() bytes, aligned to 8: the value, then what an older, longer one left
    uint32_t size;    ///< the size published
    uint64_t version;
  };

  /// One cycle, from begin() to the end of its scope. Not copied, not moved.
  class Cycle {
  public:
    Cycle(const Cycle &) = delete;
    Cycle &operator=(const Cycle &) = delete;
    ~Cycle() { _cache.end(); }

    View get(uint32_t cell) {
      const Entry &entry = _cache.fresh(cell);
      return {entry.value(), entry.size, entry.version};
    }
    /// The value of a cell as a T. Throws std::length_error when T is larger than valueSize().
    template <IsFrameValue T> const T &get(uint32_t cell) {
      static_assert(alignof(T) <= 8, "values are aligned to 8 bytes");
      if (sizeof(T) > _cache._valueSize) [[unlikely]] {
        _cache.throwTooLarge(uint32_t(sizeof(T)));
      }
      return *std::launder(reinterpret_cast<const T *>(_cache.fresh(cell).value()));
    }
    /// The version of the value of the cycle, 0 when never published
    uint64_t version(uint32_t cell) { return _cache.fresh(cell).version; }
    /// True when the value of the cycle is newer than the one this cache read for the cell in its last cycle that read
    /// it (true at the first read of a published cell).
    bool changed(uint32_t cell) {
      const Entry &entry = _cache.fresh(cell);
      return entry.version != entry.previous;
    }

  private:
    friend class LvcCycleCache;
    explicit Cycle(LvcCycleCache &cache) : _cache(cache) {}
    LvcCycleCache &_cache;
  };

  /// Starts a cycle. Throws std::logic_error while another one is open.
  Cycle begin() {
    if (_open) [[unlikely]] {
      throwOpen();
    }
    _open = true;
    return Cycle(*this);
  }

  uint32_t cells() const { return _cells; }
  uint32_t valueSize() const { return _valueSize; }
  /// The first reads of a cell in a cycle that copied its value (it changed), and those that didn't need to
  uint64_t copies() const { return _copies; }
  uint64_t unchanged() const { return _unchanged; }

private:
  struct Entry {
    uint64_t cycle;    ///< the last cycle that read the cell
    uint64_t version;  ///< of the value below
    uint64_t previous; ///< the version before the last cycle that read the cell
    uint32_t size;
    uint32_t unused;
    // then the value, valueSize rounded up to 8 bytes
    std::byte *value() { return reinterpret_cast<std::byte *>(this + 1); }
    const std::byte *value() const { return reinterpret_cast<const std::byte *>(this + 1); }
  };
  static_assert(sizeof(Entry) == 32);

  Entry &entry(uint32_t cell) { return *reinterpret_cast<Entry *>(_entries.get() + uint64_t(cell) * _stride); }

  // The entry of a cell, read in this cycle
  Entry &fresh(uint32_t cell) {
    Entry &e = entry(cell);
    if (e.cycle != _cycle) {
      e.cycle = _cycle;
      e.previous = e.version;
      const LastValueCache::Value value = _subscriber.readChanged(cell, e.value(), _valueSize, e.version);
      if (value.version != e.version) {
        e.version = value.version;
        e.size = value.size;
        ++_copies;
      } else {
        ++_unchanged;
      }
    }
    return e;
  }

  void end() noexcept {
    ++_cycle;
    _open = false;
  }
  [[noreturn]] void throwOpen() const;
  [[noreturn]] void throwTooLarge(uint32_t size) const;

  LastValueCache::Subscriber _subscriber;
  uint32_t _cells, _valueSize;
  uint64_t _stride;
  detail::AlignedBytes _entries;
  uint64_t _cycle = 1; // entries start at cycle 0: not read yet
  uint64_t _copies = 0, _unchanged = 0;
  bool _open = false;
};

} // namespace native::util
