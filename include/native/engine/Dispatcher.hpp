#pragma once

#include "Msg.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <vector>

namespace native::engine {

enum class PublishResult {
  Ok,
  UnknownId,  ///< no message with this ID was registered
  Invalid,    ///< an array is larger than its capacity, or than the capacity registered for the ID
  TooDeep,    ///< too many converted messages nested in handlers
  NotStarted, ///< start() was not called
};

class Dispatcher;

/// Publishes one version of a message without looking up its ID
class Publisher {
public:
  Publisher() = default;
  PublishResult publish(const void *msg) const;
  template <IsMessage T> PublishResult publish(const T &msg) const { return publish(static_cast<const void *>(&msg)); }

private:
  friend class Dispatcher;
  Publisher(Dispatcher *dispatcher, uint32_t route) : _dispatcher(dispatcher), _route(route) {}
  Dispatcher *_dispatcher = nullptr;
  uint32_t _route = 0;
};

/// Delivers messages by ID to the subscribers of one thread. Subscribers and publishers are added before start(), which
/// checks the versions and allocates everything: publish() doesn't allocate.
///
/// A subscriber gets the message of the publisher as it is when that has the same or a newer version, otherwise a copy in
/// its own version with the new fields set to 0.
class Dispatcher {
public:
  using Handler = void (*)(void *context, const void *msg);

  Dispatcher();
  ~Dispatcher();
  Dispatcher(const Dispatcher &) = delete;
  Dispatcher &operator=(const Dispatcher &) = delete;

  /// The version publish(id, msg) uses for its ID
  void addMessage(const MsgInfo &info);
  /// Capacities of the arrays of a message ID, one for each array. The largest of all calls is kept.
  void setCapacities(MsgId id, std::span<const uint32_t> capacities);
  void subscribe(const MsgInfo &info, Handler handler, void *context);
  Publisher publisher(const MsgInfo &info);

  /// Checks the messages and builds the routes. Throws std::invalid_argument for messages that don't fit together.
  void start();
  bool started() const { return _started; }

  PublishResult publish(MsgId id, const void *msg);
  PublishResult publish(const Publisher &publisher, const void *msg) { return route(publisher._route, msg); }

  template <IsMessage T> void addMessage() { addMessage(msgInfo<T>()); }
  template <IsMessage T> Publisher publisher() { return publisher(msgInfo<T>()); }
  template <IsMessage T> PublishResult publish(const T &msg) { return publish(T::MSG_ID, &msg); }

  /// Calls (obj.*Method)(const T &)
  template <IsMessage T, auto Method, typename Obj> void subscribe(Obj &obj) {
    subscribe(
        msgInfo<T>(),
        [](void *context, const void *msg) { (static_cast<Obj *>(context)->*Method)(*static_cast<const T *>(msg)); },
        &obj);
  }
  /// Calls f(const T &). f is not copied and must live as long as the dispatcher.
  template <IsMessage T, typename F> void subscribe(F &f) {
    subscribe(
        msgInfo<T>(), [](void *context, const void *msg) { (*static_cast<F *>(context))(*static_cast<const T *>(msg)); },
        &f);
  }

private:
  friend class Publisher;
  struct Channel;
  struct Route;
  struct Slot {
    MsgId id;
    uint32_t route;
  };

  Channel &channel(MsgId id);
  const MsgInfo *keep(const MsgInfo &info);
  uint32_t addRoute(const MsgInfo &info);
  PublishResult route(uint32_t index, const void *msg);

  std::deque<MsgInfo> _infos;
  std::vector<std::unique_ptr<Channel>> _channels;
  std::vector<Route> _routes;
  std::vector<Slot> _table; // ID -> default route, open addressing
  uint64_t _mask = 0;
  std::unique_ptr<uint64_t[]> _scratch; // converted messages, a stack for handlers that publish
  uint64_t _scratchSize = 0;
  uint64_t _scratchTop = 0;
  uint32_t _depth = 0;
  bool _started = false;
};

inline PublishResult Publisher::publish(const void *msg) const {
  return _dispatcher ? _dispatcher->publish(*this, msg) : PublishResult::NotStarted;
}

} // namespace native::engine
