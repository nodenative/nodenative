#include "native/engine/Symbol.hpp"
#include "native/log.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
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

/// Bytes [begin, end) of a and b differ: the few bytes of a level, in words, without a call. Stops at the first
/// difference, which also keeps the compiler from a vector loop and its checks for these few bytes.
NN_ALWAYS_INLINE bool bytesDiffer(const std::byte *a, const std::byte *b, uint32_t begin, uint32_t end) {
  uint64_t i = begin; // 64 bits: begin may be UINT32_MAX
  for (; i + 8 <= end; i += 8) {
    uint64_t x;
    uint64_t y;
    std::memcpy(&x, a + i, sizeof(x));
    std::memcpy(&y, b + i, sizeof(y));
    if (x != y) {
      return true;
    }
  }
  for (; i < end; ++i) {
    if (a[i] != b[i]) {
      return true;
    }
  }
  return false;
}

/// The least detailed level of a symbol type that has size bytes: the type of a key of that size
std::string_view levelOf(const RecordInfo &info, uint32_t size) {
  std::string_view type = info.type;
  for (const RecordInfo *level = &info; level != nullptr && level->size >= size; level = level->parent) {
    type = level->type;
  }
  return type;
}

} // namespace

/// The keys that had other values than a symbol for fields it has filled
struct SymbolStore::Kept {
  std::mutex lock;
  std::set<std::pair<SymbolId, uint32_t>> warned;           // symbol, key size: logged
  std::optional<std::vector<detail::RecordColumn>> columns; // read the first time; empty without NN_FIELDS
};

SymbolStore::~SymbolStore() = default;

std::string detail::differentFields(
    std::span<const RecordColumn> columns, const void *a, const void *b, uint32_t begin, uint32_t end) {
  const auto *x = static_cast<const std::byte *>(a);
  const auto *y = static_cast<const std::byte *>(b);
  std::string fields;
  for (const RecordColumn &column : columns) {
    const uint32_t from = std::max(column.offset, begin);
    const uint32_t to = std::min(column.offset + column.field->size, end);
    if (from >= to) {
      continue;
    }
    bool differs = false;
    if (column.field->type == FieldType::String && from == column.offset && to == column.offset + column.field->size) {
      // A text ends at its first 0: what follows is not a value
      const auto text = [&](const std::byte *p) {
        const auto *chars = reinterpret_cast<const char *>(p + from);
        return std::string_view(chars, strnlen(chars, to - from));
      };
      differs = text(x) != text(y);
    } else {
      differs = std::memcmp(x + from, y + from, to - from) != 0;
    }
    if (differs) {
      fields += fields.empty() ? "" : ", ";
      fields += column.alias.empty() ? column.name : column.alias;
    }
  }
  return fields;
}

void SymbolStore::warnKept(SymbolId id, const void *key, uint32_t size) {
  const uint32_t begin = _identitySize;
  const uint32_t end = std::min(size, filled(id));
  std::string fields;
  {
    std::lock_guard lock(_kept->lock);
    if (_kept->warned.contains({id, size})) {
      return;
    }
    if (!_kept->columns) {
      _kept->columns.emplace(_info.fields != nullptr ? detail::recordColumns(_info)
                                                     : std::vector<detail::RecordColumn>{});
    }
    fields = _kept->columns->empty() ? "its bytes " + std::to_string(begin) + " to " + std::to_string(end)
                                     : detail::differentFields(*_kept->columns, slot(id), key, begin, end);
    if (fields.empty()) {
      return; // padding, or a text after its end: no field differs
    }
    _kept->warned.emplace(id, size);
  }
  _keptCount.fetch_add(1, std::memory_order_relaxed);
  NN_LOG_WARNING(log::logger("symbols"),
                 "symbol {} of {}: a key of {} has other values for {}, filled already: the "
                 "first values stay",
                 symbolName(_info, slot(id)), _info.type, levelOf(_info, size), fields);
}

SymbolStore::SymbolStore(const RecordInfo &info, uint64_t capacity, const uint32_t *maxDims, SharedMemory *shm)
    : _info(info), _capacity(capacity), _minFilled(info.size), _kept(std::make_unique<Kept>()) {
  const RecordInfo *identity = symbolLevel(info, info.identity);
  _identitySize = identity != nullptr ? identity->size : info.size;
  _quiet.store(_identitySize, std::memory_order_relaxed);
  _dimsBegin = info.dims != 0 ? info.dimsOffset : UINT32_MAX;
  _dimsEnd = info.dims != 0 ? info.dimsOffset + info.dims * uint32_t(sizeof(Dim)) : UINT32_MAX;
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
  _changeLog = std::make_unique<std::atomic<SymbolId>[]>(ChangeLogSize);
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

uint32_t SymbolStore::fillLocked(SymbolId id, const void *key, uint32_t size) {
  std::atomic_ref<uint32_t> filled(_filled[id]);
  const uint32_t from = filled.load(std::memory_order_relaxed); // written only under the lock
  if (size > from) {
    beginChange(id);
    copyFields(slot(id), key, from, size);
    filled.store(size, std::memory_order_release); // after the fields
    endChange();
    return from;
  }
  return size;
}

NN_ALWAYS_INLINE bool SymbolStore::keptDiffers(SymbolId id, const void *key, uint32_t end) const {
  const auto *a = static_cast<const std::byte *>(slot(id));
  const auto *b = static_cast<const std::byte *>(key);
  // Without the descriptors of the arrays, which are the table's
  return bytesDiffer(a, b, _identitySize, std::min(end, _dimsBegin)) ||
         bytesDiffer(a, b, std::max(_identitySize, _dimsEnd), end);
}

void SymbolStore::beginChange(SymbolId id) {
  static_assert((ChangeLogSize & (ChangeLogSize - 1)) == 0);
  const uint64_t n = _changeCount.load(std::memory_order_relaxed);
  // The claim, then the entry: a reader that reads the new entry (acquire) sees the claim, and knows that the change
  // the entry had, n - ChangeLogSize, is gone. Readers read the entries of the changes before n only.
  _changeClaim.store(n + 1, std::memory_order_relaxed);
  _changeLog[n & (ChangeLogSize - 1)].store(id, std::memory_order_release);
}

SymbolId SymbolStore::intern(const void *key, uint32_t keySize, uint64_t hash, Equal equal, Fill fill,
                             const void *fillContext) {
  return internKey(key, keySize, hash, equal, fill, fillContext, nullptr);
}

NN_ALWAYS_INLINE SymbolId SymbolStore::internKey(
    const void *key, uint32_t keySize, uint64_t hash, Equal equal, Fill fill, const void *fillContext, bool *differs) {
  const uint32_t fields = std::min(keySize, _info.size);
  if (const SymbolId id = find(key, hash, equal); id != UndefinedSymbol) {
    // A key that is only the identity, e.g. a name, has nothing to fill or compare, unless a symbol was added with
    // less (an older version of the identity): one load, as without the compare
    if (fields <= _quiet.load(std::memory_order_relaxed)) {
      return id;
    }
    // The bytes of the key that the symbol had filled: to compare. Filled bytes don't change, no race with a fill of
    // the next ones. A key no longer than what every symbol filled when it was added (_minFilled, which decreases
    // before the release of the ID that the find acquired) has them all, without a look at filled(id).
    uint32_t had = fields;
    if (fields > _minFilled.load(std::memory_order_relaxed)) {
      // A key longer than what every symbol filled may fill this one: a table whose keys are all of one type never
      // looks
      had = std::min(fields, filled(id));
      if (had < fields) [[unlikely]] {
        if (differs != nullptr) {
          return fillIfSame(id, key, fields, *differs);
        }
        std::lock_guard lock(_adding);
        had = fillLocked(id, key, fields);
      }
    }
    if (had > _identitySize && keptDiffers(id, key, had)) [[unlikely]] {
      if (differs != nullptr) {
        *differs = true;
      }
      warnKept(id, key, fields);
    }
    return id;
  }
  std::unique_lock lock(_adding);
  // Another thread may have added it meanwhile: entries change only under the lock
  const Probe found = probe(key, hash, equal);
  if (found.entry == nullptr) {
    return UndefinedSymbol;
  }
  if (found.id != UndefinedSymbol) {
    if (differs != nullptr) {
      lock.unlock();
      return fillIfSame(found.id, key, fields, *differs);
    }
    const uint32_t had = fillLocked(found.id, key, fields);
    lock.unlock();
    if (had > _identitySize && keptDiffers(found.id, key, had)) [[unlikely]] {
      warnKept(found.id, key, fields);
    }
    return found.id;
  }
  auto *entry = const_cast<Entry *>(found.entry);
  const uint64_t size = _size.load(std::memory_order_relaxed);
  if (size == _capacity) {
    return UndefinedSymbol;
  }
  const SymbolId id = size;
  beginChange(id);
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
    _quiet.store(std::min(fields, _identitySize), std::memory_order_relaxed);
  }
  // The size before the entry: a thread that finds the ID also finds it below size()
  _size.store(size + 1, std::memory_order_release);
  if (_sharedSize != nullptr) {
    _sharedSize->store(size + 1, std::memory_order_release); // after the symbol, for the readers in other processes
  }
  entry->hash.store(hash, std::memory_order_relaxed);
  entry->id.store(id, std::memory_order_release); // after the symbol, its hash and the size
  _indexed.store(size + 1, std::memory_order_release);
  endChange();
  return id;
}

namespace {

constexpr uint32_t NeverGiven = UINT32_MAX;
constexpr uint64_t ChangeBatch = 64; // entries of the log read before their check

} // namespace

SymbolChanges::SymbolChanges(const SymbolStore &store) : _store(&store) {
  rescan();
  _rescans = 0;
}

void SymbolChanges::rescan() {
  // The log from here on, and the table as it is now: a change in between comes twice, the second time without effect
  _next = _store->changes();
  _scanNext = 0;
  _scanEnd = _store->size();
  ++_rescans;
}

bool SymbolChanges::take(SymbolId id, SymbolChange &change) {
  if (id >= _given.size()) {
    _given.resize(id + 1, NeverGiven);
  }
  const uint32_t filled = _store->filled(id); // acquire: the symbol and the fill are written
  uint32_t &given = _given[id];
  if (given != NeverGiven && filled <= given) {
    return false;
  }
  given = filled;
  change = {id, filled};
  return true;
}

size_t SymbolChanges::poll(std::span<SymbolChange> out) {
  size_t n = 0;
  while (n < out.size()) {
    if (_scanNext < _scanEnd) {
      n += take(_scanNext++, out[n]) ? 1 : 0;
      continue;
    }
    const uint64_t end = _store->changes(); // acquire: the symbols and fills of these changes are written
    if (end == _next) {
      break;
    }
    // At most one change of out per entry
    const uint64_t count = std::min({end - _next, uint64_t(out.size() - n), ChangeBatch});
    SymbolId ids[ChangeBatch];
    for (uint64_t i = 0; i < count; ++i) {
      ids[i] = _store->_changeLog[(_next + i) & (SymbolStore::ChangeLogSize - 1)].load(std::memory_order_acquire);
    }
    // A later change that wrote over one of these entries claimed its place first: the acquire of its entry shows the
    // claim, and so does the count of a reader more than the log behind. The IDs read are then not all those of the
    // changes [_next, _next + count), and may be of a symbol that is not there yet.
    if (_store->_changeClaim.load(std::memory_order_relaxed) > _next + SymbolStore::ChangeLogSize) {
      rescan();
      continue;
    }
    _next += count;
    for (uint64_t i = 0; i < count; ++i) {
      n += take(ids[i], out[n]) ? 1 : 0;
    }
  }
  return n;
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

SymbolId SymbolStore::fillRecord(const void *record, uint32_t fixedSize, void *key, uint32_t filled) {
  std::memset(key, 0, _info.size);
  std::memcpy(key, record, std::min({fixedSize, filled, _info.size}));
  if (find(key, _info.symbolHash(key), _info.symbolEqual) == UndefinedSymbol) {
    return UndefinedSymbol;
  }
  return internRecord(record, fixedSize, key, filled); // finds it again: a symbol stays in its table
}

SymbolId SymbolStore::fillIfSame(SymbolId id, const void *key, uint32_t size, bool &differs) {
  {
    std::lock_guard lock(_adding);
    // What the symbol filled now, which fills only change under the lock: the key changes nothing if it differs
    const uint32_t had = std::min(size, std::atomic_ref<uint32_t>(_filled[id]).load(std::memory_order_relaxed));
    differs = had > _identitySize && keptDiffers(id, key, had);
    if (!differs) {
      fillLocked(id, key, size);
    }
  }
  if (differs) {
    warnKept(id, key, size);
  }
  return id;
}

SymbolId
SymbolStore::internRecordIfSame(const void *record, uint32_t fixedSize, uint32_t filled, void *key, bool &differs) {
  differs = false;
  std::memset(key, 0, _info.size);
  const uint32_t size = std::min({fixedSize, filled, _info.size});
  std::memcpy(key, record, size);
  const Received received{&_info, static_cast<const std::byte *>(record)};
  const bool arrays = _info.dims != 0 && fixedSize >= _info.dimsOffset + _info.dims * sizeof(Dim);
  return internKey(key, size, _info.symbolHash(key), _info.symbolEqual, arrays ? &copyArrays : nullptr, &received,
                   &differs);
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

bool symbolsOfType(const ShmSegment &symbols, TypeId type) {
  const ShmHeader &header = symbols.header();
  if (header.type == type) {
    return true;
  }
  const uint64_t offset = header.params[3], count = header.params[4];
  if (offset == 0 || offset % 8 != 0 || count == 0 || count > MaxSymbolLevels ||
      offset + count * sizeof(SymbolLevel) > symbols.payloadSize()) {
    return false;
  }
  SymbolLevel levels[MaxSymbolLevels];
  std::memcpy(levels, static_cast<const std::byte *>(symbols.payload()) + offset, count * sizeof(SymbolLevel));
  return std::ranges::any_of(std::span(levels, count), [&](const SymbolLevel &level) { return level.type == type; });
}

uint32_t identitySize(const RecordInfo &info) {
  const RecordInfo *identity = symbolLevel(info, info.identity);
  return identity != nullptr ? identity->size : info.size;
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
