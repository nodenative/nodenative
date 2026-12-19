#pragma once

#include "../log.hpp"
#include "Config.hpp"
#include "Dispatcher.hpp"
#include "Registry.hpp"
#include "Symbol.hpp"

#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace native::engine {

/// Creates the instances of the registry's types that a config activates: symbol tables, message names and nodes, then
/// starts and stops the nodes (see NodeBase for the phases).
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

  /// The dispatcher of a message name, e.g. TradingStatus of type bool: the first call for a name creates it, the next
  /// ones return it. One name has one type: another type throws std::invalid_argument. Each call can give capacities
  /// for the arrays, and each array gets the largest. The dispatcher uses the newest version the registry knows.
  /// Throws std::invalid_argument for an unknown type or wrong capacities, std::logic_error to create one after start().
  Dispatcher &addMessage(std::string_view name, std::string_view type, std::span<const uint32_t> capacities = {});
  /// The same with the type T, which doesn't need to be registered
  template <IsMessage T> Dispatcher &addMessage(std::string_view name, std::span<const uint32_t> capacities = {}) {
    return addMessage(name, msgInfo<T>(), capacities);
  }
  Dispatcher &addMessage(std::string_view name, const MsgInfo &info, std::span<const uint32_t> capacities = {});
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

  /// Creates a node from its entry of the config: type, name (the type if none), thread, enabled (true if none), and
  /// what the node reads itself (params...). Returns nullptr for a node that is not enabled. Throws ConfigError for an
  /// unknown type or a name used twice, std::logic_error after start().
  NodeBase *addNode(const ConfigValue &entry);
  /// A node by name, nullptr if unknown
  NodeBase *findNode(std::string_view name);
  size_t nodeCount() const { return _nodes.size(); }

  /// The publisher of a node for a message name of type T, with the capacities the node needs: the message name is
  /// added if it is not (see addMessage), and its dispatcher keeps the node as one of its publishers.
  template <IsMessage T>
  Publisher registerMsg(const NodeBase &node, std::string_view name, std::span<const uint32_t> capacities = {}) {
    return addMessage<T>(name, capacities).template publisher<T>(&node);
  }
  /// Subscribes (node.*Method)(SymbolId, const T &) to a message name, added if it is not: a subscriber can come
  /// before the publishers. The dispatcher keeps the node as one of its subscribers.
  template <IsMessage T, auto Method, typename Node> void subscribeMsg(Node &node, std::string_view name) {
    addMessage<T>(name).template subscribe<T, Method>(node, &node);
  }
  /// Subscribes f(SymbolId, const T &) for a node. f is not copied.
  template <IsMessage T, typename F> void subscribeMsg(const NodeBase &node, std::string_view name, F &f) {
    addMessage<T>(name).template subscribe<T>(f, &node);
  }
  /// Each message name with its publishers and subscribers, one per line, sorted by name
  std::string describeMessages() const;

  /// Starts the nodes and the dispatchers: after this, no subscriber, publisher or node can be added. If a phase
  /// throws, stops the nodes and throws std::runtime_error with the node and the phase, the error of the node nested.
  /// After init, every message name needs a publisher (Dispatcher::publisher(), registerMsg()): otherwise throws
  /// std::invalid_argument with each name without one and its subscribers.
  void start();
  /// Stops the nodes, in the reverse order. Does nothing if not running. Runs every stop phase even if one throws, then
  /// throws the first error. The destructor stops a running engine, and ignores the errors.
  void stop();
  bool running() const { return _state == State::Running; }
  Registry &registry() { return _registry; }
  /// The logger "engine"
  log::Logger *logger() const { return _log; }

private:
  enum class State { Created, Running, Stopped };
  struct NodeEntry {
    std::unique_ptr<NodeBase> node;
    bool receiving = false;  // preStartReceive was called
    bool publishing = false; // preStartPublish was called
  };
  void stopNodes(std::exception_ptr &error);
  std::vector<const Dispatcher *> sortedDispatchers() const;
  void checkPublishers() const;

  Registry &_registry;
  log::Logger *_log;
  State _state = State::Created;
  bool _dispatchersStarted = false; // message names are added until then, by nodes in init() too
  std::vector<std::unique_ptr<SymbolStore>> _symbols;
  std::unordered_map<std::string, std::unique_ptr<Dispatcher>> _messages;
  std::vector<NodeEntry> _nodes; // after the dispatchers: destroyed before them
};

} // namespace native::engine
