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
    : _info(info), _capacity(capacity), _minFilled(info.size) {
  for (uint32_t k = 0; k < info.dims; ++k) {
    _maxDims[k] = maxDims[k];
  }
  _slotSize = requiredSize(info, _maxDims.data());
  if (capacity >= UndefinedSymbol / 2 || _slotSize > UINT32_MAX) {
    throw std::invalid_argument("symbol table " + std::string(info.type) + " is too large");
  }
  // The slots, then filled() of each symbol
  const uint64_t filledOffset = capacity * _slotSize;
  if (shm != nullptr) {
    // Then the levels of the type, for tables of another level
    const std::vector<SymbolLevel> levels = symbolLevels(info);
    const uint64_t levelsOffset = filledOffset + align8(capacity * sizeof(uint32_t));
    _segment = shm->create(SharedMemory::fileName({"symbols", info.type}), ShmKind::Symbols,
                           levelsOffset + levels.size() * sizeof(SymbolLevel));
    ShmHeader &header = _segment.header();
    header.setRecord(info, _maxDims.data());
    ShmHeader::setText(header.name, sizeof(header.name), info.type);
    header.params[0] = capacity;
    header.params[1] = _slotSize;
    header.params[2] = filledOffset; // 0 in segments of older builds: no filled()
    header.params[3] = levelsOffset; // 0 in segments of older builds: the type alone
    header.params[4] = levels.size();
    header.params[5] = identityLevel(info);
    _sharedSize = &header.counters[0];
    _data = static_cast<std::byte *>(_segment.payload());
    _filled = reinterpret_cast<uint32_t *>(_data + filledOffset);
    std::memcpy(_data + levelsOffset, levels.data(), levels.size() * sizeof(SymbolLevel));
    _segment.ready();
  } else {
    _local = std::make_unique<uint64_t[]>(capacity * _slotSize / 8);
    _data = reinterpret_cast<std::byte *>(_local.get());
    _localFilled = std::make_unique<uint32_t[]>(capacity);
    _filled = _localFilled.get();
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

void SymbolStore::copyFields(void *slot, const void *key, uint32_t begin, uint32_t end) const {
  // The descriptors keep the capacities of the table
  const uint32_t dimsBegin = std::clamp(_info.dimsOffset, begin, end);
  const uint32_t dimsEnd = std::clamp(_info.dimsOffset + _info.dims * uint32_t(sizeof(Dim)), begin, end);
  auto *to = static_cast<std::byte *>(slot);
  const auto *from = static_cast<const std::byte *>(key);
  std::memcpy(to + begin, from + begin, dimsBegin - begin);
  std::memcpy(to + dimsEnd, from + dimsEnd, end - dimsEnd);
}

uint32_t SymbolStore::read(SymbolId id, void *out, uint32_t size) const {
  const uint32_t filled = this->filled(id); // acquire: the bytes below are written, and don't change anymore
  const uint32_t copied = std::min(filled, size);
  auto *to = static_cast<std::byte *>(out);
  std::memcpy(to, slot(id), copied);
  std::memset(to + copied, 0, size - copied);
  if (_info.dims != 0 && _info.dimsOffset < size) {
    std::memset(to + _info.dimsOffset, 0, std::min<uint32_t>(_info.dims * sizeof(Dim), size - _info.dimsOffset));
  }
  return filled;
}

void SymbolStore::fillLocked(SymbolId id, const void *key, uint32_t size) {
  std::atomic_ref<uint32_t> filled(_filled[id]);
  const uint32_t from = filled.load(std::memory_order_relaxed); // written only under the lock
  if (size > from) {
    copyFields(slot(id), key, from, size);
    filled.store(size, std::memory_order_release); // after the fields
  }
}

SymbolId SymbolStore::intern(const void *key, uint32_t keySize, uint64_t hash, Equal equal, Fill fill,
                             const void *fillContext) {
  const uint32_t fields = std::min(keySize, _info.size);
  if (const SymbolId id = find(key, hash, equal); id != UndefinedSymbol) {
    // A key longer than what every symbol filled may fill this one: a table whose keys are all of one type never looks
    if (fields > _minFilled.load(std::memory_order_relaxed) && fields > filled(id)) [[unlikely]] {
      std::lock_guard lock(_adding);
      fillLocked(id, key, fields);
    }
    return id;
  }
  std::lock_guard lock(_adding);
  // Another thread may have added it meanwhile: entries change only under the lock
  const Probe found = probe(key, hash, equal);
  if (found.entry == nullptr) {
    return UndefinedSymbol;
  }
  if (found.id != UndefinedSymbol) {
    fillLocked(found.id, key, fields);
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
  // The fields come from the key. Fields that the key doesn't have (a newer version, a derived type) stay 0 until a
  // longer key fills them.
  copyFields(target, key, 0, fields);
  if (fill != nullptr) {
    fill(target, fillContext);
  }
  std::atomic_ref<uint32_t>(_filled[id]).store(fields, std::memory_order_relaxed); // published with the entry below
  if (fields < _minFilled.load(std::memory_order_relaxed)) {
    _minFilled.store(fields, std::memory_order_relaxed); // before the entry: a thread that finds the symbol sees it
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

SymbolId SymbolStore::internRecord(const void *record, uint32_t fixedSize, void *key, uint32_t filled) {
  // The fields in the version of the table, then the same symbol in it (found, or added)
  std::memset(key, 0, _info.size);
  const uint32_t size = std::min({fixedSize, filled, _info.size});
  std::memcpy(key, record, size);
  const Received received{&_info, static_cast<const std::byte *>(record)};
  const bool arrays = _info.dims != 0 && fixedSize >= _info.dimsOffset + _info.dims * sizeof(Dim);
  return intern(key, size, _info.symbolHash(key), _info.symbolEqual, arrays ? &copyArrays : nullptr, &received);
}

uint32_t sharedPrefix(const ShmSegment &symbols, const RecordInfo &ours) {
  const ShmHeader &header = symbols.header();
  const uint64_t offset = header.params[3], count = header.params[4], identity = header.params[5];
  if (offset == 0) {
    const SymbolLevel level{header.type, header.version, header.recordSize};
    return commonPrefix({&level, 1}, 0, ours);
  }
  if (offset % 8 != 0 || count == 0 || count > MaxSymbolLevels || identity >= count ||
      offset + count * sizeof(SymbolLevel) > symbols.payloadSize()) {
    return 0;
  }
  SymbolLevel levels[MaxSymbolLevels];
  std::memcpy(levels, static_cast<const std::byte *>(symbols.payload()) + offset, count * sizeof(SymbolLevel));
  if (levels[0].type != header.type || levels[0].size != header.recordSize) {
    return 0;
  }
  // A parent's struct is a start of the record: never more, whatever the levels say
  return std::min(commonPrefix({levels, count}, levels[identity].type, ours), header.recordSize);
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
