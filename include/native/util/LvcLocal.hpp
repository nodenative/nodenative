#pragma once

#include "Cpu.hpp"
#include "Endpoints.hpp"
#include "SpscRing.hpp"

#include <concepts>
#include <cstdint>
#include <memory>
#include <new>

namespace native::util {

/// The latest value of each of a fixed number of cells, for one thread: the thread that sets them reads them. A plain
/// table, without atomics or copies between threads: the thread feeds it from what reaches it, for example the frames
/// of a Disruptor it drains at the start of each cycle of its loop, and its calculation then reads local memory only.
///
///   util::LvcLocal<double> mids(symbols);
///   while (running) {
///     ring.poll([&](const util::Frame &f) { mids.set(f.type, midOf(f.data)); });   // only what changed
///     double mid = mids.get(eurusd);
///   }
///
/// Against an LvcCycleCache over a LastValueCache, which reads the cells it is asked for (a load of each cell's state
/// even when it didn't change), this costs work for what changed only: the choice of push over pull, see
/// doc/benchmarks.md. Each set() increments the version of its cell: 0 when never set.
///
/// T is trivially copyable. The cells are in memory of their own, aligned to cache lines: no other data shares their
/// lines. cells * (8 + sizeof(T), aligned) bytes.
template <IsFrameValue T> class LvcLocal {
public:
  /// cells > 0, each T{}
  explicit LvcLocal(uint32_t cells)
      : _cells(cells), _memory(detail::alignedBytes((uint64_t(cells) * sizeof(Entry) + CacheLineSize - 1) /
                                                    CacheLineSize * CacheLineSize)),
        _entries(reinterpret_cast<Entry *>(_memory.get())) {
    for (uint32_t i = 0; i < cells; ++i) {
      new (&_entries[i]) Entry{};
    }
  }

  uint32_t cells() const { return _cells; }

  /// cell < cells(), not checked
  void set(uint32_t cell, const T &value) {
    Entry &entry = _entries[cell];
    entry.value = value;
    ++entry.version;
  }
  const T &get(uint32_t cell) const { return _entries[cell].value; }
  /// The number of set() of the cell: compare it with one kept to know if it changed
  uint64_t version(uint32_t cell) const { return _entries[cell].version; }

private:
  struct Entry {
    uint64_t version = 0;
    T value{};
  };
  static_assert(alignof(Entry) <= CacheLineSize);

  uint32_t _cells;
  detail::AlignedBytes _memory;
  Entry *_entries;
};

} // namespace native::util
