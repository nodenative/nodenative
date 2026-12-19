#pragma once

#include "Msg.hpp"
#include "Symbol.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

enum class PublishResult {
  Ok,
  WrongType,  ///< the struct is not the version the message name was created with
  Invalid,    ///< an array is larger than its capacity, or than the capacity of the message name
  TooDeep,    ///< too many converted messages nested in handlers
  NotStarted, ///< start() was not called
};

class Dispatcher;
class NodeBase;

/// Publishes one version of a message, e.g. an older one than the dispatcher's
class Publisher {
public:
  Publisher() = default;
  PublishResult publish(SymbolId symbol, const void *msg) const;
  template <IsMessage T> PublishResult publish(SymbolId symbol, const T &msg) const {
    return publish(symbol, static_cast<const void *>(&msg));
  }

private:
  friend class Dispatcher;
  Publisher(Dispatcher *dispatcher, uint32_t route) : _dispatcher(dispatcher), _route(route) {}
  Dispatcher *_dispatcher = nullptr;
  uint32_t _route = 0;
};

/// One named message, e.g. TradingStatus or ConnectionStatus, which can both be a BoolMsg. Delivers what is published,
/// with the symbol it is about, to the subscribers of one thread. Subscribers and publishers are added before start(),
/// which allocates everything: publish() doesn't allocate.
///
/// A subscriber gets the message as it is when the publisher has the same or a newer version, otherwise a copy in its
/// own version with the new fields set to 0.
///
/// It keeps who subscribes and publishes, with the version each uses: the engine and tools show the graph of the nodes
/// with it.
class Dispatcher {
public:
  using Handler = void (*)(void *context, SymbolId symbol, const void *msg);
  /// A subscriber or a publisher. node is nullptr outside a node, e.g. in a test.
  struct Endpoint {
    const NodeBase *node;
    const MsgInfo *info;
  };

  /// A message name of a type, in the version publish() uses, with the capacities of its arrays: one for each, or
  /// none to give them later with addCapacities(). Throws std::invalid_argument for wrong capacities.
  Dispatcher(std::string_view name, const MsgInfo &info, std::span<const uint32_t> capacities = {});
  ~Dispatcher();
  Dispatcher(const Dispatcher &) = delete;
  Dispatcher &operator=(const Dispatcher &) = delete;

  const std::string &name() const { return _name; }
  /// The message type: one per name
  TypeId id() const { return _main->id; }
  std::string_view type() const { return _main->type; }
  const MsgInfo &info() const { return *_main; }
  std::span<const uint32_t> capacities() const { return _capacities; }
  /// Raises the capacities to these, e.g. those of another publisher: each array gets the largest. Throws
  /// std::invalid_argument for the wrong number of capacities, std::logic_error once started.
  void addCapacities(std::span<const uint32_t> capacities);

  /// Throws std::invalid_argument for another message type or a newer version than the dispatcher's (the config's),
  /// std::logic_error once started
  void subscribe(const MsgInfo &info, Handler handler, void *context, const NodeBase *node = nullptr);
  /// A node publishing one version twice is kept once
  Publisher publisher(const MsgInfo &info, const NodeBase *node = nullptr);

  /// In the order they were added
  std::span<const Endpoint> subscribers() const { return _subscribers; }
  std::span<const Endpoint> publishers() const { return _publishers; }
  /// The name, the type and who publishes and subscribes, e.g.
  /// "TradingStatus (bool v1): published by status; subscribed by watch, risk v2"
  std::string describe() const;

  /// Checks the versions and builds the routes. Throws std::invalid_argument for versions that don't fit together, or
  /// an array without capacity.
  void start();
  bool started() const { return _started; }

  /// Publishes in the version of the dispatcher
  PublishResult publish(SymbolId symbol, const void *msg) { return route(_mainRoute, symbol, msg); }
  PublishResult publish(const Publisher &publisher, SymbolId symbol, const void *msg) {
    return route(publisher._route, symbol, msg);
  }

  /// T must be the version of the dispatcher
  template <IsMessage T> PublishResult publish(SymbolId symbol, const T &msg) {
    const MsgInfo &info = msgInfo<T>();
    if (info.id != _main->id || info.version != _main->version || info.size != _main->size) {
      return PublishResult::WrongType;
    }
    return publish(symbol, static_cast<const void *>(&msg));
  }
  template <IsMessage T> Publisher publisher(const NodeBase *node = nullptr) { return publisher(msgInfo<T>(), node); }

  /// Calls (obj.*Method)(SymbolId, const T &)
  template <IsMessage T, auto Method, typename Obj> void subscribe(Obj &obj, const NodeBase *node = nullptr) {
    subscribe(
        msgInfo<T>(),
        [](void *context, SymbolId symbol, const void *msg) {
          (static_cast<Obj *>(context)->*Method)(symbol, *static_cast<const T *>(msg));
        },
        &obj, node);
  }
  /// Calls f(SymbolId, const T &). f is not copied and must live as long as the dispatcher.
  template <IsMessage T, typename F> void subscribe(F &f, const NodeBase *node = nullptr) {
    subscribe(
        msgInfo<T>(),
        [](void *context, SymbolId symbol, const void *msg) {
          (*static_cast<F *>(context))(symbol, *static_cast<const T *>(msg));
        },
        &f, node);
  }

private:
  friend class Publisher;
  struct Route;

  const MsgInfo *keep(const MsgInfo &info);
  void check(const MsgInfo &info, const NodeBase *node) const;
  uint32_t addRoute(const MsgInfo *info);
  PublishResult route(uint32_t index, SymbolId symbol, const void *msg);

  std::string _name;
  std::deque<MsgInfo> _infos;
  const MsgInfo *_main;
  std::vector<uint32_t> _capacities;
  struct Subscription {
    Handler handler;
    void *context;
  };
  std::vector<Endpoint> _subscribers;
  std::vector<Subscription> _subscriptions; // of each subscriber
  std::vector<Endpoint> _publishers;
  std::vector<Route> _routes;
  uint32_t _mainRoute = 0;
  std::unique_ptr<uint64_t[]> _scratch; // converted messages, a stack for handlers that publish again
  uint64_t _scratchTop = 0;
  uint32_t _depth = 0;
  bool _started = false;
};

inline PublishResult Publisher::publish(SymbolId symbol, const void *msg) const {
  return _dispatcher ? _dispatcher->publish(*this, symbol, msg) : PublishResult::NotStarted;
}

} // namespace native::engine
