#ifndef __NATIVE_HTTP_CONNECTIONTIMEOUTS_HPP__
#define __NATIVE_HTTP_CONNECTIONTIMEOUTS_HPP__

#include "native/Timer.hpp"

#include <memory>
#include <vector>

namespace native {
namespace http {

class ServerConnection;

/// Connections with the same timeout, sorted by deadline
struct ConnectionTimeoutList {
  uint64_t duration;
  ServerConnection *first = nullptr;
  ServerConnection *last = nullptr;
};

/** Timeouts of the connections of one server, with one timer for all of them.
 * A timer for each request cost an allocation, a libuv handle and its close for every HTTP/2 stream.
 * The connections with the same timeout are in one list. A restarted timeout moves to the end, so the list stays sorted
 * by deadline and a restart only changes pointers. The timer waits for the first deadline of all lists.
 */
class ConnectionTimeouts {
public:
  explicit ConnectionTimeouts(std::shared_ptr<Loop> iLoop);
  ~ConnectionTimeouts();
  ConnectionTimeouts(const ConnectionTimeouts &) = delete;
  ConnectionTimeouts &operator=(const ConnectionTimeouts &) = delete;

  /// Close the connection after iSeconds, unless this is called again or the connection is removed
  void set(ServerConnection &ioConnection, const uint64_t iSeconds);
  void remove(ServerConnection &ioConnection);
  /** Close the timer, while the loop runs: closing it later, without the loop, would never finish and keep the loop.
   * A new timeout creates it again.
   */
  void close();

private:
  void unlink(ServerConnection &ioConnection);
  /// Wait for the first deadline, or stop if there is none
  void arm();
  void expire();

  std::shared_ptr<Loop> _loop;
  std::shared_ptr<Timer> _timer; // created when it is needed
  /// Only a few: one for each timeout value. The pointers must stay valid, the connections keep them.
  std::vector<std::unique_ptr<ConnectionTimeoutList>> _lists;
  size_t _size = 0;
  /// When the timer fires, 0 if it is stopped
  uint64_t _armedAt = 0;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_CONNECTIONTIMEOUTS_HPP__ */
