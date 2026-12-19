#pragma once

#include "Registry.hpp"
#include "Symbol.hpp"

#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

/// Creates the instances of the registry's types that a config activates. For now: the symbol tables.
class Engine {
public:
  /// Throws std::invalid_argument if the registry has conflicts
  explicit Engine(Registry &registry = Registry::instance());
  ~Engine();
  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;

  /// Activates a symbol type of the registry: room for capacity symbols, each with the capacities maxDims for its
  /// arrays. Throws std::invalid_argument for an unknown type, wrong maxDims, or a type activated twice.
  SymbolStore &addSymbolTable(std::string_view type, uint64_t capacity, std::span<const uint32_t> maxDims = {});

  /// The table of symbol type T. T may be an older version than the table. Throws std::logic_error if the type is not
  /// activated or T is newer than the table. Keep the result: it is a view that stays valid as long as the engine.
  template <IsSymbol T> SymbolTable<T> getSymbolTable() {
    SymbolStore *store = findSymbolStore(T::SYM_ID);
    if (store == nullptr) {
      throw std::logic_error("symbol type " + std::string(T::SYM_TYPE) + " is not activated");
    }
    if (!readsAsIs(store->info(), symInfo<T>())) {
      throw std::logic_error(describeRecord(symInfo<T>()) + " is newer than its table, " +
                             describeRecord(store->info()));
    }
    return SymbolTable<T>(*store);
  }

  SymbolStore *findSymbolStore(TypeId id);
  Registry &registry() { return _registry; }

private:
  Registry &_registry;
  std::vector<std::unique_ptr<SymbolStore>> _symbols;
};

} // namespace native::engine
