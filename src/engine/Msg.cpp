#include "native/engine/Msg.hpp"

namespace native::engine {

bool initMsg(const MsgInfo &info, void *buffer, uint64_t bufferSize, const uint32_t *capacities) {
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

bool validMsg(uint32_t dims, uint32_t fixedSize, const void *msg, uint64_t size) {
  if (dims > MaxDims || size < fixedSize || fixedSize < dims * sizeof(Dim) ||
      (reinterpret_cast<uintptr_t>(msg) & 7) != 0) {
    return false;
  }
  const Dim *dim = static_cast<const Dim *>(msg);
  for (uint32_t k = 0; k < dims; ++k) {
    const Dim &d = dim[k];
    if (d.count > d.capacity || d.elemSize == 0 || (d.offset & 7) != 0 || d.offset < fixedSize ||
        uint64_t(d.offset) + uint64_t(d.count) * d.elemSize > size) {
      return false;
    }
  }
  return true;
}

} // namespace native::engine
