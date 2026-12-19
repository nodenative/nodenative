#pragma once

#include "Dispatcher.hpp"
#include "Registry.hpp"
#include "Symbol.hpp"

#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace native::engine {

/// Creates the instances of the registry's types that a config activates: symbol tables and message names.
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

  /// Adds a message name of a registered type, e.g. TradingStatus of type bool, with the capacities of its arrays. Its
  /// dispatcher uses the newest version of the type. Throws std::invalid_argument for an unknown type, wrong
  /// capacities or a name added twice.
  Dispatcher &addMessage(std::string_view name, std::string_view type, std::span<const uint32_t> capacities = {});
  /// The dispatcher of a message name, nullptr if unknown
  Dispatcher *findDispatcher(std::string_view name);
  /// The dispatcher of a message name of type T (any version). Throws std::logic_error if unknown or another type.
  template <IsMessage T> Dispatcher &getDispatcher(std::string_view name) {
    Dispatcher *dispatcher = findDispatcher(name);
    if (dispatcher == nullptr) {
      throw std::logic_error("unknown message " + std::string(name));
    }
    if (dispatcher->info().id != T::MSG_ID) {
      throw std::logic_error("message " + std::string(name) + " has type " + std::string(dispatcher->info().type) +
                             ", not " + std::string(T::MSG_TYPE));
    }
    return *dispatcher;
  }

  /// Starts the dispatchers: after this, no subscriber or publisher can be added
  void start();
  Registry &registry() { return _registry; }

private:
  Registry &_registry;
  std::vector<std::unique_ptr<SymbolStore>> _symbols;
  std::unordered_map<std::string, std::unique_ptr<Dispatcher>> _messages;
};

} // namespace native::engine
