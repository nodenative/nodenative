#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace native::util {

/// A message in a channel between threads (SpscRing, Disruptor): a type chosen by the application and bytes. The
/// bytes are valid inside the handler that receives the frame only.
struct Frame {
  uint32_t type;
  uint32_t size;
  const void *data;

  template <typename T> const T &as() const {
    static_assert(std::is_trivially_copyable_v<T>);
    return *static_cast<const T *>(data);
  }
};

/// Frame types from this value up are used by the channels themselves.
inline constexpr uint32_t ReservedFrameTypes = 0xFFFFFF00u;

template <typename T>
concept IsFrameValue = std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>;

/// The publishers and subscribers of a channel between threads, by name. They are added before start(), which chooses
/// the algorithm from their number; a channel refuses new ones once started. Errors are std::logic_error and name
/// the channel, e.g. "SPSC ring book: ...".
class Endpoints {
public:
  const std::string &name() const { return _name; }
  std::string_view kind() const { return _kind; }
  const std::vector<std::string> &publishers() const { return _publishers; }
  /// The subscribers that were not removed, in the order they were added.
  std::vector<std::string> subscribers() const;
  uint32_t subscriberCount() const { return _subscriberCount; }
  bool started() const { return _started; }

  /// "SPSC ring book: publishers feed; subscribers strategy"
  std::string describe() const;

protected:
  Endpoints(std::string name, std::string_view kind, uint32_t maxPublishers, uint32_t maxSubscribers);
  ~Endpoints() = default;
  Endpoints(const Endpoints &) = delete;
  Endpoints &operator=(const Endpoints &) = delete;

  /// Returns the index of the new endpoint.
  uint32_t addPublisherName(std::string name);
  uint32_t addSubscriberName(std::string name);
  /// Removes a subscriber: its index is not reused. Before start(), it isn't counted by markStarted().
  void removeSubscriberName(uint32_t index);
  bool subscriberRemoved(uint32_t index) const { return _removed[index]; }
  /// Removed or not: the names don't change after start(), unlike subscribers()
  const std::string &subscriberName(uint32_t index) const { return _subscribers[index]; }
  /// Subscribers added, the removed ones included: the end of their indexes.
  size_t subscriberIndexes() const { return _removed.size(); }

  /// Throws if there is no publisher, or no subscriber when one is needed. Then refuses new endpoints.
  void markStarted(bool needsSubscriber);

  [[noreturn]] void fail(std::string_view message) const;

private:
  uint32_t add(std::vector<std::string> &names, std::string name, uint32_t max, uint32_t count, std::string_view role);

  std::string _name;
  std::string_view _kind;
  uint32_t _maxPublishers, _maxSubscribers;
  std::vector<std::string> _publishers, _subscribers;
  std::vector<bool> _removed; ///< by subscriber index
  uint32_t _subscriberCount = 0;
  bool _started = false;
};

/// Throws std::length_error: "SPSC ring book: frame of 300 bytes, at most 248"
[[noreturn]] void throwFrameTooLarge(const Endpoints &channel, uint64_t size, uint64_t max);

} // namespace native::util
