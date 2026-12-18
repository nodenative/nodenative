#include "ConnectionTimeouts.hpp"
#include "native/http/ServerConnection.hpp"

#include <algorithm>

namespace native {
namespace http {

ConnectionTimeouts::ConnectionTimeouts(std::shared_ptr<Loop> iLoop) : _loop(iLoop) {}

ConnectionTimeouts::~ConnectionTimeouts() { close(); }

void ConnectionTimeouts::close() {
  if (_timer) {
    _timer->close();
    _timer.reset();
    _armedAt = 0;
  }
}

void ConnectionTimeouts::set(ServerConnection &ioConnection, const uint64_t iSeconds) {
  const uint64_t duration = iSeconds * 1000;
  ConnectionTimeoutList *list = nullptr;
  for (const std::unique_ptr<ConnectionTimeoutList> &candidate : _lists) {
    if (candidate->duration == duration) {
      list = candidate.get();
      break;
    }
  }
  if (list == nullptr) {
    _lists.push_back(std::make_unique<ConnectionTimeoutList>());
    list = _lists.back().get();
    list->duration = duration;
  }

  unlink(ioConnection);
  ioConnection._timeoutDeadline = uv_now(_loop->get()) + duration;
  ioConnection._timeoutList = list;
  ioConnection._timeoutPrev = list->last;
  ioConnection._timeoutNext = nullptr;
  if (list->last != nullptr) {
    list->last->_timeoutNext = &ioConnection;
  } else {
    list->first = &ioConnection;
  }
  list->last = &ioConnection;
  ++_size;

  // Otherwise the timer fires before this deadline already
  if (_armedAt == 0 || ioConnection._timeoutDeadline < _armedAt) {
    arm();
  }
}

void ConnectionTimeouts::remove(ServerConnection &ioConnection) {
  unlink(ioConnection);
  if (_size == 0 && _armedAt != 0 && _timer) {
    // A waiting timer would keep the loop running
    _timer->stop();
    _armedAt = 0;
  }
}

void ConnectionTimeouts::unlink(ServerConnection &ioConnection) {
  ConnectionTimeoutList *list = ioConnection._timeoutList;
  if (list == nullptr) {
    return;
  }
  if (ioConnection._timeoutPrev != nullptr) {
    ioConnection._timeoutPrev->_timeoutNext = ioConnection._timeoutNext;
  } else {
    list->first = ioConnection._timeoutNext;
  }
  if (ioConnection._timeoutNext != nullptr) {
    ioConnection._timeoutNext->_timeoutPrev = ioConnection._timeoutPrev;
  } else {
    list->last = ioConnection._timeoutPrev;
  }
  ioConnection._timeoutList = nullptr;
  ioConnection._timeoutPrev = nullptr;
  ioConnection._timeoutNext = nullptr;
  --_size;
}

void ConnectionTimeouts::arm() {
  uint64_t next = 0;
  for (const std::unique_ptr<ConnectionTimeoutList> &list : _lists) {
    if (list->first != nullptr && (next == 0 || list->first->_timeoutDeadline < next)) {
      next = list->first->_timeoutDeadline;
    }
  }
  if (next == 0) {
    // Also when called from expire(): the repeat would start the timer again
    if (_timer) {
      _timer->stop();
    }
    _armedAt = 0;
    return;
  }
  if (!_timer) {
    _timer = Timer::Create(_loop, [this]() { expire(); });
  }
  const uint64_t now = uv_now(_loop->get());
  const uint64_t delay = next > now ? next - now : 0;
  // The repeat is never used, expire() starts the timer again. Without it, Timer would close itself.
  _timer->start(delay, std::max<uint64_t>(delay, 1));
  _armedAt = next;
}

void ConnectionTimeouts::expire() {
  _armedAt = 0;
  const uint64_t now = uv_now(_loop->get());
  std::vector<std::shared_ptr<ServerConnection>> expired;
  for (const std::unique_ptr<ConnectionTimeoutList> &list : _lists) {
    while (list->first != nullptr && list->first->_timeoutDeadline <= now) {
      ServerConnection &connection = *list->first;
      unlink(connection);
      if (std::shared_ptr<ServerConnection> instance = connection.weak_from_this().lock()) {
        expired.push_back(instance);
      }
    }
  }
  arm();
  // The last connection may release the server and this instance: no member is used after this
  for (const std::shared_ptr<ServerConnection> &connection : expired) {
    NNATIVE_DEBUG("connection timeout");
    connection->close();
  }
}

} /* namespace http */
} /* namespace native */
