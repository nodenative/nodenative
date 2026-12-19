#include "native/engine/Registry.hpp"

namespace native::engine {

Registry &Registry::instance() {
  static Registry registry;
  return registry;
}

void Registry::addSymbol(const RecordInfo &info) {
  for (const RecordInfo &known : _symbols) {
    if (known.id == info.id && known.version == info.version && known.size == info.size &&
        known.elemSize == info.elemSize) {
      return; // the same struct, registered twice
    }
    if (std::string conflict = versionConflict(known, info); !conflict.empty()) {
      _errors.push_back("symbol " + conflict);
    }
  }
  _symbols.push_back(info);
}

const RecordInfo *Registry::symbol(std::string_view type) const {
  const RecordInfo *newest = nullptr;
  for (const RecordInfo &info : _symbols) {
    if (info.type == type && (newest == nullptr || info.version > newest->version)) {
      newest = &info;
    }
  }
  return newest;
}

const RecordInfo *Registry::symbol(TypeId id) const {
  const RecordInfo *newest = nullptr;
  for (const RecordInfo &info : _symbols) {
    if (info.id == id && (newest == nullptr || info.version > newest->version)) {
      newest = &info;
    }
  }
  return newest;
}

} // namespace native::engine
