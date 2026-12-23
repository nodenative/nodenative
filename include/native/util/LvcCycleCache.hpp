#pragma once

#include "LastValueCache.hpp"

#include <concepts>
#include <cstddef>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace native::util {

namespace detail {

/// What LvcCycleCache and LvcCycleTransform share: the subscriber, the number of the cycle, whether one is open, and
/// the counters. Aligned to a cache line, and so the classes that derive from it: what they write at each read never
/// shares a line with what other threads read, such as the LastValueCache next to them.
class alignas(CacheLineSize) LvcCycleBase {
public:
  uint32_t cells() const { return _cells; }
  /// The first reads of a cell in a cycle that found it changed (and copied it), and those that found it unchanged
  uint64_t copies() const { return _copies; }
  uint64_t unchanged() const { return _unchanged; }

protected:
  explicit LvcCycleBase(LastValueCache::Subscriber subscriber)
      : _subscriber(subscriber), _cells(subscriber.cache().cells()) {}

  void open() {
    if (_open) [[unlikely]] {
      throwOpen();
    }
    _open = true;
  }
  void close() noexcept {
    ++_cycle;
    _open = false;
  }
  [[noreturn]] void throwOpen() const;
  [[noreturn]] void throwTooLarge(uint32_t size, uint32_t valueSize) const;

  LastValueCache::Subscriber _subscriber;
  uint32_t _cells;
  uint64_t _cycle = 1; // entries start at cycle 0: not read yet
  uint64_t _copies = 0, _unchanged = 0;
  bool _open = false;
};

/// The result of a transform of LvcCycleTransform, called with the cell or without
template <class Transform, class In, bool WithCell> struct LvcTransformResult {
  using type = std::invoke_result_t<Transform &, const In &>;
};
template <class Transform, class In> struct LvcTransformResult<Transform, In, true> {
  using type = std::invoke_result_t<Transform &, uint32_t, const In &>;
};

} // namespace detail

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
/// To keep less, what a function makes of each value: LvcCycleTransform.
class LvcCycleCache : public detail::LvcCycleBase {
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
    ~Cycle() { _cache.close(); }

    View get(uint32_t cell) {
      const Entry &entry = _cache.fresh(cell);
      return {entry.value(), entry.size, entry.version};
    }
    /// The value of a cell as a T. Throws std::length_error when T is larger than valueSize().
    template <IsFrameValue T> const T &get(uint32_t cell) {
      static_assert(alignof(T) <= 8, "values are aligned to 8 bytes");
      if (sizeof(T) > _cache._valueSize) [[unlikely]] {
        _cache.throwTooLarge(uint32_t(sizeof(T)), _cache._valueSize);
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
    open();
    return Cycle(*this);
  }

  uint32_t valueSize() const { return _valueSize; }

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

  uint32_t _valueSize;
  uint64_t _stride;
  detail::AlignedBytes _entries;
};

/// An LvcCycleCache that keeps, for each cell, what a function makes of its value instead of the value: a quote's mid
/// price instead of the quote, with its timestamps and status. The function runs once per new value of a cell, at its
/// first read in a cycle; an unchanged cell keeps its result, without a read of its value or a call. A cell never
/// published has version 0 and the value Out{}.
///
///   auto mids = util::lvcCycleTransform<Quote>(cache.addSubscriber("strategy"),
///                                              [](const Quote &q) { return (q.bid + q.ask) / 2; });
///   while (running) {
///     auto cycle = mids.begin();
///     double mid = cycle.get(eurusd);
///   }
///
/// The function takes (const In &) or (uint32_t cell, const In &), and is called on this thread. If it throws, the
/// exception leaves get() and the cell keeps its last result: the next get() calls it again. A value published shorter
/// than In reaches it with zeros after its size. It holds cells() * (24 + sizeof(Out), aligned) bytes, and one In.
template <IsFrameValue In, class Transform> class LvcCycleTransform : public detail::LvcCycleBase {
  static constexpr bool WithCell = std::is_invocable_v<Transform &, uint32_t, const In &>;

public:
  using Out = std::remove_cvref_t<typename detail::LvcTransformResult<Transform, In, WithCell>::type>;
  static_assert(std::default_initializable<Out> && std::is_move_assignable_v<Out>,
                "the result of the transform: default-constructible and assignable");

  /// Throws std::length_error when In is larger than the values of the cache
  LvcCycleTransform(LastValueCache::Subscriber subscriber, Transform transform)
      : LvcCycleBase(subscriber), _transform(std::move(transform)), _entries(std::make_unique<Entry[]>(_cells)) {
    if (sizeof(In) > subscriber.cache().valueSize()) {
      throwTooLarge(uint32_t(sizeof(In)), subscriber.cache().valueSize());
    }
  }

  /// One cycle, from begin() to the end of its scope. Not copied, not moved.
  class Cycle {
  public:
    Cycle(const Cycle &) = delete;
    Cycle &operator=(const Cycle &) = delete;
    ~Cycle() { _cache.close(); }

    /// What the function made of the value of the cycle
    const Out &get(uint32_t cell) { return _cache.fresh(cell).value; }
    /// The version of the value of the cycle, 0 when never published
    uint64_t version(uint32_t cell) { return _cache.fresh(cell).version; }
    /// True when the value of the cycle is newer than the one of the last cycle that read the cell
    bool changed(uint32_t cell) {
      const Entry &entry = _cache.fresh(cell);
      return entry.version != entry.previous;
    }

  private:
    friend class LvcCycleTransform;
    explicit Cycle(LvcCycleTransform &cache) : _cache(cache) {}
    LvcCycleTransform &_cache;
  };

  /// Starts a cycle. Throws std::logic_error while another one is open.
  Cycle begin() {
    open();
    return Cycle(*this);
  }

private:
  struct Entry {
    uint64_t cycle = 0;    ///< the last cycle that read the cell
    uint64_t version = 0;  ///< of the value the result was made of
    uint64_t previous = 0; ///< the version before the last cycle that read the cell
    Out value{};
  };

  Entry &fresh(uint32_t cell) {
    Entry &e = _entries[cell];
    if (e.cycle != _cycle) {
      const LastValueCache::Value value = _subscriber.readChanged(cell, &_input, uint32_t(sizeof(In)), e.version);
      if (value.version != e.version) {
        if (value.size < sizeof(In)) [[unlikely]] {
          std::memset(reinterpret_cast<std::byte *>(&_input) + value.size, 0, sizeof(In) - value.size);
        }
        // The result first: if the function throws, the entry is as it was
        Out result = [&] {
          if constexpr (WithCell) {
            return std::invoke(_transform, cell, std::as_const(_input));
          } else {
            return std::invoke(_transform, std::as_const(_input));
          }
        }();
        e.value = std::move(result);
        e.previous = e.version;
        e.version = value.version;
        ++_copies;
      } else {
        e.previous = e.version;
        ++_unchanged;
      }
      e.cycle = _cycle;
    }
    return e;
  }

  Transform _transform;
  std::unique_ptr<Entry[]> _entries;
  In _input{}; // the value read, before the function
};

/// An LvcCycleTransform of values of type In, the type of the function deduced
template <IsFrameValue In, class Transform>
LvcCycleTransform<In, std::decay_t<Transform>> lvcCycleTransform(LastValueCache::Subscriber subscriber,
                                                                 Transform &&transform) {
  return LvcCycleTransform<In, std::decay_t<Transform>>(subscriber, std::forward<Transform>(transform));
}

} // namespace native::util
