#pragma once

#include "Msg.hpp"
#include "Symbol.hpp"

#include <concepts>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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

/// The symbol type of a message about no symbol: registerMsg<StatusMsg, NoSymbol>. Its SymbolId is UndefinedSymbol, or
/// a number that is not the ID of a symbol.
struct NoSymbol {};

/// A symbol type (IsSymbol), or NoSymbol
template <typename S>
concept IsMsgSymbol = IsSymbol<S> || std::same_as<S, NoSymbol>;

/// The symbols that a publisher or subscriber of a message names: a symbol type, any level or version of the table
/// whose IDs the message carries, or that table itself for a node that has it (from its config); none (NoSymbol); or
/// any, for a node that carries messages without reading their symbols (Disruptor, network...). The engine checks at
/// the start that those of a message fit together.
struct MsgSymbols {
  enum Kind : uint8_t { Any, None, Type };
  Kind kind = Any;
  bool orNone = false;                ///< a Type that takes messages about no symbol too
  const RecordInfo *type = nullptr;   ///< of a Type, lives as long as the engine
  const SymbolStore *store = nullptr; ///< the table of a Type, if the node has it

  static constexpr MsgSymbols any() { return {}; }
  static constexpr MsgSymbols none() { return {None, false, nullptr, nullptr}; }
  static constexpr MsgSymbols of(const RecordInfo &type) { return {Type, false, &type, nullptr}; }
  static MsgSymbols of(const SymbolStore &store) { return {Type, false, &store.info(), &store}; }
  /// The symbols of a table, or none: a node of the config that carries several message names, and keeps their
  /// messages by symbol (those without one share a key), or gives the names of their symbols
  static MsgSymbols ofOrNone(const SymbolStore &store) { return {Type, true, &store.info(), &store}; }
  /// The type name ("equity.Stock or none"), "none" or "any"
  std::string text() const;
  bool operator==(const MsgSymbols &other) const {
    return kind == other.kind && orNone == other.orNone && store == other.store &&
           (kind != Type || (type->id == other.type->id && type->version == other.type->version));
  }
};

/// The ID of a symbol of type S, S::Id (SymbolIdOf<S>): what publishers and handlers of messages about S take. A
/// SymbolId for NoSymbol, which may be any number.
template <IsMsgSymbol S> using MsgSymbolId = std::conditional_t<IsSymbol<S>, SymbolIdOf<S>, SymbolId>;

namespace detail {
template <typename...> constexpr bool AlwaysFalse = false;
/// The symbol of a message as a handler f(Obj..., symbol, const T &) takes it: a SymbolId, or MsgSymbolId<S>
template <IsMsgSymbol S, typename T, typename F, typename... Obj> constexpr auto symbolArg(SymbolId symbol) {
  if constexpr (std::is_invocable_v<F, Obj..., SymbolId, const T &>) {
    return symbol;
  } else if constexpr (std::is_invocable_v<F, Obj..., MsgSymbolId<S>, const T &>) {
    return MsgSymbolId<S>(symbol);
  } else {
    static_assert(AlwaysFalse<F>, "a handler takes (SymbolId, const T &) or (S::Id, const T &)");
  }
}
} // namespace detail

template <IsMsgSymbol S> constexpr MsgSymbols msgSymbols() {
  if constexpr (std::same_as<S, NoSymbol>) {
    return MsgSymbols::none();
  } else {
    return MsgSymbols::of(SymInfo<S>);
  }
}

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

/// The publisher of a node for messages of type T about symbols of type S (Engine::registerMsg): publish() takes a T
/// and S::Id, the ID of a symbol of S's table, checked at compile time, and costs what Publisher::publish() costs.
/// About NoSymbol, it takes any number as the SymbolId, or none for UndefinedSymbol. Kept as a Publisher, it takes
/// any SymbolId and any struct, as before.
///
///   MsgPublisher<BookMsg, StockSym> _book = registerMsg<BookMsg, StockSym>("Book");
///   _book.publish(StockSym::Id(stocks.getIndex(stock)), book);
template <IsMessage T, IsMsgSymbol S> class MsgPublisher : public Publisher {
public:
  using Msg = T;
  using Symbol = S;
  using Id = MsgSymbolId<S>;

  MsgPublisher() = default;
  PublishResult publish(Id symbol, const T &msg) const {
    if constexpr (IsSymbol<S>) {
      return Publisher::publish(symbol.id, static_cast<const void *>(&msg));
    } else {
      return Publisher::publish(symbol, static_cast<const void *>(&msg));
    }
  }
  /// A message about no symbol: UndefinedSymbol
  PublishResult publish(const T &msg) const
    requires std::same_as<S, NoSymbol>
  {
    return Publisher::publish(UndefinedSymbol, static_cast<const void *>(&msg));
  }

private:
  friend class Dispatcher;
  explicit MsgPublisher(const Publisher &publisher) : Publisher(publisher) {}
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
  /// A subscriber or a publisher. node is nullptr outside a node, e.g. in a test. direct: built with the struct of its
  /// version (the templates: publisher<T, S>, subscribe<T, S, ...>); the others bridge other processes or carry
  /// messages for other nodes.
  struct Endpoint {
    const NodeBase *node;
    const MsgInfo *info;
    MsgSymbols symbols;
    bool direct = false;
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
  /// std::logic_error once started. direct: see Endpoint, and start().
  void subscribe(const MsgInfo &info,
                 MsgSymbols symbols,
                 Handler handler,
                 void *context,
                 const NodeBase *node = nullptr,
                 bool direct = false);
  /// A node publishing one version with the same symbols twice is kept once
  Publisher publisher(const MsgInfo &info, MsgSymbols symbols, const NodeBase *node = nullptr, bool direct = false);

  /// In the order they were added
  std::span<const Endpoint> subscribers() const { return _subscribers; }
  std::span<const Endpoint> publishers() const { return _publishers; }
  /// The name, the type and who publishes and subscribes, e.g.
  /// "TradingStatus (bool v1): published by status; subscribed by watch, risk v2"
  std::string describe() const;

  /// The symbols of the message: the most derived symbol type its publishers, subscribers and readers name (readers:
  /// nodes that read it through a Disruptor or LVC node), none, or any if they all carry any. Sets conflict, if not
  /// nullptr, to why they don't fit together: types of two tables (neither is a level of the other), or a type and
  /// none, e.g. "equity.Stock for publisher feed; equity.Order for subscriber risk". Empty if they do.
  MsgSymbols symbols(std::span<const Endpoint> readers = {}, std::string *conflict = nullptr) const;

  /// "publisher feed", "subscriber risk", "reader x"; "the config" for a reader without a node
  static std::string nameOf(const char *role, const Endpoint &endpoint);

  /// Checks the versions and the symbols, and builds the routes. Throws std::invalid_argument for versions or symbols
  /// that don't fit together, or an array without capacity. A direct subscriber may not be newer than a direct
  /// publisher: nothing would set its new fields. The others get the messages of an older version converted, with the
  /// upgrade() of their struct (RecordInfo::upgrade).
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
  /// A publisher of T about symbols of type S (NoSymbol for none): its publish() takes S::Id
  template <IsMessage T, IsMsgSymbol S> MsgPublisher<T, S> publisher(const NodeBase *node = nullptr) {
    return MsgPublisher<T, S>(publisher(msgInfo<T>(), msgSymbols<S>(), node, true));
  }

  /// Calls (obj.*Method)(SymbolId, const T &), with symbols of type S (NoSymbol for none). The method may take S::Id
  /// instead of the SymbolId.
  template <IsMessage T, IsMsgSymbol S, auto Method, typename Obj>
  void subscribe(Obj &obj, const NodeBase *node = nullptr) {
    subscribe(
        msgInfo<T>(), msgSymbols<S>(),
        [](void *context, SymbolId symbol, const void *msg) {
          (static_cast<Obj *>(context)->*Method)(detail::symbolArg<S, T, decltype(Method), Obj &>(symbol),
                                                 *static_cast<const T *>(msg));
        },
        &obj, node, true);
  }
  /// Calls f(SymbolId, const T &), or f(S::Id, const T &). f is not copied and must live as long as the dispatcher.
  template <IsMessage T, IsMsgSymbol S, typename F> void subscribe(F &f, const NodeBase *node = nullptr) {
    subscribe(
        msgInfo<T>(), msgSymbols<S>(),
        [](void *context, SymbolId symbol, const void *msg) {
          (*static_cast<F *>(context))(detail::symbolArg<S, T, F &>(symbol), *static_cast<const T *>(msg));
        },
        &f, node, true);
  }

private:
  friend class Publisher;
  struct RouteTarget;
  struct Route;

  const MsgInfo *keep(const MsgInfo &info);
  void check(const MsgInfo &info, const NodeBase *node) const;
  uint32_t addRoute(const MsgInfo *info);
  PublishResult route(uint32_t index, SymbolId symbol, const void *msg);
  // A subscriber of a newer version: the copy, then its call. Out of the loop of route(), which keeps its registers for
  // the subscribers that read the message as it is.
  PublishResult convertFor(const RouteTarget &target, const MsgInfo &info, SymbolId symbol, const void *msg);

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
