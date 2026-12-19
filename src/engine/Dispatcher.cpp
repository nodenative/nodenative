#include "native/engine/Dispatcher.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace native::engine {

namespace {

constexpr uint32_t MaxDepth = 4;

} // namespace

struct Dispatcher::Route {
  const MsgInfo *info;
  struct Target {
    Handler handler;
    void *context;
    const MsgInfo *convertTo; ///< nullptr: the subscriber reads the message as it is
  };
  std::vector<Target> targets;
};

Dispatcher::Dispatcher(std::string_view name, const MsgInfo &info, std::span<const uint32_t> capacities)
    : _name(name) {
  if (capacities.size() != info.dims) {
    throw std::invalid_argument("message " + _name + " of type " + std::string(info.type) + " has " +
                                std::to_string(info.dims) + " arrays, " + std::to_string(capacities.size()) +
                                " capacities given");
  }
  _main = keep(info);
  _capacities.assign(capacities.begin(), capacities.end());
  _mainRoute = addRoute(_main);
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

void Dispatcher::check(const MsgInfo &info) const {
  if (_started) {
    throw std::logic_error("message " + _name + " is started");
  }
  if (info.id != _main->id) {
    throw std::invalid_argument("message " + _name + " has type " + std::string(_main->type) + ", not " +
                                std::string(info.type));
  }
}

void Dispatcher::subscribe(const MsgInfo &info, Handler handler, void *context) {
  check(info);
  _subscriptions.push_back({keep(info), handler, context});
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

Publisher Dispatcher::publisher(const MsgInfo &info) {
  check(info);
  return Publisher(this, addRoute(keep(info)));
}

void Dispatcher::start() {
  if (_started) {
    return;
  }
  for (const MsgInfo &a : _infos) {
    for (const MsgInfo &b : _infos) {
      if (std::string conflict = versionConflict(a, b); !conflict.empty()) {
        throw std::invalid_argument("message " + _name + ": " + conflict);
      }
    }
  }
  // Targets of each route, and the memory for conversions
  uint64_t largest = 0;
  for (Route &route : _routes) {
    for (const Subscription &sub : _subscriptions) {
      const MsgInfo *convertTo = readsAsIs(*route.info, *sub.info) ? nullptr : sub.info;
      if (convertTo != nullptr) {
        largest = std::max(largest, requiredSize(*convertTo, _capacities.data()));
      }
      route.targets.push_back({sub.handler, sub.context, convertTo});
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
    const Dim &dim = static_cast<const Dim *>(msg)[k];
    if (dim.elemSize != info.elemSize[k] || dim.count > dim.capacity || dim.count > _capacities[k] ||
        dim.offset < info.size || (dim.offset & 7) != 0) {
      return PublishResult::Invalid;
    }
  }
  for (const Route::Target &target : route.targets) {
    if (target.convertTo == nullptr) {
      target.handler(target.context, symbol, msg);
      continue;
    }
    if (_depth == MaxDepth) {
      return PublishResult::TooDeep;
    }
    std::byte *out = reinterpret_cast<std::byte *>(_scratch.get()) + _scratchTop;
    const uint64_t size = convertRecord(info.size, *target.convertTo, msg, out);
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
  }
  return PublishResult::Ok;
}

} // namespace native::engine
