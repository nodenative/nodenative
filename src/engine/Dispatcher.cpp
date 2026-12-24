#include "native/engine/Dispatcher.hpp"
#include "native/engine/Node.hpp"
#include "native/util/Cpu.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace native::engine {

namespace {

constexpr uint32_t MaxDepth = 4;

} // namespace

std::string Dispatcher::nameOf(const char *role, const Endpoint &endpoint) {
  if (endpoint.node == nullptr) {
    return std::string_view(role) == "reader" ? std::string("the config") : std::string(role) + " (no node)";
  }
  return std::string(role) + " " + endpoint.node->name();
}

std::string MsgSymbols::text() const {
  switch (kind) {
  case Type:
    return std::string(type->type) + (orNone ? " or none" : "");
  case None:
    return "none";
  default:
    return "any";
  }
}

struct Dispatcher::RouteTarget {
  Handler handler;
  void *context;
  const MsgInfo *convertTo; ///< nullptr: the subscriber reads the message as it is
  /// After the copy: the upgrade() of convertTo when the route's version is older, else nullptr. Chosen at start(), so
  /// that a publish neither loads nor compares the versions.
  void (*upgrade)(void *record, uint32_t fromVersion);
};

struct Dispatcher::Route {
  using Target = RouteTarget;
  const MsgInfo *info;
  std::vector<Target> targets;
};

Dispatcher::Dispatcher(std::string_view name, const MsgInfo &info, std::span<const uint32_t> capacities)
    : _name(name) {
  _main = keep(info);
  _capacities.assign(info.dims, 0);
  addCapacities(capacities);
  _mainRoute = addRoute(_main);
}

void Dispatcher::addCapacities(std::span<const uint32_t> capacities) {
  if (capacities.empty()) {
    return;
  }
  if (_started) {
    throw std::logic_error("message " + _name + " is started");
  }
  if (capacities.size() != _main->dims) {
    throw std::invalid_argument("message " + _name + " of type " + std::string(_main->type) + " has " +
                                std::to_string(_main->dims) + " arrays, " + std::to_string(capacities.size()) +
                                " capacities given");
  }
  for (size_t k = 0; k < capacities.size(); ++k) {
    _capacities[k] = std::max(_capacities[k], capacities[k]);
  }
}

Dispatcher::~Dispatcher() = default;

const MsgInfo *Dispatcher::keep(const MsgInfo &info) {
  for (const MsgInfo &known : _infos) {
    if (known.version == info.version && known.size == info.size && known.elemSize == info.elemSize) {
      return &known;
    }
  }
  _infos.push_back(info);
  return &_infos.back();
}

void Dispatcher::check(const MsgInfo &info, const NodeBase *node) const {
  if (_started) {
    throw std::logic_error("message " + _name + " is started");
  }
  if (info.id != _main->id) {
    throw std::invalid_argument("message " + _name + " has type " + std::string(_main->type) + ", not " +
                                std::string(info.type));
  }
  if (info.version > _main->version) {
    throw std::invalid_argument((node != nullptr ? "node " + node->name() : std::string("a publisher or subscriber")) +
                                " uses " + describeRecord(info) + ", newer than message " + _name + ", " +
                                describeRecord(*_main));
  }
}

void Dispatcher::subscribe(
    const MsgInfo &info, MsgSymbols symbols, Handler handler, void *context, const NodeBase *node, bool direct) {
  check(info, node);
  _subscribers.push_back({node, keep(info), symbols, direct});
  _subscriptions.push_back({handler, context});
}

uint32_t Dispatcher::addRoute(const MsgInfo *info) {
  for (uint32_t index = 0; index < _routes.size(); ++index) {
    if (_routes[index].info == info) {
      return index;
    }
  }
  _routes.push_back({info, {}});
  return uint32_t(_routes.size() - 1);
}

Publisher Dispatcher::publisher(const MsgInfo &info, MsgSymbols symbols, const NodeBase *node, bool direct) {
  check(info, node);
  const MsgInfo *kept = keep(info);
  if (std::ranges::find_if(_publishers, [&](const Endpoint &e) {
        return e.node == node && e.info == kept && e.symbols == symbols && e.direct == direct;
      }) == _publishers.end()) {
    _publishers.push_back({node, kept, symbols, direct});
  }
  return Publisher(this, addRoute(kept));
}

std::string Dispatcher::describe() const {
  std::string text = _name + " (" + std::string(_main->type) + " v" + std::to_string(_main->version) + ")";
  const auto list = [&](const char *what, std::span<const Endpoint> endpoints) {
    if (endpoints.empty()) {
      return;
    }
    text += what;
    for (size_t i = 0; i < endpoints.size(); ++i) {
      text += i == 0 ? " " : ", ";
      text += endpoints[i].node != nullptr ? endpoints[i].node->name() : std::string("(no node)");
      if (endpoints[i].info->version != _main->version) {
        text += " v" + std::to_string(endpoints[i].info->version);
      }
    }
  };
  list(": published by", _publishers);
  list(_publishers.empty() ? ": subscribed by" : "; subscribed by", _subscribers);
  return text;
}

MsgSymbols Dispatcher::symbols(std::span<const Endpoint> readers, std::string *conflict) const {
  MsgSymbols found = MsgSymbols::any();
  bool fits = true;
  // Those that take messages about no symbol too come last: they fit if the others name none
  const auto add = [&](const Endpoint &endpoint, bool late) {
    const MsgSymbols &symbols = endpoint.symbols;
    if (symbols.kind == MsgSymbols::Any || symbols.orNone != late || (late && found.kind == MsgSymbols::None)) {
      return;
    }
    if (found.kind == MsgSymbols::Any) {
      found = symbols;
    } else if (symbols.kind != found.kind) {
      fits = false;
    } else if (symbols.kind == MsgSymbols::Type) {
      if (symbols.type->id == found.type->id) {
        found = symbols.type->version > found.type->version ? symbols : found;
      } else if (symbolLevel(*symbols.type, found.type->id) != nullptr) {
        found = symbols; // derived from the one found
      } else if (symbolLevel(*found.type, symbols.type->id) == nullptr) {
        fits = false; // neither is a level of the other
      }
    }
  };
  for (const bool late : {false, true}) {
    std::ranges::for_each(_publishers, [&](const Endpoint &e) { add(e, late); });
    std::ranges::for_each(_subscribers, [&](const Endpoint &e) { add(e, late); });
    std::ranges::for_each(readers, [&](const Endpoint &e) { add(e, late); });
  }
  if (conflict != nullptr) {
    conflict->clear();
  }
  if (fits || conflict == nullptr) {
    return found;
  }
  // Each symbols with who names them, in the order they come
  std::vector<std::pair<std::string, std::string>> named;
  const auto name = [&](const char *role, const Endpoint &endpoint) {
    if (endpoint.symbols.kind == MsgSymbols::Any || (endpoint.symbols.orNone && found.kind == MsgSymbols::None)) {
      return;
    }
    std::string symbols = endpoint.symbols.text();
    auto it = std::ranges::find(named, symbols, &std::pair<std::string, std::string>::first);
    if (it == named.end()) {
      named.emplace_back(std::move(symbols), nameOf(role, endpoint));
    } else {
      it->second += ", " + nameOf(role, endpoint);
    }
  };
  std::ranges::for_each(_publishers, [&](const Endpoint &e) { name("publisher", e); });
  std::ranges::for_each(_subscribers, [&](const Endpoint &e) { name("subscriber", e); });
  std::ranges::for_each(readers, [&](const Endpoint &e) { name("reader", e); });
  for (const auto &[symbols, who] : named) {
    *conflict += (conflict->empty() ? "" : "; ") + symbols + " for " + who;
  }
  return found;
}

void Dispatcher::start() {
  if (_started) {
    return;
  }
  std::string conflict;
  symbols({}, &conflict);
  if (!conflict.empty()) {
    throw std::invalid_argument("message " + _name + ": symbols that don't fit together, " + conflict);
  }
  for (uint32_t k = 0; k < _main->dims; ++k) {
    if (_capacities[k] == 0) {
      throw std::invalid_argument("message " + _name + " has no capacity for its array " +
                                  std::string(_main->dimName[k]) + ": give it in the config or registerMsg");
    }
  }
  for (const MsgInfo &a : _infos) {
    for (const MsgInfo &b : _infos) {
      if (std::string conflict = versionConflict(a, b); !conflict.empty()) {
        throw std::invalid_argument("message " + _name + ": " + conflict);
      }
    }
  }
  // A node built with a newer struct than a node of this process publishes would read fields that nothing sets. Nodes
  // that bridge other processes or carry messages may: they get the older ones converted, with upgrade().
  for (const Endpoint &subscriber : _subscribers) {
    for (const Endpoint &publisher : _publishers) {
      if (subscriber.direct && publisher.direct && subscriber.info->version > publisher.info->version) {
        throw std::invalid_argument("message " + _name + ": " + nameOf("subscriber", subscriber) + " reads " +
                                    describeRecord(*subscriber.info) + ", newer than " +
                                    nameOf("publisher", publisher) + ", " + describeRecord(*publisher.info) +
                                    ": nothing would set its new fields");
      }
    }
  }
  // Targets of each route, and the memory for conversions
  uint64_t largest = 0;
  for (Route &route : _routes) {
    for (size_t i = 0; i < _subscribers.size(); ++i) {
      const MsgInfo *info = _subscribers[i].info;
      const MsgInfo *convertTo = readsAsIs(*route.info, *info) ? nullptr : info;
      if (convertTo != nullptr) {
        largest = std::max(largest, requiredSize(*convertTo, _capacities.data()));
      }
      const auto upgrade =
          convertTo != nullptr && route.info->version < convertTo->version ? convertTo->upgrade : nullptr;
      route.targets.push_back({_subscriptions[i].handler, _subscriptions[i].context, convertTo, upgrade});
    }
  }
  if (largest > 0) {
    _scratch = std::make_unique<uint64_t[]>(largest * MaxDepth / 8);
  }
  _started = true;
}

PublishResult Dispatcher::route(uint32_t index, SymbolId symbol, const void *msg) {
  if (!_started) {
    return PublishResult::NotStarted;
  }
  const Route &route = _routes[index];
  const MsgInfo &info = *route.info;
  for (uint32_t k = 0; k < info.dims; ++k) {
    const Dim &dim = dimsOf(info, msg)[k];
    if (dim.elemSize != info.elemSize[k] || dim.count > dim.capacity || dim.count > _capacities[k] ||
        dim.offset < info.size || (dim.offset & 7) != 0) {
      return PublishResult::Invalid;
    }
  }
  for (const Route::Target &target : route.targets) {
    if (target.convertTo == nullptr) {
      target.handler(target.context, symbol, msg);
    } else if (convertFor(target, info, symbol, msg) != PublishResult::Ok) [[unlikely]] {
      return PublishResult::TooDeep;
    }
  }
  return PublishResult::Ok;
}

NN_NOINLINE PublishResult Dispatcher::convertFor(const RouteTarget &target,
                                                 const MsgInfo &info,
                                                 SymbolId symbol,
                                                 const void *msg) {
  if (_depth == MaxDepth) {
    return PublishResult::TooDeep;
  }
  std::byte *out = reinterpret_cast<std::byte *>(_scratch.get()) + _scratchTop;
  const uint64_t size = convertRecord(info.size, *target.convertTo, msg, out);
  if (target.upgrade != nullptr) {
    target.upgrade(out, info.version);
  }
  struct Frame {
    Dispatcher &dispatcher;
    uint64_t size;
    Frame(Dispatcher &d, uint64_t s) : dispatcher(d), size(s) {
      dispatcher._scratchTop += size;
      ++dispatcher._depth;
    }
    ~Frame() {
      dispatcher._scratchTop -= size;
      --dispatcher._depth;
    }
  } frame(*this, size);
  target.handler(target.context, symbol, out);
  return PublishResult::Ok;
}

} // namespace native::engine
