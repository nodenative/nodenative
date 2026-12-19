#pragma once

#include "Msg.hpp"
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

  /// Several versions of a type may be registered: the engine uses the newest
  template <IsMessage T> void addMessage() { add(_messages, msgInfo<T>(), "message "); }
  template <IsSymbol T> void addSymbol() { add(_symbols, symInfo<T>(), "symbol "); }

  /// The newest version of a type, nullptr if unknown
  const RecordInfo *message(std::string_view type) const { return newest(_messages, type); }
  const RecordInfo *message(TypeId id) const { return newest(_messages, id); }
  const RecordInfo *symbol(std::string_view type) const { return newest(_symbols, type); }
  const RecordInfo *symbol(TypeId id) const { return newest(_symbols, id); }

  /// Registrations that don't fit together, e.g. two types with one ID. The engine refuses to start with them.
  const std::vector<std::string> &errors() const { return _errors; }

private:
  void add(std::vector<RecordInfo> &list, const RecordInfo &info, const char *kind);
  static const RecordInfo *newest(const std::vector<RecordInfo> &list, std::string_view type);
  static const RecordInfo *newest(const std::vector<RecordInfo> &list, TypeId id);

  std::vector<RecordInfo> _messages; // all versions
  std::vector<RecordInfo> _symbols;
  std::vector<std::string> _errors;
};

} // namespace native::engine

/// Registers a message type, at namespace scope: NN_REGISTER_MSG(BookMsg)
#define NN_REGISTER_MSG(T)                                                                                             \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredMsg, __COUNTER__) =                                          \
      (::native::engine::Registry::instance().addMessage<T>(), true);

/// Registers a symbol type, at namespace scope: NN_REGISTER_SYMBOL(VenueSym)
#define NN_REGISTER_SYMBOL(T)                                                                                          \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredSymbol, __COUNTER__) =                                       \
      (::native::engine::Registry::instance().addSymbol<T>(), true);
