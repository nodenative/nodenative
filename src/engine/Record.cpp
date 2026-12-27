#include "native/engine/Record.hpp"

#include <algorithm>
#include <string>

namespace native::engine {

bool initRecord(const RecordInfo &info, void *buffer, uint64_t bufferSize, const uint32_t *capacities) {
  const uint64_t required = requiredSize(info, capacities);
  if (required > bufferSize || required > UINT32_MAX) {
    return false;
  }
  setDefaults(info, buffer, 0);
  std::memset(static_cast<std::byte *>(buffer) + info.size, 0, required - info.size);
  Dim *dims = dimsOf(info, buffer);
  uint64_t offset = align8(info.size);
  for (uint32_t k = 0; k < info.dims; ++k) {
    dims[k] = {uint32_t(offset), 0, capacities[k], info.elemSize[k]};
    offset += align8(uint64_t(capacities[k]) * info.elemSize[k]);
  }
  return true;
}

bool validRecord(uint32_t dims, uint32_t dimsOffset, uint32_t fixedSize, const void *record, uint64_t size) {
  if (dims > MaxDims || size < fixedSize || fixedSize < dimsOffset + dims * sizeof(Dim) || (dimsOffset & 3) != 0 ||
      (reinterpret_cast<uintptr_t>(record) & 7) != 0) {
    return false;
  }
  const Dim *dim = reinterpret_cast<const Dim *>(static_cast<const std::byte *>(record) + dimsOffset);
  for (uint32_t k = 0; k < dims; ++k) {
    const Dim &d = dim[k];
    if (d.count > d.capacity || d.elemSize == 0 || (d.offset & 7) != 0 || d.offset < fixedSize ||
        uint64_t(d.offset) + uint64_t(d.count) * d.elemSize > size) {
      return false;
    }
  }
  return true;
}

bool readsAsIs(const RecordInfo &from, const RecordInfo &to) {
  if (from.size < to.size) {
    return false;
  }
  for (uint32_t k = 0; k < to.dims; ++k) {
    if (from.elemSize[k] < to.elemSize[k]) {
      return false;
    }
  }
  return true;
}

uint64_t detail::convertArrays(const RecordInfo &to, const std::byte *in, std::byte *out, uint64_t offset) {
  for (uint32_t k = 0; k < to.dims; ++k) {
    const Dim from = dimsOf(to, in)[k]; // at the same place in all versions
    const uint32_t elemSize = to.elemSize[k];
    const uint32_t copied = std::min(from.elemSize, elemSize);
    const auto *defaults = static_cast<const std::byte *>(to.elemDefaults[k]);
    std::byte *target = out + offset;
    if (from.elemSize == elemSize) {
      std::memcpy(target, in + from.offset, uint64_t(from.count) * elemSize);
    } else {
      for (uint32_t i = 0; i < from.count; ++i) {
        std::byte *elem = target + uint64_t(i) * elemSize;
        std::memcpy(elem, in + from.offset + uint64_t(i) * from.elemSize, copied);
        if (defaults != nullptr) {
          std::memcpy(elem + copied, defaults + copied, elemSize - copied);
        } else {
          std::memset(elem + copied, 0, elemSize - copied);
        }
      }
    }
    dimsOf(to, out)[k] = {uint32_t(offset), from.count, from.count, elemSize};
    offset += align8(uint64_t(from.count) * elemSize);
  }
  return offset;
}

std::string versionConflict(const RecordInfo &a, const RecordInfo &b) {
  if (a.id != b.id) {
    return a.type == b.type ? "type " + std::string(a.type) + " has two IDs" : std::string();
  }
  if (a.type != b.type) {
    return "same ID, different types: " + describeRecord(a) + " and " + describeRecord(b);
  }
  if (a.dims != b.dims || (a.dims > 0 && a.dimsOffset != b.dimsOffset)) {
    return "versions with different arrays: " + describeRecord(a) + " and " + describeRecord(b);
  }
  const auto parentText = [](const RecordInfo &info) {
    return info.parent == nullptr ? std::string("no parent") : "parent " + describeRecord(*info.parent);
  };
  if ((a.parent == nullptr) != (b.parent == nullptr) ||
      (a.parent != nullptr && (a.parent->id != b.parent->id || a.parent->version != b.parent->version ||
                               a.parent->size != b.parent->size))) {
    return "versions of a derived type must have the same parent, the fields after it would move: " +
           describeRecord(a) + " has " + parentText(a) + ", " + describeRecord(b) + " has " + parentText(b);
  }
  const RecordInfo &older = a.version <= b.version ? a : b;
  const RecordInfo &newer = a.version <= b.version ? b : a;
  const bool sameVersion = a.version == b.version;
  bool fits = sameVersion ? older.size == newer.size : older.size <= newer.size;
  for (uint32_t k = 0; k < a.dims; ++k) {
    fits = fits && (sameVersion ? older.elemSize[k] == newer.elemSize[k] : older.elemSize[k] <= newer.elemSize[k]);
  }
  if (!fits) {
    return "a newer version must only add fields at the end: " + describeRecord(older) + " and " +
           describeRecord(newer);
  }
  return {};
}

std::string describeRecord(const RecordInfo &info) {
  return std::string(info.type) + " version " + std::to_string(info.version) + " (" + std::to_string(info.size) +
         " bytes)";
}

std::vector<SymbolLevel> symbolLevels(const RecordInfo &info) {
  std::vector<SymbolLevel> levels;
  for (const RecordInfo *level = &info; level != nullptr; level = level->parent) {
    levels.push_back({level->id, level->version, level->size});
  }
  return levels;
}

uint32_t identityLevel(const RecordInfo &info) {
  uint32_t index = 0;
  for (const RecordInfo *level = &info; level != nullptr && level->id != info.identity; level = level->parent) {
    ++index;
  }
  return index;
}

uint32_t commonPrefix(std::span<const SymbolLevel> theirs, TypeId identity, const RecordInfo &ours) {
  for (const SymbolLevel &level : theirs) {
    for (const RecordInfo *same = &ours; same != nullptr; same = same->parent) {
      if (same->id != level.type) {
        continue;
      }
      // The most detailed type both have. Its identity is ours unless our type has its own, below it.
      if (same->identity != ours.identity || (identity != 0 && identity != ours.identity)) {
        return 0;
      }
      return std::min(level.size, same->size);
    }
  }
  return 0;
}

} // namespace native::engine
