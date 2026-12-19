#include "native/engine/Record.hpp"

#include <algorithm>
#include <string>

namespace native::engine {

bool initRecord(const RecordInfo &info, void *buffer, uint64_t bufferSize, const uint32_t *capacities) {
  const uint64_t required = requiredSize(info, capacities);
  if (required > bufferSize || required > UINT32_MAX) {
    return false;
  }
  std::memset(buffer, 0, required);
  Dim *dims = static_cast<Dim *>(buffer);
  uint64_t offset = align8(info.size);
  for (uint32_t k = 0; k < info.dims; ++k) {
    dims[k] = {uint32_t(offset), 0, capacities[k], info.elemSize[k]};
    offset += align8(uint64_t(capacities[k]) * info.elemSize[k]);
  }
  return true;
}

bool validRecord(uint32_t dims, uint32_t fixedSize, const void *record, uint64_t size) {
  if (dims > MaxDims || size < fixedSize || fixedSize < dims * sizeof(Dim) ||
      (reinterpret_cast<uintptr_t>(record) & 7) != 0) {
    return false;
  }
  const Dim *dim = static_cast<const Dim *>(record);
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

uint64_t convertRecord(uint32_t fromSize, const RecordInfo &to, const void *record, void *buffer) {
  const auto *in = static_cast<const std::byte *>(record);
  auto *out = static_cast<std::byte *>(buffer);
  const uint64_t fixed = align8(to.size);
  std::memset(out, 0, fixed);
  std::memcpy(out, in, std::min(fromSize, to.size));
  uint64_t offset = fixed;
  for (uint32_t k = 0; k < to.dims; ++k) {
    const Dim from = reinterpret_cast<const Dim *>(in)[k];
    const uint32_t elemSize = to.elemSize[k];
    const uint32_t copied = std::min(from.elemSize, elemSize);
    std::byte *target = out + offset;
    if (from.elemSize == elemSize) {
      std::memcpy(target, in + from.offset, uint64_t(from.count) * elemSize);
    } else {
      for (uint32_t i = 0; i < from.count; ++i) {
        std::byte *elem = target + uint64_t(i) * elemSize;
        std::memcpy(elem, in + from.offset + uint64_t(i) * from.elemSize, copied);
        std::memset(elem + copied, 0, elemSize - copied);
      }
    }
    reinterpret_cast<Dim *>(out)[k] = {uint32_t(offset), from.count, from.count, elemSize};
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
  if (a.dims != b.dims) {
    return "versions with different arrays: " + describeRecord(a) + " and " + describeRecord(b);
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

} // namespace native::engine
