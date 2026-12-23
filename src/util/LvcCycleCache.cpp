#include "native/util/LvcCycleCache.hpp"

#include <stdexcept>
#include <string>

namespace native::util {

LvcCycleCache::LvcCycleCache(LastValueCache::Subscriber subscriber)
    : _subscriber(subscriber), _cells(subscriber.cache().cells()), _valueSize(subscriber.cache().valueSize()),
      _stride(sizeof(Entry) + detail::align8(_valueSize)),
      // Zeroed: cycle 0, version 0, empty values, nothing read yet
      _entries(detail::alignedBytes(uint64_t(_cells) * _stride)) {}

void LvcCycleCache::throwOpen() const {
  throw std::logic_error("cycle cache of last value cache " + _subscriber.cache().name() +
                         ": a cycle begins while another one is open");
}

void LvcCycleCache::throwTooLarge(uint32_t size) const {
  throw std::length_error("cycle cache of last value cache " + _subscriber.cache().name() + ": a value of " +
                          std::to_string(size) + " bytes, cells of " + std::to_string(_valueSize));
}

} // namespace native::util
