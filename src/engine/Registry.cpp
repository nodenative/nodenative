#include "native/engine/Registry.hpp"

namespace native::engine {

Registry &Registry::instance() {
  static Registry registry;
  return registry;
}

void Registry::add(std::vector<RecordInfo> &list, const RecordInfo &info, const char *kind) {
  for (const RecordInfo &known : list) {
    if (known.id == info.id && known.version == info.version && known.size == info.size &&
        known.elemSize == info.elemSize) {
      return; // the same struct, registered twice
    }
    if (std::string conflict = versionConflict(known, info); !conflict.empty()) {
      _errors.push_back(kind + conflict);
    }
  }
  list.push_back(info);
}

const RecordInfo *Registry::newest(const std::vector<RecordInfo> &list, std::string_view type) {
  const RecordInfo *found = nullptr;
  for (const RecordInfo &info : list) {
    if (info.type == type && (found == nullptr || info.version > found->version)) {
      found = &info;
    }
  }
  return found;
}

const RecordInfo *Registry::newest(const std::vector<RecordInfo> &list, TypeId id) {
  const RecordInfo *found = nullptr;
  for (const RecordInfo &info : list) {
    if (info.id == id && (found == nullptr || info.version > found->version)) {
      found = &info;
    }
  }
  return found;
}

} // namespace native::engine
