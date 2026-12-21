#include "native/http/Agent.hpp"
#include "ClientTransport.hpp"
#include "native/async/coroutine.hpp"

#include <algorithm>
#include <optional>

namespace native {
namespace http {

namespace {

const size_t MaxUnusedConnections = 256; // for each server
const size_t MaxTimers = 1024;

} /* namespace */

/// A connection that is not ready yet
struct Agent::Connecting {
  struct Waiter {
    std::shared_ptr<CancelToken> token;
    Promise<std::shared_ptr<ClientTransport>> promise;
  };

  ConnectOptions options;
  std::string key;
  std::vector<Waiter> waiters;
  std::shared_ptr<CancelToken> token = std::make_shared<CancelToken>();
};

std::shared_ptr<Agent> Agent::Create(std::shared_ptr<Loop> iLoop) { return std::shared_ptr<Agent>(new Agent(iLoop)); }

Agent::Agent(std::shared_ptr<Loop> iLoop) : _loop(iLoop), _idleTimeout(20000), _opened(0), _closed(false) {}

Agent::~Agent() { close(); }

std::shared_ptr<ClientRequest> Agent::request(const std::string &iMethod, const std::string &iUri) {
  std::shared_ptr<ClientRequest> result = ClientRequest::Create(_loop, iMethod, iUri);
  result->setAgent(shared_from_this());
  return result;
}

void Agent::setIdleTimeout(const uint64_t iSeconds) {
  NNATIVE_ASSERT(iSeconds > 0);
  _idleTimeout = iSeconds * 1000;
}

void Agent::close() {
  _closed = true;
  if (_idleTimer) {
    _idleTimer->close();
    _idleTimer.reset();
  }
  for (const std::shared_ptr<Timer> &timer : _timers) {
    timer->close();
  }
  _timers.clear();
  for (auto &item : _pool) {
    for (const std::shared_ptr<ClientTransport> &transport : item.second) {
      if (transport->active == 0) {
        transport->close();
      }
    }
  }
  _pool.clear();
}

bool Agent::isShared(const ConnectOptions &iOptions) const {
  switch (iOptions.version) {
  case HttpVersion::Http1:
    return false;
  case HttpVersion::Auto:
    return iOptions.secure && _onlyHttp1.find(iOptions.getKey()) == _onlyHttp1.end();
  default:
    return true;
  }
}

std::shared_ptr<tls::Context> Agent::getContext(const ConnectOptions &iOptions) {
  if (!iOptions.secure) {
    return {};
  }
  // The certificates are loaded once
  const std::string key = std::to_string(static_cast<int>(iOptions.version)) + (iOptions.verifyPeer ? "v" : "n") +
                          iOptions.caFile + " " + iOptions.certFile + " " + iOptions.keyFile;
  std::shared_ptr<tls::Context> &context = _contexts[key];
  if (!context) {
    context = iOptions.createContext();
  }
  return context;
}

std::shared_ptr<ClientTransport> Agent::find(const ConnectOptions &iOptions) {
  auto it = _pool.find(iOptions.getKey());
  if (it == _pool.end()) {
    return {};
  }
  std::vector<std::shared_ptr<ClientTransport>> &transports = it->second;
  while (!transports.empty()) {
    // The last used one, its caches are still warm and it has the most time until the server closes it
    std::shared_ptr<ClientTransport> transport = transports.back();
    if (transport->isOpen() && (transport->active > 0 || _loop->now() < transport->idleEnd)) {
      if (!transport->isMultiplexed()) {
        transports.pop_back();
      }
      if (transport->active++ == 0) {
        transport->setRef(true);
      }
      return transport;
    }
    transports.pop_back();
    if (transport->active == 0) {
      transport->close();
    }
  }
  return {};
}

Future<std::shared_ptr<ClientTransport>> Agent::connect(const ConnectOptions &iOptions,
                                                        std::shared_ptr<CancelToken> iToken) {
  Promise<std::shared_ptr<ClientTransport>> promise(_loop);
  const bool shared = isShared(iOptions);
  const std::string key = iOptions.getKey();
  std::shared_ptr<Connecting> connecting;
  if (shared) {
    auto it = _connecting.find(key);
    if (it != _connecting.end() && !it->second->token->cancelled) {
      connecting = it->second;
    }
  }
  const bool start = !connecting;
  if (start) {
    connecting = std::make_shared<Connecting>();
    connecting->options = iOptions;
    connecting->key = key;
    if (shared) {
      _connecting[key] = connecting;
    }
  }
  connecting->waiters.push_back({iToken, promise});

  // A request that gives up must not affect the other ones that wait for the same connection
  std::weak_ptr<Connecting> connectingWeak = connecting;
  const CancelToken *id = iToken.get();
  iToken->abort = [connectingWeak, id, promise]() mutable {
    std::shared_ptr<Connecting> connecting = connectingWeak.lock();
    if (!connecting) {
      return;
    }
    std::vector<Connecting::Waiter> &waiters = connecting->waiters;
    for (auto it = waiters.begin(); it != waiters.end(); ++it) {
      if (it->token.get() == id) {
        waiters.erase(it);
        promise.reject(FutureError(UV_ECANCELED, "HTTP connection"));
        break;
      }
    }
    if (waiters.empty()) {
      connecting->token->cancel();
    }
  };

  if (start) {
    RunConnecting(_loop, shared_from_this(), connecting);
  }
  return promise.getFuture();
}

Future<void> Agent::RunConnecting(std::shared_ptr<Loop> iLoop,
                                  std::shared_ptr<Agent> iAgent,
                                  std::shared_ptr<Connecting> iConnecting) {
  std::shared_ptr<ClientTransport> transport;
  std::optional<FutureError> error;
  try {
    transport = co_await ClientTransport::Open(iLoop, iConnecting->options, iAgent->getContext(iConnecting->options),
                                               iConnecting->token);
  } catch (...) {
    error.emplace(FutureError::FromCurrentException());
  }

  auto it = iAgent->_connecting.find(iConnecting->key);
  if (it != iAgent->_connecting.end() && it->second == iConnecting) {
    iAgent->_connecting.erase(it);
  }
  std::vector<Connecting::Waiter> waiters = std::move(iConnecting->waiters);
  iConnecting->waiters.clear();
  for (Connecting::Waiter &waiter : waiters) {
    waiter.token->abort = nullptr;
  }
  if (error) {
    for (Connecting::Waiter &waiter : waiters) {
      waiter.promise.reject(*error);
    }
    co_return;
  }

  ++iAgent->_opened;
  transport->key = iConnecting->key;
  if (transport->isMultiplexed()) {
    if (!iAgent->_closed) {
      iAgent->_pool[transport->key].push_back(transport);
    }
    transport->active = waiters.size();
    for (Connecting::Waiter &waiter : waiters) {
      waiter.promise.resolve(transport);
    }
  } else {
    if (iConnecting->options.secure && iConnecting->options.version == HttpVersion::Auto) {
      iAgent->_onlyHttp1.insert(iConnecting->key);
    }
    if (!waiters.empty()) {
      transport->active = 1;
      waiters.front().promise.resolve(transport);
    }
    // HTTP/1.1 cannot be shared, so each of the other requests needs its own connection
    for (size_t i = 1; i < waiters.size(); ++i) {
      Promise<std::shared_ptr<ClientTransport>> promise = waiters[i].promise;
      iAgent->connect(iConnecting->options, waiters[i].token)
          .then([promise](std::shared_ptr<ClientTransport> iTransport) mutable { promise.resolve(iTransport); })
          .error([promise](const FutureError &iError) mutable { promise.reject(iError); });
    }
  }
  if (transport->active == 0) {
    // Nobody waits anymore, keep it for the next request
    transport->active = 1;
    iAgent->release(transport);
  }
}

void Agent::release(std::shared_ptr<ClientTransport> iTransport) {
  if (--iTransport->active > 0) {
    return;
  }

  const uint64_t limit = std::min(_idleTimeout, iTransport->idleLimit);
  std::vector<std::shared_ptr<ClientTransport>> &transports = _pool[iTransport->key];
  if (_closed || limit == 0 || !iTransport->isOpen() ||
      (!iTransport->isMultiplexed() && transports.size() >= MaxUnusedConnections)) {
    transports.erase(std::remove(transports.begin(), transports.end(), iTransport), transports.end());
    if (transports.empty()) {
      _pool.erase(iTransport->key);
    }
    iTransport->close();
    return;
  }

  iTransport->idleEnd = _loop->now() + limit;
  iTransport->setRef(false);
  if (!iTransport->isMultiplexed()) {
    iTransport->waitForRequest();
    transports.push_back(iTransport);
  }
  if (!_idleTimer) {
    std::weak_ptr<Agent> instanceWeak = shared_from_this();
    _idleTimer = Timer::Create(_loop, [instanceWeak]() {
      if (std::shared_ptr<Agent> instance = instanceWeak.lock()) {
        instance->removeUnused();
      }
    });
    _idleTimer->unref();
  }
  if (!_idleTimer->isActive()) {
    // One timer for all the connections, find() checks the exact time
    const uint64_t interval = std::max<uint64_t>(_idleTimeout / 4, 250);
    _idleTimer->start(interval, interval);
  }
}

void Agent::removeUnused() {
  const uint64_t now = _loop->now();
  for (auto it = _pool.begin(); it != _pool.end();) {
    std::vector<std::shared_ptr<ClientTransport>> remaining;
    for (const std::shared_ptr<ClientTransport> &transport : it->second) {
      if (transport->active > 0 || (transport->isOpen() && now < transport->idleEnd)) {
        remaining.push_back(transport);
      } else {
        transport->close();
      }
    }
    it->second.swap(remaining);
    it = it->second.empty() ? _pool.erase(it) : std::next(it);
  }
  if (_pool.empty() && _idleTimer) {
    _idleTimer->stop();
  }
}

std::shared_ptr<Timer> Agent::takeTimer() {
  if (_timers.empty()) {
    return Timer::Create(_loop);
  }
  std::shared_ptr<Timer> timer = std::move(_timers.back());
  _timers.pop_back();
  return timer;
}

void Agent::giveTimer(std::shared_ptr<Timer> iTimer) {
  // Closing a timer costs an extra iteration of the loop
  iTimer->stop();
  iTimer->onTimeout({});
  if (_closed || _timers.size() >= MaxTimers) {
    iTimer->close();
  } else {
    _timers.push_back(std::move(iTimer));
  }
}

} /* namespace http */
} /* namespace native */
