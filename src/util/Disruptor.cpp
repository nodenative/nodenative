#include "native/util/Disruptor.hpp"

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

void Disruptor::start() {
  markStarted(true);
  const uint64_t stride = detail::align8(sizeof(Slot) + _slotSize);
  if (publishers().size() == 1 && subscriberCount() == 1) {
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
  _multiProducer = publishers().size() > 1;
  // Several publishers write neighbouring slots at the same time: a cache line each.
  _stride = uint32_t(_multiProducer ? (stride + CacheLineSize - 1) / CacheLineSize * CacheLineSize : stride);
  _buffer = detail::alignedBytes(uint64_t(_slots) * _stride);
  _data = _buffer.get();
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

} // namespace native::util
