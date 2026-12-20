#include "native/util/SpscRing.hpp"

#include <bit>
#include <stdexcept>

namespace native::util {

namespace detail {

AlignedBytes alignedBytes(uint64_t size) {
  auto *data = static_cast<std::byte *>(::operator new[](size, std::align_val_t(CacheLineSize)));
  std::memset(data, 0, size);
  return AlignedBytes(data);
}

uint64_t nextPowerOf2(uint64_t value) { return value <= 1 ? 1 : std::bit_ceil(value); }

} // namespace detail

SpscRing::SpscRing(std::string name, uint64_t capacity)
    : Endpoints(std::move(name), "SPSC ring", 1, 1), _capacity(detail::nextPowerOf2(std::max<uint64_t>(capacity, 64))),
      _mask(_capacity - 1) {
  if (_capacity > (uint64_t(1) << 32)) {
    fail("capacity of " + std::to_string(capacity) + " bytes, at most 4 GiB");
  }
  _maxFrame = uint32_t(_capacity / 2 - sizeof(Header));
  _maxFrames = uint32_t(_capacity / 16);
}

SpscRing::Publisher SpscRing::addPublisher(std::string name) {
  addPublisherName(std::move(name));
  return Publisher(this);
}

SpscRing::Subscriber SpscRing::addSubscriber(std::string name) {
  _subscriberIndex = addSubscriberName(std::move(name));
  return Subscriber(this);
}

void SpscRing::removeSubscriber() {
  removeSubscriberName(_subscriberIndex);
  if (started()) {
    _head.detached.store(true, std::memory_order_release);
  }
}

void SpscRing::start() {
  markStarted(true);
  _buffer = detail::alignedBytes(_capacity);
  _data = _buffer.get();
}

} // namespace native::util
