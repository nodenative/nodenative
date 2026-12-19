#pragma once

#include "Symbol.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

/// The C++ types the engine can create from a config, registered before main() with the NN_REGISTER_* macros. The
/// registry is filled once and only read after.
///
/// Registrations are static objects: in a static library the linker drops object files that nothing references, and
/// their registrations with them. Link such libraries whole ($<LINK_LIBRARY:WHOLE_ARCHIVE,...>).
class Registry {
public:
  static Registry &instance();

  /// Several versions of a symbol type may be registered: its table uses the newest
  template <IsSymbol T> void addSymbol() { addSymbol(symInfo<T>()); }
  void addSymbol(const RecordInfo &info);
  /// The newest version of a symbol type, nullptr if unknown
  const RecordInfo *symbol(std::string_view type) const;
  const RecordInfo *symbol(TypeId id) const;

  /// Registrations that don't fit together, e.g. two types with one ID. The engine refuses to start with them.
  const std::vector<std::string> &errors() const { return _errors; }

private:
  std::vector<RecordInfo> _symbols; // all versions
  std::vector<std::string> _errors;
};

} // namespace native::engine

/// Registers a symbol type, at namespace scope: NN_REGISTER_SYMBOL(VenueSym)
#define NN_REGISTER_SYMBOL(T)                                                                                          \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredSymbol, __COUNTER__) =                                       \
      (::native::engine::Registry::instance().addSymbol<T>(), true);
