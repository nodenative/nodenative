#include "native/util/Disruptor.hpp"

#include <cstddef>
#include <stdexcept>

namespace native::util {

Disruptor::Disruptor(std::string name, uint32_t slots, uint32_t slotSize)
    : Endpoints(std::move(name), "disruptor", UINT32_MAX, UINT32_MAX),
      _slots(uint32_t(detail::nextPowerOf2(std::max<uint32_t>(slots, 2)))) {
  if (slots > (uint32_t(1) << 31)) {
    fail("has " + std::to_string(slots) + " slots, at most 2^31");
  }
  setSlotSize(slotSize);
  _mask = _slots - 1;
}

void Disruptor::setSlotSize(uint32_t slotSize) {
  if (started()) {
    fail("the slot size changes after start()");
  }
  if (slotSize == 0 || slotSize > (uint32_t(1) << 30)) {
    fail("slots of " + std::to_string(slotSize) + " bytes: from 1 byte to 1 GiB");
  }
  _slotSize = slotSize;
}

Disruptor::~Disruptor() = default;

Disruptor::Publisher Disruptor::addPublisher(std::string name) { return {this, addPublisherName(std::move(name))}; }

Disruptor::Subscriber Disruptor::addSubscriber(std::string name) { return {this, addSubscriberName(std::move(name))}; }

uint32_t Disruptor::stride() const {
  const uint64_t stride = detail::align8(sizeof(Slot) + _slotSize);
  // Several publishers write neighbouring slots at the same time: a cache line each.
  return uint32_t(publishers().size() > 1 ? (stride + CacheLineSize - 1) / CacheLineSize * CacheLineSize : stride);
}

void Disruptor::start(void *memory) {
  if (reinterpret_cast<uintptr_t>(memory) % CacheLineSize != 0) {
    fail("memory not aligned to a cache line");
  }
  markStarted(false);
  _shared = true;
  startRing(memory);
}

void Disruptor::start() {
  markStarted(true);
  const uint64_t stride = detail::align8(sizeof(Slot) + _slotSize);
  if (NNATIVE_DISRUPTOR_SPSC && publishers().size() == 1 && subscriberCount() == 1) {
    // The same number of bytes: frames smaller than a slot take less room, so at least as many fit.
    _spsc = std::make_unique<SpscRing>(name(), _slots * stride);
    _spsc->addPublisher(publishers().front());
    while (subscriberRemoved(_spscIndex)) {
      ++_spscIndex;
    }
    _spscSubscriber.emplace(_spsc->addSubscriber(subscriberName(_spscIndex)));
    _spsc->start();
    return;
  }
  startRing(nullptr);
}

void Disruptor::startRing(void *memory) {
  _multiProducer = publishers().size() > 1;
  _stride = stride();
  if (memory != nullptr) {
    _cursor = new (memory) std::atomic<uint64_t>(0);
    _data = static_cast<std::byte *>(memory) + CacheLineSize;
  } else {
    _cursor = &_claim.value;
    _buffer = detail::alignedBytes(uint64_t(_slots) * _stride);
    _data = _buffer.get();
  }
  for (uint64_t i = 0; i < _slots; ++i) {
    new (slot(i)) Slot{{0}, 0, 0};
  }
  _producers = std::make_unique<Producer[]>(publishers().size());
  // By index: a subscriber removed before start() keeps its place, and is never waited for.
  _consumerCount = uint32_t(subscriberIndexes());
  _consumers = std::make_unique<Consumer[]>(_consumerCount);
  for (uint32_t i = 0; i < _consumerCount; ++i) {
    if (subscriberRemoved(i)) {
      _consumers[i].sequence.store(UINT64_MAX, std::memory_order_relaxed);
    }
  }
}

std::string_view Disruptor::slowestSubscriber() const {
  if (_spsc) {
    return _spsc->_head.detached.load(std::memory_order_relaxed) ? std::string_view()
                                                                 : std::string_view(subscriberName(_spscIndex));
  }
  uint64_t min = UINT64_MAX;
  std::string_view slowest;
  for (uint32_t i = 0; i < _consumerCount; ++i) {
    const uint64_t sequence = _consumers[i].sequence.load(std::memory_order_relaxed);
    if (sequence < min) {
      min = sequence;
      slowest = subscriberName(i);
    }
  }
  return slowest;
}

void Disruptor::removeSubscriber(uint32_t index) {
  removeSubscriberName(index);
  if (!started()) {
    return;
  }
  if (_spsc) {
    _spscSubscriber.reset();
  } else {
    _consumers[index].sequence.store(UINT64_MAX, std::memory_order_release);
  }
}

DisruptorReader::DisruptorReader(const void *memory, uint32_t slots, uint32_t slotSize, uint32_t stride, From from)
    : _data(static_cast<const std::byte *>(memory) + CacheLineSize),
      _cursor(static_cast<const std::atomic<uint64_t> *>(memory)), _slots(slots), _slotSize(slotSize),
      _stride(stride) {
  // The layout that poll() reads
  static_assert(offsetof(Disruptor::Slot, published) == 0 && offsetof(Disruptor::Slot, size) == 8 &&
                offsetof(Disruptor::Slot, type) == 12 && sizeof(Disruptor::Slot) == 16);
  if (slots < 2 || (slots & (slots - 1)) != 0 || stride < 16 + slotSize || stride % 8 != 0) {
    throw std::invalid_argument("disruptor reader: " + std::to_string(slots) + " slots of " +
                                std::to_string(slotSize) + " bytes, " + std::to_string(stride) + " apart");
  }
  _buffer.resize(slotSize / 8 + 1);
  const uint64_t cursor = claimed();
  _next = from == From::Latest ? cursor : (cursor > slots ? cursor - slots : 0);
}

void DisruptorReader::skip() {
  const uint64_t cursor = claimed();
  const uint64_t to = cursor > _slots / 2 ? cursor - _slots / 2 : 0;
  if (to > _next) {
    _lost += to - _next;
    _next = to;
  }
}

} // namespace native::util
