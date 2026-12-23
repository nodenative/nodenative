#pragma once

#include "SpscRing.hpp"

#include <optional>
#include <vector>

/// 1: a Disruptor of 1 publisher and 1 subscriber runs as an SpscRing (CMake -DNNATIVE_DISRUPTOR_SPSC=ON)
#ifndef NNATIVE_DISRUPTOR_SPSC
#define NNATIVE_DISRUPTOR_SPSC 0
#endif

// ThreadSanitizer: a DisruptorReader copies a slot that a publisher may write at the same time, then drops the copy if
// it did. The copy is a race by design, like the one of a seqlock: TSan ignores its reads.
#if defined(__SANITIZE_THREAD__)
#define NNI_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define NNI_TSAN 1
#endif
#endif
#ifdef NNI_TSAN
extern "C" void AnnotateIgnoreReadsBegin(const char *file, int line);
extern "C" void AnnotateIgnoreReadsEnd(const char *file, int line);
#define NNI_IGNORE_READS_BEGIN() AnnotateIgnoreReadsBegin(__FILE__, __LINE__)
#define NNI_IGNORE_READS_END() AnnotateIgnoreReadsEnd(__FILE__, __LINE__)
#else
#define NNI_IGNORE_READS_BEGIN()
#define NNI_IGNORE_READS_END()
#endif

namespace native::util {

/// A ring of fixed-size slots from any number of publishers to any number of subscribers, after the LMAX Disruptor:
/// every subscriber receives every frame, in the order of the ring, at its own pace. A publisher waits for the slowest
/// subscriber when the ring is full. Nothing is locked.
///
/// start() chooses the algorithm from the publishers and subscribers added before:
/// - 1 publisher: a publisher takes the next slot with a plain add, no CAS.
/// - several publishers: they take slots with a CAS on a shared counter, and their slots are a cache line apart so
///   that two publishers don't write the same line.
/// A slot is published by writing its sequence number into its header. A subscriber reads slots until it finds one
/// that is not published yet, then stores how far it got: once per poll, not per frame. The sequence is in the line of
/// the frame, so a subscriber on another core takes one cache line to read a frame and to know that it is there.
///
/// Built with -DNNATIVE_DISRUPTOR_SPSC=ON, start() runs a ring of 1 publisher and 1 subscriber as an SpscRing of the
/// same size instead. It has no flag per slot, but its subscriber takes two lines for a frame, the position of the
/// publisher and the frame: it is slower (doc/util.md), and kept to measure.
///
/// start(memory) puts the ring in memory that other processes map (a util::MappedFile), where DisruptorReader reads it
/// without writing: publishers never wait for such readers, which miss the frames the publishers overwrite before they
/// read them. Then publishers also store how far they claimed, and on arm64 order it before the frame with a fence:
/// a ring started with start() runs no such code.
class Disruptor : public Endpoints {
public:
  /// slots is rounded up to a power of 2 (at least 2), slotSize is the largest frame in bytes.
  Disruptor(std::string name, uint32_t slots, uint32_t slotSize);
  ~Disruptor();

  uint32_t slots() const { return _slots; }
  uint32_t slotSize() const { return _slotSize; }
  /// Before start(), e.g. once the largest frame is known
  void setSlotSize(uint32_t slotSize);
  /// After start(): true when the Disruptor runs as an SpscRing (1 publisher, 1 subscriber, NNATIVE_DISRUPTOR_SPSC).
  bool usesSpsc() const { return _spsc != nullptr; }
  /// After start(): true when publishers take slots with a CAS.
  bool usesCas() const { return _multiProducer; }
  /// After start(memory): the ring is in shared memory
  bool shared() const { return _shared; }
  /// Bytes between two slots: after start(), or before once the publishers are added
  uint32_t stride() const;
  /// The memory that start(memory) needs, once the publishers are added: a cache line, then the slots
  uint64_t memoryBytes() const { return CacheLineSize + uint64_t(_slots) * stride(); }
  /// After start(), from any thread: the subscriber that read the least, the one a full ring waits for. Empty when
  /// every subscriber was removed.
  std::string_view slowestSubscriber() const;

  class Publisher {
  public:
    /// Memory for a frame, or nullptr while the ring is full. Then commit() it, before the next claim. Throws
    /// std::length_error above slotSize().
    void *tryClaim(uint32_t type, uint32_t size) { return _ring->claim(_index, type, size); }
    void commit() { _ring->commit(_index); }
    /// Like tryClaim(), but spins (SpinWait) while the ring is full: until the slowest subscriber reads. A publisher
    /// never waits for the others: each publishes its own slot, whatever the slots claimed before it.
    void *claim(uint32_t type, uint32_t size) {
      void *frame = tryClaim(type, size);
      if (frame == nullptr) [[unlikely]] {
        SpinWait spin;
        while ((frame = tryClaim(type, size)) == nullptr) {
          spin.wait();
        }
      }
      return frame;
    }

    bool tryPublish(uint32_t type, const void *data, uint32_t size) {
      void *frame = tryClaim(type, size);
      if (frame == nullptr) {
        return false;
      }
      std::memcpy(frame, data, size);
      commit();
      return true;
    }
    template <IsFrameValue T> bool tryPublish(uint32_t type, const T &value) {
      return tryPublish(type, &value, uint32_t(sizeof(T)));
    }
    /// Spins (SpinWait) while the ring is full.
    void publish(uint32_t type, const void *data, uint32_t size) {
      std::memcpy(claim(type, size), data, size);
      commit();
    }
    template <IsFrameValue T> void publish(uint32_t type, const T &value) {
      publish(type, &value, uint32_t(sizeof(T)));
    }

  private:
    friend class Disruptor;
    Publisher(Disruptor *ring, uint32_t index) : _ring(ring), _index(index) {}
    Disruptor *_ring;
    uint32_t _index;
  };

  /// Move only. Its destructor (or reset()) removes the subscriber: before start(), it isn't counted when start()
  /// chooses the algorithm; after, publishers stop waiting for it. Destroy it before the Disruptor.
  class Subscriber {
  public:
    Subscriber(Subscriber &&other) noexcept : _ring(std::exchange(other._ring, nullptr)), _index(other._index) {}
    Subscriber &operator=(Subscriber &&other) noexcept {
      if (this != &other) {
        reset();
        _ring = std::exchange(other._ring, nullptr);
        _index = other._index;
      }
      return *this;
    }
    ~Subscriber() { reset(); }

    /// Calls handler(const Frame &) for a batch of up to `batch` frames, in order; 0 reads all the pending frames, up
    /// to one ring of them. See SpscRing::Subscriber::poll().
    template <typename F> uint32_t poll(F &&handler, uint32_t batch = 0) { return _ring->poll(_index, handler, batch); }
    bool empty() const { return _ring->empty(_index); }

    void reset() {
      if (_ring != nullptr) {
        std::exchange(_ring, nullptr)->removeSubscriber(_index);
      }
    }

  private:
    friend class Disruptor;
    Subscriber(Disruptor *ring, uint32_t index) : _ring(ring), _index(index) {}
    Disruptor *_ring;
    uint32_t _index;
  };

  /// The handles are used after start(), each from one thread.
  Publisher addPublisher(std::string name);
  [[nodiscard]] Subscriber addSubscriber(std::string name);
  void start();
  /// Starts the ring in memory (memoryBytes(), aligned to a cache line) that the caller keeps until the publishers and
  /// subscribers are gone, for DisruptorReader in other processes. It needs no subscriber, and is never an SpscRing.
  void start(void *memory);

private:
  friend class DisruptorReader;
  struct Slot {
    std::atomic<uint64_t> published; ///< sequence + 1 of the frame in the slot, 0 before the first
    uint32_t size;
    uint32_t type;
  };
  static_assert(sizeof(Slot) == 16);

  struct alignas(CacheLineSize) Producer {
    uint64_t next = 0;    ///< single producer: the next sequence
    uint64_t claimed = 0; ///< sequence of the claimed slot
    uint64_t gate = 0;    ///< last minimum of the subscribers read
  };
  struct alignas(CacheLineSize) Consumer {
    std::atomic<uint64_t> sequence{0}; ///< next sequence to read: the slots before are free. UINT64_MAX: removed
  };

  Slot *slot(uint64_t sequence) const { return reinterpret_cast<Slot *>(_data + (sequence & _mask) * _stride); }

  uint64_t minSequence() const {
    uint64_t min = UINT64_MAX;
    for (uint32_t i = 0; i < _consumerCount; ++i) {
      min = std::min(min, _consumers[i].sequence.load(std::memory_order_acquire));
    }
    return min;
  }

  /// Whether sequence fits in the ring, reading the subscribers again when the last minimum is too old. The minimum is
  /// UINT64_MAX when every subscriber was removed.
  bool hasRoom(Producer &producer, uint64_t sequence) const {
    if (sequence - producer.gate < _slots) [[likely]] {
      return true;
    }
    producer.gate = minSequence();
    return sequence - producer.gate < _slots || producer.gate > sequence;
  }

  void removeSubscriber(uint32_t index);

  void *claim(uint32_t index, uint32_t type, uint32_t size) {
    if (_spsc) {
      return _spsc->claim(type, size);
    }
    if (size > _slotSize) [[unlikely]] {
      throwFrameTooLarge(*this, size, _slotSize);
    }
    Producer &producer = _producers[index];
    uint64_t sequence;
    if (!_multiProducer) {
      sequence = producer.next;
      if (!hasRoom(producer, sequence)) {
        return nullptr;
      }
      producer.next = sequence + 1;
      if (_shared) {
        _cursor->store(sequence + 1, std::memory_order_relaxed);
      }
    } else {
      sequence = _cursor->load(std::memory_order_relaxed);
      do {
        if (!hasRoom(producer, sequence)) {
          return nullptr;
        }
      } while (!_cursor->compare_exchange_weak(sequence, sequence + 1, std::memory_order_relaxed));
    }
    if (_shared) {
      // A reader that checks the cursor after its copy of the slot sees that it was claimed again: the claim is
      // visible before the frame (no instruction on x86, dmb on arm64)
      std::atomic_thread_fence(std::memory_order_release);
    }
    producer.claimed = sequence;
    Slot *s = slot(sequence);
    s->size = size;
    s->type = type;
    return s + 1;
  }

  void commit(uint32_t index) {
    if (_spsc) {
      _spsc->commit();
      return;
    }
    const uint64_t sequence = _producers[index].claimed;
    slot(sequence)->published.store(sequence + 1, std::memory_order_release);
  }

  template <typename F> uint32_t poll(uint32_t index, F &handler, uint32_t batch) {
    if (_spsc) {
      return _spsc->poll(handler, batch != 0 ? batch : _spsc->_maxFrames);
    }
    const uint32_t limit = batch != 0 ? batch : _slots;
    Consumer &consumer = _consumers[index];
    uint64_t sequence = consumer.sequence.load(std::memory_order_relaxed);
    uint32_t count = 0;
    while (count < limit) {
      const Slot *s = slot(sequence);
      if (s->published.load(std::memory_order_acquire) != sequence + 1) {
        break;
      }
      try {
        handler(Frame{s->type, s->size, s + 1});
      } catch (...) {
        consumer.sequence.store(sequence + 1, std::memory_order_release);
        throw;
      }
      ++sequence;
      ++count;
    }
    if (count != 0) {
      consumer.sequence.store(sequence, std::memory_order_release);
    }
    return count;
  }

  bool empty(uint32_t index) const {
    if (_spsc) {
      return _spsc->empty();
    }
    const uint64_t sequence = _consumers[index].sequence.load(std::memory_order_relaxed);
    return slot(sequence)->published.load(std::memory_order_acquire) != sequence + 1;
  }

  void startRing(void *memory);

  // Read only after start()
  std::byte *_data = nullptr;
  uint64_t _mask;
  uint32_t _slots, _slotSize, _stride = 0;
  bool _multiProducer = false;
  bool _shared = false;
  std::atomic<uint64_t> *_cursor = nullptr; ///< next sequence to claim: _claim, or in the shared memory
  uint32_t _consumerCount = 0;
  std::unique_ptr<Producer[]> _producers;
  std::unique_ptr<Consumer[]> _consumers;
  std::unique_ptr<SpscRing> _spsc;
  std::optional<SpscRing::Subscriber> _spscSubscriber; ///< destroyed before _spsc
  uint32_t _spscIndex = 0;                             ///< of _spscSubscriber
  detail::AlignedBytes _buffer;
  struct alignas(CacheLineSize) {
    std::atomic<uint64_t> value{0}; ///< several producers: the next sequence to claim
  } _claim;
};

/// Reads a Disruptor that another process publishes in memory it shares (Disruptor::start(memory)), without writing
/// it: the publishers never wait for it. Each frame is copied, then checked against the cursor of the publishers: if
/// they claimed its slot again meanwhile, or lapped the reader, the reader skips to half a ring behind them and counts
/// the frames it lost. Holds a copy of one slot. Move only.
class DisruptorReader {
public:
  enum class From {
    Oldest, ///< the frames still in the ring
    Latest, ///< the frames published from now
  };
  /// memory, slots, slotSize and stride of the Disruptor (Disruptor::memoryBytes(), slots(), slotSize(), stride())
  DisruptorReader(const void *memory, uint32_t slots, uint32_t slotSize, uint32_t stride, From from = From::Oldest);

  /// Calls handler(const Frame &) for up to batch frames (0: up to one ring of them), in order, each a checked copy.
  template <typename F> uint32_t poll(F &&handler, uint32_t batch = 0) {
    const uint32_t limit = batch != 0 ? batch : _slots;
    uint32_t count = 0;
    while (count < limit) {
      const std::byte *slot = _data + (_next & (_slots - 1)) * _stride;
      const uint64_t published =
          reinterpret_cast<const std::atomic<uint64_t> *>(slot)->load(std::memory_order_acquire);
      if (published != _next + 1) {
        if (published > _next + 1) { // lapped
          skip();
          continue;
        }
        break; // not published yet
      }
      uint32_t header[2];
      NNI_IGNORE_READS_BEGIN();
      std::memcpy(header, slot + 8, sizeof(header)); // size, type
      std::memcpy(_buffer.data(), slot + 16, std::min(header[0], _slotSize));
      NNI_IGNORE_READS_END();
      std::atomic_thread_fence(std::memory_order_acquire);
      if (_cursor->load(std::memory_order_relaxed) > _next + _slots) [[unlikely]] {
        skip(); // claimed again during the copy
        continue;
      }
      ++_next;
      ++count;
      handler(Frame{header[1], std::min(header[0], _slotSize), _buffer.data()});
    }
    return count;
  }

  /// The sequence of the next frame
  uint64_t position() const { return _next; }
  /// Frames claimed by the publishers so far
  uint64_t claimed() const { return _cursor->load(std::memory_order_acquire); }
  /// Frames skipped because the publishers overwrote them before they were read
  uint64_t lost() const { return _lost; }

private:
  void skip();

  const std::byte *_data;
  const std::atomic<uint64_t> *_cursor;
  uint32_t _slots, _slotSize, _stride;
  uint64_t _next = 0, _lost = 0;
  std::vector<uint64_t> _buffer;
};

} // namespace native::util
