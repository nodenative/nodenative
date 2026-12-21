#include "native/engine/Symbol.hpp"

#include <algorithm>
#include <stdexcept>
#include <string>

namespace native::engine {

namespace {

uint64_t mix(uint64_t x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

} // namespace

SymbolStore::SymbolStore(const RecordInfo &info, uint64_t capacity, const uint32_t *maxDims, SharedMemory *shm)
    : _info(info), _capacity(capacity) {
  for (uint32_t k = 0; k < info.dims; ++k) {
    _maxDims[k] = maxDims[k];
  }
  _slotSize = requiredSize(info, _maxDims.data());
  if (capacity >= UndefinedSymbol / 2 || _slotSize > UINT32_MAX) {
    throw std::invalid_argument("symbol table " + std::string(info.type) + " is too large");
  }
  if (shm != nullptr) {
    _segment = shm->create(SharedMemory::fileName({"symbols", info.type}), ShmKind::Symbols,
                           std::max<uint64_t>(capacity * _slotSize, 8));
    ShmHeader &header = _segment.header();
    header.setRecord(info, _maxDims.data());
    ShmHeader::setText(header.name, sizeof(header.name), info.type);
    header.params[0] = capacity;
    header.params[1] = _slotSize;
    _sharedSize = &header.counters[0];
    _data = static_cast<std::byte *>(_segment.payload());
    _segment.ready();
  } else {
    _local = std::make_unique<uint64_t[]>(capacity * _slotSize / 8);
    _data = reinterpret_cast<std::byte *>(_local.get());
  }
  uint64_t size = 8;
  while (size < capacity * 2) {
    size *= 2;
  }
  _index.assign(size, Entry{0, UndefinedSymbol});
  _mask = size - 1;
}

SymbolId SymbolStore::find(const void *key, uint64_t hash, Equal equal) const {
  for (uint64_t i = mix(hash) & _mask;; i = (i + 1) & _mask) {
    const Entry &entry = _index[i];
    if (entry.id == UndefinedSymbol) {
      return UndefinedSymbol;
    }
    if (entry.hash == hash && equal(slot(entry.id), key)) {
      return entry.id;
    }
  }
}

SymbolId SymbolStore::intern(const void *key, uint32_t keySize, uint64_t hash, Equal equal) {
  uint64_t i = mix(hash) & _mask;
  for (;; i = (i + 1) & _mask) {
    const Entry &entry = _index[i];
    if (entry.id == UndefinedSymbol) {
      break;
    }
    if (entry.hash == hash && equal(slot(entry.id), key)) {
      return entry.id;
    }
  }
  if (_size == _capacity) {
    return UndefinedSymbol;
  }
  const SymbolId id = _size++;
  void *target = slot(id);
  initRecord(_info, target, _slotSize, _maxDims.data());
  // The fields come from the key, the descriptors keep the capacities of the table. Fields that the key doesn't have
  // (a newer version, a derived type) stay 0.
  const uint64_t copied = std::min<uint64_t>(keySize, _info.size);
  const uint64_t dimsBegin = std::min<uint64_t>(_info.dimsOffset, copied);
  const uint64_t dimsEnd = std::min<uint64_t>(_info.dimsOffset + uint64_t(_info.dims) * sizeof(Dim), copied);
  auto *to = static_cast<std::byte *>(target);
  const auto *from = static_cast<const std::byte *>(key);
  std::memcpy(to, from, dimsBegin);
  if (copied > dimsEnd) {
    std::memcpy(to + dimsEnd, from + dimsEnd, copied - dimsEnd);
  }
  _index[i] = {hash, id};
  if (_sharedSize != nullptr) {
    _sharedSize->store(_size, std::memory_order_release); // after the symbol, for the readers in other processes
  }
  return id;
}

} // namespace native::engine
