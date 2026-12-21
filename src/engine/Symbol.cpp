#include "native/engine/Symbol.hpp"

#include <algorithm>
#include <charconv>
#include <mutex>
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
  _index = std::make_unique<Entry[]>(size);
  _mask = size - 1;
}

SymbolStore::Probe SymbolStore::probe(const void *key, uint64_t hash, Equal equal) const {
  for (uint64_t i = mix(hash) & _mask, n = 0; n <= _mask; i = (i + 1) & _mask, ++n) {
    const Entry &entry = _index[i];
    // Read once: another thread may fill an empty entry right after, with another symbol
    const SymbolId id = entry.id.load(std::memory_order_acquire); // then its symbol and hash are written
    if (id == UndefinedSymbol || (entry.hash.load(std::memory_order_relaxed) == hash && equal(slot(id), key))) {
      return {&entry, id};
    }
  }
  return {nullptr, UndefinedSymbol};
}

SymbolId SymbolStore::find(const void *key, uint64_t hash, Equal equal) const { return probe(key, hash, equal).id; }

SymbolId SymbolStore::intern(const void *key, uint32_t keySize, uint64_t hash, Equal equal, Fill fill,
                             const void *fillContext) {
  if (const SymbolId id = find(key, hash, equal); id != UndefinedSymbol) {
    return id;
  }
  std::lock_guard lock(_adding);
  // Another thread may have added it meanwhile: entries change only under the lock
  const Probe found = probe(key, hash, equal);
  if (found.entry == nullptr || found.id != UndefinedSymbol) {
    return found.id;
  }
  auto *entry = const_cast<Entry *>(found.entry);
  const uint64_t size = _size.load(std::memory_order_relaxed);
  if (size == _capacity) {
    return UndefinedSymbol;
  }
  const SymbolId id = size;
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
  if (fill != nullptr) {
    fill(target, fillContext);
  }
  // The size before the entry: a thread that finds the ID also finds it below size()
  _size.store(size + 1, std::memory_order_release);
  if (_sharedSize != nullptr) {
    _sharedSize->store(size + 1, std::memory_order_release); // after the symbol, for the readers in other processes
  }
  entry->hash.store(hash, std::memory_order_relaxed);
  entry->id.store(id, std::memory_order_release); // after the symbol, its hash and the size
  return id;
}

namespace {

struct Received {
  const RecordInfo *info;
  const std::byte *record;
};

/// The arrays of a received symbol, up to the capacities of the table
void copyArrays(void *slot, const void *context) {
  const auto &received = *static_cast<const Received *>(context);
  const RecordInfo &info = *received.info;
  auto *to = static_cast<std::byte *>(slot);
  for (uint32_t k = 0; k < info.dims; ++k) {
    Dim &into = dimsOf(info, to)[k];
    const Dim &from = dimsOf(info, received.record)[k];
    const uint32_t count = std::min(from.count, into.capacity);
    const uint32_t copied = std::min(from.elemSize, into.elemSize);
    for (uint32_t i = 0; i < count; ++i) {
      std::byte *elem = to + into.offset + uint64_t(i) * into.elemSize;
      std::memset(elem, 0, into.elemSize);
      std::memcpy(elem, received.record + from.offset + uint64_t(i) * from.elemSize, copied);
    }
    into.count = count;
  }
}

} // namespace

SymbolId SymbolStore::internRecord(const void *record, uint32_t fixedSize, void *key) {
  // The fields in the version of the table, then the same symbol in it (found, or added)
  std::memset(key, 0, _info.size);
  std::memcpy(key, record, std::min(fixedSize, _info.size));
  const Received received{&_info, static_cast<const std::byte *>(record)};
  return intern(key, _info.size, _info.symbolHash(key), _info.symbolEqual, _info.dims != 0 ? &copyArrays : nullptr,
                &received);
}

SymbolId findSymbolText(const SymbolStore &store, std::string_view text) {
  if (store.info().identity == MainSymbol::SYM_ID) {
    MainSymbol key{};
    if (!key.setName(text)) {
      return UndefinedSymbol;
    }
    // MainSymbol is the first field of the symbols derived from it
    return store.find(&key, key.hash(), [](const void *a, const void *b) {
      return *static_cast<const MainSymbol *>(a) == *static_cast<const MainSymbol *>(b);
    });
  }
  SymbolId id = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
  if (error != std::errc() || end != text.data() + text.size() || text.empty() || id >= store.size()) {
    return UndefinedSymbol;
  }
  return id;
}

std::string symbolText(const SymbolStore &store, SymbolId id) {
  if (store.info().identity == MainSymbol::SYM_ID && id < store.size()) {
    return std::string(static_cast<const MainSymbol *>(store.slot(id))->nameView());
  }
  return std::to_string(id);
}

} // namespace native::engine
