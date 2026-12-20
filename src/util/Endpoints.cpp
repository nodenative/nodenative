#include "native/util/Endpoints.hpp"

#include <algorithm>
#include <stdexcept>

namespace native::util {

Endpoints::Endpoints(std::string name, std::string_view kind, uint32_t maxPublishers, uint32_t maxSubscribers)
    : _name(std::move(name)), _kind(kind), _maxPublishers(maxPublishers), _maxSubscribers(maxSubscribers) {}

void Endpoints::fail(std::string_view message) const {
  throw std::logic_error(std::string(_kind) + " " + _name + ": " + std::string(message));
}

uint32_t Endpoints::add(std::vector<std::string> &names, std::string name, uint32_t max, uint32_t count,
                        std::string_view role) {
  if (_started) {
    fail(std::string(role) + " " + name + " is added after start()");
  }
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == name && (&names == &_publishers || !_removed[i])) {
      fail("two " + std::string(role) + "s named " + name);
    }
  }
  if (count >= max) {
    std::string other;
    for (size_t i = 0; i < names.size() && other.empty(); ++i) {
      if (&names == &_publishers || !_removed[i]) {
        other = names[i];
      }
    }
    fail("has " + std::string(role) + " " + other + " already, " + name + " is one too many");
  }
  names.push_back(std::move(name));
  return uint32_t(names.size() - 1);
}

uint32_t Endpoints::addPublisherName(std::string name) {
  return add(_publishers, std::move(name), _maxPublishers, uint32_t(_publishers.size()), "publisher");
}

uint32_t Endpoints::addSubscriberName(std::string name) {
  uint32_t index = add(_subscribers, std::move(name), _maxSubscribers, _subscriberCount, "subscriber");
  _removed.push_back(false);
  ++_subscriberCount;
  return index;
}

void Endpoints::removeSubscriberName(uint32_t index) {
  if (index < _removed.size() && !_removed[index]) {
    _removed[index] = true;
    --_subscriberCount;
  }
}

std::vector<std::string> Endpoints::subscribers() const {
  std::vector<std::string> names;
  for (size_t i = 0; i < _subscribers.size(); ++i) {
    if (!_removed[i]) {
      names.push_back(_subscribers[i]);
    }
  }
  return names;
}

void Endpoints::markStarted(bool needsSubscriber) {
  if (_started) {
    fail("is started twice");
  }
  if (_publishers.empty()) {
    fail("has no publisher");
  }
  if (needsSubscriber && _subscriberCount == 0) {
    fail("has no subscriber");
  }
  _started = true;
}

std::string Endpoints::describe() const {
  auto join = [](const std::vector<std::string> &names) {
    std::string text;
    for (const auto &name : names) {
      text += (text.empty() ? "" : ", ") + name;
    }
    return text.empty() ? std::string("none") : text;
  };
  return std::string(_kind) + " " + _name + ": publishers " + join(_publishers) + "; subscribers " + join(subscribers());
}

void throwFrameTooLarge(const Endpoints &channel, uint64_t size, uint64_t max) {
  throw std::length_error(std::string(channel.kind()) + " " + channel.name() + ": frame of " + std::to_string(size) +
                          " bytes, at most " + std::to_string(max));
}

} // namespace native::util
