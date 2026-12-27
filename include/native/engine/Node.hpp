#pragma once

#include "Config.hpp"
#include "Engine.hpp"

#include <concepts>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

namespace native::engine {

namespace detail {
/// The class of a method: MethodClass<decltype(&BookNode::onTrade)>::type is BookNode
template <typename> struct MethodClass;
template <typename R, typename C, typename... A> struct MethodClass<R (C::*)(A...)> {
  using type = C;
};
template <typename R, typename C, typename... A> struct MethodClass<R (C::*)(A...) noexcept> {
  using type = C;
};
} // namespace detail

/// How the config describes a node
struct NodeConfig {
  std::string name;   // unique in the engine, the type if the config has no name
  std::string type;   // as registered with NN_REGISTER_NODE
  std::string thread; // empty: the engine's thread
  ConfigValue config; // the node's entry of the config: params, publish, subscribe...
};

/// A part of an application that the engine creates from the config. Several nodes can have one type, each with its
/// name and params. Nodes talk to each other only with messages.
///
/// The engine calls the phases of all its nodes, one phase after the other, in the order of the config:
///   start: init, dispatchers start, preStartReceive, startReceive, preStartPublish, startPublish
///   stop:  preStopPublish, stopPublish, preStopReceive, stopReceive (in the reverse order of the nodes)
/// So every node receives before any node publishes, and no node publishes once one stops receiving. Subscribers and
/// publishers are added in the constructor or init(): once the engine started, registerMsg and subscribeMsg throw.
///
/// If a phase throws, start() stops the nodes, then rethrows. A node then gets the stop phases of each side (receive,
/// publish) whose preStart it was called with, so its stop phases must accept a side that only partly started.
/// The phases are not on the hot path.
class NodeBase {
public:
  NodeBase(Engine &engine, const NodeConfig &config)
      : _engine(engine), _config(config), _log(log::logger(config.name)) {}
  virtual ~NodeBase() = default;
  NodeBase(const NodeBase &) = delete;
  NodeBase &operator=(const NodeBase &) = delete;

  virtual void init() {}
  virtual void preStartReceive() {}
  virtual void startReceive() {}
  virtual void preStartPublish() {}
  virtual void startPublish() {}
  virtual void preStopPublish() {}
  virtual void stopPublish() {}
  virtual void preStopReceive() {}
  virtual void stopReceive() {}

  /// A message name got its first publisher (registerMsg): the engine tells every node, the publisher included, in the
  /// order the names were registered. A node created later is told about the names registered before it, right after
  /// its constructor. A node may subscribe to the name here, e.g. a Disruptor node to the names it carries, or
  /// register other names. Only before the engine starts; not on the hot path.
  virtual void onRegisterMsg(Dispatcher &dispatcher) { (void)dispatcher; }

  const std::string &name() const { return _config.name; }
  const std::string &type() const { return _config.type; }
  const std::string &thread() const { return _config.thread; }
  /// The thread the engine runs the node on (EngineThread.hpp): its loop, pollers, sockets. nullptr without a thread:
  /// then the phases run on the thread that calls Engine::start() and stop().
  EngineThread *engineThread() const;
  /// The node's entry of the config
  const ConfigValue &config() const { return _config.config; }
  /// Its params: a null value if the config has none
  const ConfigValue &params() const { return _config.config["params"]; }
  Engine &engine() const { return _engine; }
  /// The logger of the node, named as the node: NN_LOG_INFO(logger(), "{} levels", count)
  log::Logger *logger() const { return _log; }

protected:
  // In the constructor or init(): the dispatchers keep this node as a publisher or a subscriber of the message name

  /// Publishes a message name of type T about symbols of type S, with the capacities of its arrays this node needs:
  /// keep the MsgPublisher, whose publish() takes a T and S::Id (or the Publisher, which takes any). S is NoSymbol for
  /// a message about no symbol. The first node of a name creates it (see Engine::addMessage), and the start checks that
  /// its nodes name the same symbols (Engine::registerMsg).
  template <IsMessage T, IsMsgSymbol S>
  MsgPublisher<T, S> registerMsg(std::string_view name, std::span<const uint32_t> capacities = {}) {
    return _engine.registerMsg<T, S>(*this, name, capacities);
  }
  /// registerMsg<BookMsg, StockSym>("Book", {64, 256})
  template <IsMessage T, IsMsgSymbol S>
  MsgPublisher<T, S> registerMsg(std::string_view name, std::initializer_list<uint32_t> capacities) {
    return registerMsg<T, S>(name, std::span<const uint32_t>(capacities.begin(), capacities.size()));
  }
  /// Calls a method of this node for each message: subscribeMsg<TradeMsg, StockSym, &BookNode::onTrade>("Trades"). It
  /// takes the symbol as a SymbolId, or as S::Id: void onTrade(StockSym::Id stock, const TradeMsg &trade).
  template <IsMessage T, IsMsgSymbol S, auto Method> void subscribeMsg(std::string_view name) {
    using Node = typename detail::MethodClass<decltype(Method)>::type;
    static_assert(std::derived_from<Node, NodeBase>, "Method must be a method of the node");
    _engine.subscribeMsg<T, S, Method>(static_cast<Node &>(*this), name);
  }
  /// Calls f(SymbolId, const T &), or f(S::Id, const T &), for each message. f is not copied and must live as long as
  /// the engine.
  template <IsMessage T, IsMsgSymbol S, typename F> void subscribeMsg(std::string_view name, F &f) {
    _engine.subscribeMsg<T, S>(*this, name, f);
  }

  /// The message name the config gives to a role of the node, so that nodes of one type can use different names:
  ///   config:  publish: { book: BookUS }   subscribe: { trades: TradesUS }
  ///   code:    _book = registerMsg<BookMsg, StockSym>(publishName("book"));
  ///            subscribeMsg<TradeMsg, StockSym, &BookNode::onTrade>(subscribeName("trades", "Trades"));
  /// Without the role in the config, the default name; without a default, throws ConfigError. A role of the config
  /// that the node never asks for fails the start.
  std::string publishName(std::string_view role, std::string_view defaultName = {});
  std::string subscribeName(std::string_view role, std::string_view defaultName = {});

private:
  friend class Engine;
  std::string roleName(const char *kind, std::vector<std::string> &used, std::string_view role,
                       std::string_view defaultName);
  /// Throws ConfigError for a role of the config that the node didn't ask for
  void checkRoles();

  Engine &_engine;
  NodeConfig _config;
  log::Logger *_log;
  std::vector<std::string> _publishRoles; // asked for
  std::vector<std::string> _subscribeRoles;
};

template <typename T>
concept IsNode = std::derived_from<T, NodeBase>;

/// The factory NN_REGISTER_NODE(T) uses without one: T's constructor with the same arguments
template <IsNode T> std::unique_ptr<NodeBase> createNode(Engine &engine, const NodeConfig &config) {
  return std::make_unique<T>(engine, config);
}

/// The factory of NN_REGISTER_NODE: the given one or createNode<T>
template <IsNode T> constexpr NodeFactory nodeFactory(NodeFactory factory = &createNode<T>) { return factory; }

} // namespace native::engine

/// Registers a node type, at namespace scope, as the text of T (the type of the config):
///   NN_REGISTER_NODE(BookNode)                  // created with BookNode(Engine&, const NodeConfig&)
///   NN_REGISTER_NODE(BookNode, &createBookNode) // createBookNode(Engine&, const NodeConfig&) -> unique_ptr<NodeBase>
#define NN_REGISTER_NODE(T, ...)                                                                                       \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredNode, __COUNTER__) =                                         \
      (::native::engine::Registry::instance().addNode(#T, ::native::engine::nodeFactory<T>(__VA_ARGS__)), true);
