#include "native/engine/Dispatcher.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace native::engine {

namespace {

constexpr uint32_t MaxDepth = 4;
constexpr uint32_t NoRoute = UINT32_MAX;

uint64_t mix(uint64_t x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

std::string describe(const MsgInfo &info) {
  return std::string(info.type) + " version " + std::to_string(info.version) + " (" + std::to_string(info.size) +
         " bytes)";
}

/// The subscriber can read the message of the publisher as it is
bool readsAsIs(const MsgInfo &pub, const MsgInfo &sub) {
  if (pub.size < sub.size) {
    return false;
  }
  for (uint32_t k = 0; k < sub.dims; ++k) {
    if (pub.elemSize[k] < sub.elemSize[k]) {
      return false;
    }
  }
  return true;
}

/// Size of the message converted to sub, with the largest arrays
uint64_t convertedSize(const MsgInfo &sub, const std::vector<uint32_t> &capacities) {
  return requiredSize(sub, capacities.data());
}

/// Copies msg, sent as pub, in the layout of sub. The arrays are compacted, new fields are 0.
void convert(const MsgInfo &pub, const MsgInfo &sub, const void *msg, std::byte *out) {
  const auto *in = static_cast<const std::byte *>(msg);
  const uint64_t fixed = align8(sub.size);
  std::memset(out, 0, fixed);
  std::memcpy(out, in, std::min(pub.size, sub.size));
  uint64_t offset = fixed;
  for (uint32_t k = 0; k < sub.dims; ++k) {
    const Dim from = reinterpret_cast<const Dim *>(in)[k];
    const uint32_t elemSize = sub.elemSize[k];
    const uint32_t copied = std::min(from.elemSize, elemSize);
    std::byte *to = out + offset;
    if (copied == elemSize && from.elemSize == elemSize) {
      std::memcpy(to, in + from.offset, static_cast<uint64_t>(from.count) * elemSize);
    } else {
      for (uint32_t i = 0; i < from.count; ++i) {
        std::byte *elem = to + static_cast<uint64_t>(i) * elemSize;
        std::memcpy(elem, in + from.offset + static_cast<uint64_t>(i) * from.elemSize, copied);
        std::memset(elem + copied, 0, elemSize - copied);
      }
    }
    Dim &dim = reinterpret_cast<Dim *>(out)[k];
    dim = {static_cast<uint32_t>(offset), from.count, from.count, elemSize};
    offset += align8(static_cast<uint64_t>(from.count) * elemSize);
  }
}

} // namespace

struct Dispatcher::Channel {
  MsgId id;
  const MsgInfo *main = nullptr; ///< used by publish(id, msg)
  std::vector<const MsgInfo *> versions;
  std::vector<uint32_t> capacities;
  struct Subscription {
    const MsgInfo *info;
    Handler handler;
    void *context;
  };
  std::vector<Subscription> subscriptions;
  std::vector<uint32_t> routes;
};

struct Dispatcher::Route {
  const MsgInfo *info;
  Channel *channel;
  struct Target {
    Handler handler;
    void *context;
    const MsgInfo *convertTo; ///< nullptr: the subscriber reads the message as it is
  };
  std::vector<Target> targets;
};

Dispatcher::Dispatcher() = default;
Dispatcher::~Dispatcher() = default;

Dispatcher::Channel &Dispatcher::channel(MsgId id) {
  for (std::unique_ptr<Channel> &channel : _channels) {
    if (channel->id == id) {
      return *channel;
    }
  }
  _channels.push_back(std::make_unique<Channel>());
  _channels.back()->id = id;
  return *_channels.back();
}

const MsgInfo *Dispatcher::keep(const MsgInfo &info) {
  if (_started) {
    throw std::logic_error("the dispatcher is started: " + describe(info));
  }
  Channel &ch = channel(info.id);
  for (const MsgInfo *known : ch.versions) {
    if (known->version == info.version && known->size == info.size && known->elemSize == info.elemSize) {
      return known;
    }
  }
  _infos.push_back(info);
  ch.versions.push_back(&_infos.back());
  return &_infos.back();
}

void Dispatcher::addMessage(const MsgInfo &info) {
  const MsgInfo *kept = keep(info);
  Channel &ch = channel(info.id);
  if (ch.main != nullptr && ch.main != kept) {
    throw std::invalid_argument("two messages for publish by ID: " + describe(*ch.main) + " and " + describe(info));
  }
  ch.main = kept;
}

void Dispatcher::setCapacities(MsgId id, std::span<const uint32_t> capacities) {
  if (_started) {
    throw std::logic_error("the dispatcher is started");
  }
  Channel &ch = channel(id);
  if (ch.capacities.size() < capacities.size()) {
    ch.capacities.resize(capacities.size(), 0);
  }
  for (size_t k = 0; k < capacities.size(); ++k) {
    ch.capacities[k] = std::max(ch.capacities[k], capacities[k]);
  }
}

void Dispatcher::subscribe(const MsgInfo &info, Handler handler, void *context) {
  const MsgInfo *kept = keep(info);
  channel(info.id).subscriptions.push_back({kept, handler, context});
}

uint32_t Dispatcher::addRoute(const MsgInfo &info) {
  const MsgInfo *kept = keep(info);
  Channel &ch = channel(info.id);
  for (uint32_t index : ch.routes) {
    if (_routes[index].info == kept) {
      return index;
    }
  }
  _routes.push_back({kept, &ch, {}});
  ch.routes.push_back(static_cast<uint32_t>(_routes.size() - 1));
  return static_cast<uint32_t>(_routes.size() - 1);
}

Publisher Dispatcher::publisher(const MsgInfo &info) { return Publisher(this, addRoute(info)); }

void Dispatcher::start() {
  if (_started) {
    return;
  }
  // All versions of an ID: same type and arrays, a newer version is not smaller
  std::vector<std::pair<std::string_view, MsgId>> types;
  for (const std::unique_ptr<Channel> &ch : _channels) {
    const MsgInfo *first = ch->versions.empty() ? nullptr : ch->versions.front();
    if (first == nullptr) {
      throw std::invalid_argument("capacities for message ID " + std::to_string(ch->id) + " without message");
    }
    for (const auto &[type, id] : types) {
      if (type == first->type && id != ch->id) {
        throw std::invalid_argument("type " + std::string(first->type) + " has two IDs");
      }
    }
    types.emplace_back(first->type, ch->id);
    for (const MsgInfo *a : ch->versions) {
      if (a->type != first->type) {
        throw std::invalid_argument("same ID, different types: " + describe(*first) + " and " + describe(*a));
      }
      if (a->dims != first->dims) {
        throw std::invalid_argument("versions with different arrays: " + describe(*first) + " and " + describe(*a));
      }
      for (const MsgInfo *b : ch->versions) {
        if (a == b || a->version > b->version) {
          continue;
        }
        // a is older than b, or another struct of the same version
        const bool sameVersion = a->version == b->version;
        bool fits = sameVersion ? a->size == b->size : a->size <= b->size;
        for (uint32_t k = 0; k < a->dims; ++k) {
          fits = fits && (sameVersion ? a->elemSize[k] == b->elemSize[k] : a->elemSize[k] <= b->elemSize[k]);
        }
        if (!fits) {
          throw std::invalid_argument("a newer version must only add fields at the end: " + describe(*a) + " and " +
                                      describe(*b));
        }
      }
    }
    if (ch->main == nullptr && !ch->routes.empty()) {
      ch->main = _routes[ch->routes.front()].info;
    }
    if (ch->main != nullptr) {
      addRoute(*ch->main);
    }
    if (first->dims > 0 && !ch->routes.empty() && ch->capacities.size() != first->dims) {
      throw std::invalid_argument("no capacities for " + describe(*first));
    }
  }

  // Targets of each route, and the memory for conversions
  uint64_t largest = 0;
  for (Route &route : _routes) {
    for (const Channel::Subscription &sub : route.channel->subscriptions) {
      const MsgInfo *convertTo = readsAsIs(*route.info, *sub.info) ? nullptr : sub.info;
      if (convertTo != nullptr) {
        largest = std::max(largest, convertedSize(*convertTo, route.channel->capacities));
      }
      route.targets.push_back({sub.handler, sub.context, convertTo});
    }
  }
  _scratchSize = largest * MaxDepth;
  if (_scratchSize > 0) {
    _scratch = std::make_unique<uint64_t[]>(_scratchSize / 8);
  }

  // ID -> route of publish(id, msg)
  uint64_t size = 8;
  while (size < _channels.size() * 2) {
    size *= 2;
  }
  _table.assign(size, Slot{0, NoRoute});
  _mask = size - 1;
  for (const std::unique_ptr<Channel> &ch : _channels) {
    if (ch->main == nullptr) {
      continue;
    }
    uint64_t i = mix(ch->id) & _mask;
    while (_table[i].route != NoRoute) {
      i = (i + 1) & _mask;
    }
    _table[i] = {ch->id, addRoute(*ch->main)};
  }
  _started = true;
}

PublishResult Dispatcher::publish(MsgId id, const void *msg) {
  if (!_started) {
    return PublishResult::NotStarted;
  }
  for (uint64_t i = mix(id) & _mask;; i = (i + 1) & _mask) {
    const Slot &slot = _table[i];
    if (slot.route == NoRoute) {
      return PublishResult::UnknownId;
    }
    if (slot.id == id) {
      return route(slot.route, msg);
    }
  }
}

PublishResult Dispatcher::route(uint32_t index, const void *msg) {
  if (!_started) {
    return PublishResult::NotStarted;
  }
  const Route &route = _routes[index];
  const MsgInfo &info = *route.info;
  for (uint32_t k = 0; k < info.dims; ++k) {
    const Dim &dim = static_cast<const Dim *>(msg)[k];
    if (dim.elemSize != info.elemSize[k] || dim.count > dim.capacity || dim.count > route.channel->capacities[k] ||
        dim.offset < info.size || (dim.offset & 7) != 0) {
      return PublishResult::Invalid;
    }
  }
  for (const Route::Target &target : route.targets) {
    if (target.convertTo == nullptr) {
      target.handler(target.context, msg);
      continue;
    }
    if (_depth == MaxDepth) {
      return PublishResult::TooDeep;
    }
    const uint64_t size = convertedSize(*target.convertTo, route.channel->capacities);
    std::byte *out = reinterpret_cast<std::byte *>(_scratch.get()) + _scratchTop;
    convert(info, *target.convertTo, msg, out);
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
    target.handler(target.context, out);
  }
  return PublishResult::Ok;
}

} // namespace native::engine
