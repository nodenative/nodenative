#pragma once

#include "Cpu.hpp"
#include "Endpoints.hpp"

#include <atomic>
#include <cstring>
#include <memory>
#include <utility>

namespace native::util {

namespace detail {
struct AlignedFree {
  void operator()(std::byte *data) const { ::operator delete[](data, std::align_val_t(CacheLineSize)); }
};
using AlignedBytes = std::unique_ptr<std::byte[], AlignedFree>;
/// Zeroed, aligned to a cache line
AlignedBytes alignedBytes(uint64_t size);
constexpr uint64_t align8(uint64_t size) { return (size + 7) & ~uint64_t(7); }
uint64_t nextPowerOf2(uint64_t value);
} // namespace detail

/// A ring of bytes from one thread to one other thread, without lock or CAS. Frames have any size up to
/// maxFrameSize() and are written in place: tryClaim() returns the memory of the frame, commit() publishes it.
///
///   SpscRing ring("book", 64 * 1024);
///   auto out = ring.addPublisher("feed");
///   auto in = ring.addSubscriber("strategy");
///   ring.start();
///   // thread 1                                  // thread 2
///   out.tryPublish(Quote, quote);                in.poll([](const Frame &f) { use(f.as<QuoteMsg>()); });
///
/// Each side keeps the last position it read of the other in its own cache line, so it reads the other's line only
/// when the ring looks full (producer) or empty (consumer). A frame takes an 8 byte header and is aligned to 8 bytes.
class SpscRing : public Endpoints {
public:
  /// capacity in bytes, rounded up to a power of 2 (at least 64)
  SpscRing(std::string name, uint64_t capacity);

  uint64_t capacity() const { return _capacity; }
  /// The largest frame: half the capacity minus the header, so that a frame fits even when it has to wrap.
  uint32_t maxFrameSize() const { return _maxFrame; }

  class Publisher {
  public:
    /// Memory for a frame of size bytes, or nullptr while the ring is full. Then commit() it, before the next claim.
    /// Throws std::length_error above maxFrameSize(). The type must be below ReservedFrameTypes.
    void *tryClaim(uint32_t type, uint32_t size) { return _ring->claim(type, size); }
    void commit() { _ring->commit(); }
    /// Like tryClaim(), but spins (SpinWait) while the ring is full.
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
    friend class SpscRing;
    explicit Publisher(SpscRing *ring) : _ring(ring) {}
    SpscRing *_ring;
  };

  /// Move only. Its destructor (or reset()) removes the subscriber: before start(), the ring then has none; after,
  /// the publisher stops waiting for it, and its frames are dropped. Destroy it before the ring.
  class Subscriber {
  public:
    Subscriber(Subscriber &&other) noexcept : _ring(std::exchange(other._ring, nullptr)) {}
    Subscriber &operator=(Subscriber &&other) noexcept {
      if (this != &other) {
        reset();
        _ring = std::exchange(other._ring, nullptr);
      }
      return *this;
    }
    ~Subscriber() { reset(); }

    /// Calls handler(const Frame &) for a batch of up to `batch` frames, in order, and returns their number; 0 reads
    /// all the pending frames, up to one ring of them so that a fast publisher can't keep the caller. Frees their space
    /// once at the end. If the handler throws, the frames handled until then, the one that threw included, are
    /// consumed.
    template <typename F> uint32_t poll(F &&handler, uint32_t batch = 0) {
      return _ring->poll(handler, batch != 0 ? batch : _ring->_maxFrames);
    }
    bool empty() const { return _ring->empty(); }

    void reset() {
      if (_ring != nullptr) {
        std::exchange(_ring, nullptr)->removeSubscriber();
      }
    }

  private:
    friend class SpscRing;
    explicit Subscriber(SpscRing *ring) : _ring(ring) {}
    SpscRing *_ring;
  };

  /// One of each. The handles are used after start(), each from one thread.
  Publisher addPublisher(std::string name);
  [[nodiscard]] Subscriber addSubscriber(std::string name);
  void start();

private:
  friend class Disruptor;

  struct Header {
    uint32_t size;
    uint32_t type;
  };
  static constexpr uint32_t PaddingType = UINT32_MAX;

  Header *header(uint64_t position) const { return reinterpret_cast<Header *>(_data + (position & _mask)); }

  void *claim(uint32_t type, uint32_t size) {
    if (size > _maxFrame) [[unlikely]] {
      throwFrameTooLarge(*this, size, _maxFrame);
    }
    const uint64_t length = detail::align8(sizeof(Header) + size);
    uint64_t tail = _producer.tail;
    const uint64_t toEnd = _capacity - (tail & _mask);
    const uint64_t needed = length <= toEnd ? length : toEnd + length;
    if (tail + needed - _producer.headCache > _capacity) {
      _producer.headCache = _head.value.load(std::memory_order_acquire);
      if (tail + needed - _producer.headCache > _capacity) {
        if (!_head.detached.load(std::memory_order_acquire)) {
          return nullptr;
        }
        _producer.headCache = tail; // no subscriber anymore: everything is free
      }
    }
    if (length > toEnd) {
      // No room before the end: a padding frame fills it, the frame starts at offset 0. Both are published together.
      *header(tail) = {uint32_t(toEnd - sizeof(Header)), PaddingType};
      tail += toEnd;
    }
    Header *frame = header(tail);
    *frame = {size, type};
    _producer.claimEnd = tail + length;
    return frame + 1;
  }

  void commit() {
    _producer.tail = _producer.claimEnd;
    _tail.value.store(_producer.claimEnd, std::memory_order_release);
  }

  template <typename F> uint32_t poll(F &handler, uint32_t limit) {
    uint64_t head = _consumer.head;
    uint64_t tail = _consumer.tailCache;
    uint32_t count = 0;
    while (count < limit) {
      if (head == tail) {
        // The frames known are read: look again at the producer's line, which only now leaves its core.
        tail = _consumer.tailCache = _tail.value.load(std::memory_order_acquire);
        if (head == tail) {
          break;
        }
      }
      const Header *frame = header(head);
      const uint64_t length = detail::align8(sizeof(Header) + frame->size);
      if (frame->type == PaddingType) {
        head += length;
        continue;
      }
      try {
        handler(Frame{frame->type, frame->size, frame + 1});
      } catch (...) {
        release(head + length);
        throw;
      }
      head += length;
      ++count;
    }
    if (head != _consumer.head) {
      release(head);
    }
    return count;
  }

  void release(uint64_t head) {
    _consumer.head = head;
    _head.value.store(head, std::memory_order_release);
  }

  bool empty() const { return _consumer.head == _tail.value.load(std::memory_order_acquire); }

  void removeSubscriber();

  struct alignas(CacheLineSize) Position {
    std::atomic<uint64_t> value{0};
    std::atomic<bool> detached{false}; ///< of the head: the subscriber is gone
  };
  // Read only after start()
  std::byte *_data = nullptr;
  uint64_t _capacity, _mask;
  uint32_t _maxFrame;
  uint32_t _subscriberIndex = 0;
  uint32_t _maxFrames; ///< in a full ring: frames take 16 bytes at least
  detail::AlignedBytes _buffer;
  // Written by the producer, read by the consumer
  Position _tail;
  // Written by the consumer, read by the producer
  Position _head;
  struct alignas(CacheLineSize) {
    uint64_t tail = 0;      ///< committed
    uint64_t claimEnd = 0;  ///< of the claimed frame
    uint64_t headCache = 0; ///< last head read
  } _producer;
  struct alignas(CacheLineSize) {
    uint64_t head = 0;
    uint64_t tailCache = 0; ///< last tail read
  } _consumer;
};

} // namespace native::util
