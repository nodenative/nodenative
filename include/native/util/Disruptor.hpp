#pragma once

#include "SpscRing.hpp"

#include <optional>

namespace native::util {

/// A ring of fixed-size slots from any number of publishers to any number of subscribers, after the LMAX Disruptor:
/// every subscriber receives every frame, in the order of the ring, at its own pace. A publisher waits for the slowest
/// subscriber when the ring is full. Nothing is locked.
///
/// start() chooses the algorithm from the publishers and subscribers added before:
/// - 1 publisher, 1 subscriber: an SpscRing of the same size, without CAS and without a flag per slot.
/// - 1 publisher: a publisher takes the next slot with a plain add, no CAS.
/// - several publishers: they take slots with a CAS on a shared counter, and their slots are a cache line apart so
///   that two publishers don't write the same line.
/// A slot is published by writing its sequence number into its header. A subscriber reads slots until it finds one
/// that is not published yet, then stores how far it got: once per poll, not per frame.
class Disruptor : public Endpoints {
public:
  /// slots is rounded up to a power of 2 (at least 2), slotSize is the largest frame in bytes.
  Disruptor(std::string name, uint32_t slots, uint32_t slotSize);
  ~Disruptor();

  uint32_t slots() const { return _slots; }
  uint32_t slotSize() const { return _slotSize; }
  /// Before start(), e.g. once the largest frame is known
  void setSlotSize(uint32_t slotSize);
  /// After start(): true when the Disruptor runs as an SpscRing (1 publisher, 1 subscriber).
  bool usesSpsc() const { return _spsc != nullptr; }
  /// After start(): true when publishers take slots with a CAS.
  bool usesCas() const { return _multiProducer; }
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

private:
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
    } else {
      sequence = _claim.value.load(std::memory_order_relaxed);
      do {
        if (!hasRoom(producer, sequence)) {
          return nullptr;
        }
      } while (!_claim.value.compare_exchange_weak(sequence, sequence + 1, std::memory_order_relaxed));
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

  // Read only after start()
  std::byte *_data = nullptr;
  uint64_t _mask;
  uint32_t _slots, _slotSize, _stride = 0;
  bool _multiProducer = false;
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

} // namespace native::util
