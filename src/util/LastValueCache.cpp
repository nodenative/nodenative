#include "native/util/LastValueCache.hpp"

namespace native::util {

LastValueCache::LastValueCache(std::string name, uint32_t cells, uint32_t valueSize, uint32_t copies)
    : Endpoints(std::move(name), "last value cache", UINT32_MAX, UINT32_MAX), _cells(cells), _valueSize(valueSize),
      _copies(copies) {
  if (copies < 1 || copies > MaxCopies) {
    fail(std::to_string(copies) + " copies of a value, from 1 to 4");
  }
  if (cells == 0) {
    fail("has no cell");
  }
  if (valueSize == 0 || valueSize > (uint32_t(1) << 30)) {
    fail("values of " + std::to_string(valueSize) + " bytes: from 1 byte to 1 GiB");
  }
  _copyStride = sizeof(Copy) + detail::align8(valueSize);
  _cellStride = (sizeof(Cell) + _copies * _copyStride + CacheLineSize - 1) / CacheLineSize * CacheLineSize;
}

LastValueCache::Publisher LastValueCache::addPublisher(std::string name) {
  addPublisherName(std::move(name));
  return Publisher(this);
}

LastValueCache::Subscriber LastValueCache::addSubscriber(std::string name) {
  addSubscriberName(std::move(name));
  return Subscriber(this);
}

void LastValueCache::start() {
  _buffer = detail::alignedBytes(memoryBytes());
  start(_buffer.get());
}

void LastValueCache::start(void *memory) {
  if (reinterpret_cast<uintptr_t>(memory) % CacheLineSize != 0) {
    fail("memory not aligned to a cache line");
  }
  markStarted(false);
  _locking = publishers().size() > 1;
  _data = static_cast<std::byte *>(memory);
  for (uint32_t i = 0; i < _cells; ++i) {
    Cell &c = *new (&cell(i)) Cell{{0}, {}};
    for (uint32_t k = 0; k < _copies; ++k) {
      new (&copy(c, k)) Copy{{0}, {0}};
    }
  }
}

void LastValueCache::attach(const void *memory) {
  if (!publishers().empty() || _data != nullptr) {
    fail("attaches to the memory of another process without publisher, once");
  }
  // Readers only load: the cells are never written through this pointer
  _data = static_cast<std::byte *>(const_cast<void *>(memory));
}

} // namespace native::util
