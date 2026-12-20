#include "NetIo.hpp"

#include "native/util/Cpu.hpp"
#include "native/util/ThreadAffinity.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

namespace native::engine::netio {

namespace {

[[noreturn]] void failErrno(const std::string &what) { throw std::runtime_error(what + ": " + std::strerror(errno)); }

void setNonBlocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    failErrno("fcntl O_NONBLOCK");
  }
}

void setOption(int fd, int level, int name, int value, const char *what) {
  if (setsockopt(fd, level, name, &value, sizeof(value)) < 0) {
    failErrno(what);
  }
}

/// A socket that doesn't end the process with SIGPIPE when the peer is gone (macOS; Linux: MSG_NOSIGNAL)
Socket newSocket(int family, int type) {
  Socket socket(::socket(family, type, 0));
  if (!socket) {
    failErrno("socket");
  }
  setNonBlocking(socket.fd());
#ifdef SO_NOSIGPIPE
  setOption(socket.fd(), SOL_SOCKET, SO_NOSIGPIPE, 1, "SO_NOSIGPIPE");
#endif
  return socket;
}

#ifdef MSG_NOSIGNAL
constexpr int SendFlags = MSG_NOSIGNAL;
#else
constexpr int SendFlags = 0;
#endif

} // namespace

sockaddr_storage resolve(std::string_view hostPort) {
  const size_t colon = hostPort.rfind(':');
  if (colon == std::string_view::npos) {
    throw std::invalid_argument("address " + std::string(hostPort) + ": host:port, e.g. 127.0.0.1:9000");
  }
  std::string host(hostPort.substr(0, colon));
  const std::string port(hostPort.substr(colon + 1));
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_flags = host.empty() ? AI_PASSIVE : 0;
  hints.ai_flags |= AI_NUMERICSERV;
  addrinfo *result = nullptr;
  const int error = getaddrinfo(host.empty() ? nullptr : host.c_str(), port.c_str(), &hints, &result);
  if (error != 0 || result == nullptr) {
    throw std::invalid_argument("address " + std::string(hostPort) + ": " + gai_strerror(error));
  }
  sockaddr_storage address{};
  std::memcpy(&address, result->ai_addr, result->ai_addrlen);
  freeaddrinfo(result);
  return address;
}

in_addr resolveIPv4(std::string_view host) {
  in_addr address{};
  if (inet_pton(AF_INET, std::string(host).c_str(), &address) != 1) {
    throw std::invalid_argument("interface " + std::string(host) + ": an IPv4 address, e.g. 127.0.0.1");
  }
  return address;
}

std::string describe(const sockaddr_storage &address) {
  char host[INET6_ADDRSTRLEN] = "?";
  if (address.ss_family == AF_INET) {
    inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in &>(address).sin_addr, host, sizeof(host));
    return std::string(host) + ":" + std::to_string(portOf(address));
  }
  inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr, host, sizeof(host));
  return "[" + std::string(host) + "]:" + std::to_string(portOf(address));
}

socklen_t lengthOf(const sockaddr_storage &address) {
  return address.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
}

uint16_t portOf(const sockaddr_storage &address) {
  return ntohs(address.ss_family == AF_INET ? reinterpret_cast<const sockaddr_in &>(address).sin_port
                                            : reinterpret_cast<const sockaddr_in6 &>(address).sin6_port);
}

sockaddr_storage withPort(sockaddr_storage address, uint16_t port) {
  if (address.ss_family == AF_INET) {
    reinterpret_cast<sockaddr_in &>(address).sin_port = htons(port);
  } else {
    reinterpret_cast<sockaddr_in6 &>(address).sin6_port = htons(port);
  }
  return address;
}

bool isMulticast(const sockaddr_storage &address) {
  if (address.ss_family == AF_INET) {
    return IN_MULTICAST(ntohl(reinterpret_cast<const sockaddr_in &>(address).sin_addr.s_addr));
  }
  return IN6_IS_ADDR_MULTICAST(&reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr);
}

void Socket::close() {
  if (_fd >= 0) {
    ::close(_fd);
    _fd = -1;
  }
}

sockaddr_storage Socket::localAddress() const {
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  getsockname(_fd, reinterpret_cast<sockaddr *>(&address), &length);
  return address;
}

Socket tcpListen(const sockaddr_storage &address) {
  Socket socket = newSocket(address.ss_family, SOCK_STREAM);
  setOption(socket.fd(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
  if (bind(socket.fd(), reinterpret_cast<const sockaddr *>(&address), lengthOf(address)) < 0) {
    failErrno("listen on " + describe(address));
  }
  if (listen(socket.fd(), 128) < 0) {
    failErrno("listen on " + describe(address));
  }
  return socket;
}

Socket tcpAccept(const Socket &listener) {
  Socket socket(accept(listener.fd(), nullptr, nullptr));
  if (!socket) {
    return socket;
  }
  setNonBlocking(socket.fd());
  setOption(socket.fd(), IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
#ifdef SO_NOSIGPIPE
  setOption(socket.fd(), SOL_SOCKET, SO_NOSIGPIPE, 1, "SO_NOSIGPIPE");
#endif
  return socket;
}

Socket tcpConnect(const sockaddr_storage &address) {
  Socket socket = newSocket(address.ss_family, SOCK_STREAM);
  setOption(socket.fd(), IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
  if (connect(socket.fd(), reinterpret_cast<const sockaddr *>(&address), lengthOf(address)) < 0 &&
      errno != EINPROGRESS) {
    failErrno("connect to " + describe(address));
  }
  return socket;
}

int connectResult(const Socket &socket) {
  pollfd entry{socket.fd(), POLLOUT, 0};
  if (poll(&entry, 1, 0) == 0) {
    return EINPROGRESS;
  }
  int error = 0;
  socklen_t length = sizeof(error);
  getsockopt(socket.fd(), SOL_SOCKET, SO_ERROR, &error, &length);
  return error;
}

Socket udpSender(const sockaddr_storage &destination, std::string_view interface, int ttl) {
  Socket socket = newSocket(destination.ss_family, SOCK_DGRAM);
  if (isMulticast(destination)) {
    if (destination.ss_family == AF_INET) {
      const auto hops = static_cast<unsigned char>(ttl);
      const unsigned char loop = 1;
      if (setsockopt(socket.fd(), IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof(hops)) < 0 ||
          setsockopt(socket.fd(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) < 0) {
        failErrno("multicast options");
      }
      if (!interface.empty()) {
        const in_addr address = resolveIPv4(interface);
        if (setsockopt(socket.fd(), IPPROTO_IP, IP_MULTICAST_IF, &address, sizeof(address)) < 0) {
          failErrno("multicast interface " + std::string(interface));
        }
      }
    } else {
      setOption(socket.fd(), IPPROTO_IPV6, IPV6_MULTICAST_HOPS, ttl, "IPV6_MULTICAST_HOPS");
      setOption(socket.fd(), IPPROTO_IPV6, IPV6_MULTICAST_LOOP, 1, "IPV6_MULTICAST_LOOP");
    }
  }
  if (connect(socket.fd(), reinterpret_cast<const sockaddr *>(&destination), lengthOf(destination)) < 0) {
    failErrno("UDP to " + describe(destination));
  }
  return socket;
}

Socket udpReceiver(const sockaddr_storage &address, std::string_view interface, int receiveBuffer) {
  Socket socket = newSocket(address.ss_family, SOCK_DGRAM);
  const bool multicast = isMulticast(address);
  setOption(socket.fd(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
  if (multicast) {
#ifdef SO_REUSEPORT
    setOption(socket.fd(), SOL_SOCKET, SO_REUSEPORT, 1, "SO_REUSEPORT"); // several receivers of a group on a host
#endif
  }
  if (receiveBuffer > 0) {
    setOption(socket.fd(), SOL_SOCKET, SO_RCVBUF, receiveBuffer, "SO_RCVBUF");
  }
  sockaddr_storage local = address;
  if (multicast) {
    // Bind to the port on any address: the group's packets arrive to it
    if (local.ss_family == AF_INET) {
      reinterpret_cast<sockaddr_in &>(local).sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
      reinterpret_cast<sockaddr_in6 &>(local).sin6_addr = in6addr_any;
    }
  }
  if (bind(socket.fd(), reinterpret_cast<const sockaddr *>(&local), lengthOf(local)) < 0) {
    failErrno("UDP on " + describe(address));
  }
  if (multicast) {
    if (address.ss_family == AF_INET) {
      ip_mreq request{};
      request.imr_multiaddr = reinterpret_cast<const sockaddr_in &>(address).sin_addr;
      request.imr_interface.s_addr = interface.empty() ? htonl(INADDR_ANY) : resolveIPv4(interface).s_addr;
      if (setsockopt(socket.fd(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) < 0) {
        failErrno("join " + describe(address));
      }
    } else {
      ipv6_mreq request{};
      request.ipv6mr_multiaddr = reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr;
      if (setsockopt(socket.fd(), IPPROTO_IPV6, IPV6_JOIN_GROUP, &request, sizeof(request)) < 0) {
        failErrno("join " + describe(address));
      }
    }
  }
  return socket;
}

ssize_t sendSome(const Socket &socket, const void *data, size_t size) {
  const ssize_t sent = ::send(socket.fd(), data, size, SendFlags);
  if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) {
    return 0;
  }
  return sent;
}

ssize_t receiveSome(const Socket &socket, void *data, size_t size) { return ::recv(socket.fd(), data, size, 0); }

const ConfigValue &
readParams(const NodeConfig &config, std::string_view type, std::initializer_list<std::string_view> keys) {
  std::string list;
  for (std::string_view key : keys) {
    list += (list.empty() ? "" : ", ") + std::string(key);
  }
  const ConfigValue &params = config.config["params"];
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? config.config.location() : params.location(),
                      "a " + std::string(type) + " needs params: " + list);
  }
  for (const std::string &key : params.keys()) {
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      throw ConfigError(params[key].location(),
                        "unknown key " + key + " in the params of a " + std::string(type) + ": " + list);
    }
  }
  return params;
}

util::NanoDuration readInterval(const ConfigValue &params, std::string_view key, util::NanoDuration otherwise) {
  if (!params.has(key)) {
    return otherwise;
  }
  const util::NanoDuration value = params[key].asDuration();
  if (value <= util::NanoDuration::zero()) {
    throw ConfigError(params[key].location(), std::string(key) + " must be positive");
  }
  return value;
}

SymbolStore *readSymbols(Engine &engine, const ConfigValue &params) {
  if (!params.has("symbols")) {
    return nullptr;
  }
  const ConfigValue &symbols = params["symbols"];
  const RecordInfo *info = engine.registry().symbol(symbols.asString());
  if (info == nullptr) {
    throw ConfigError(symbols.location(), "unknown symbol type " + symbols.asString());
  }
  try {
    return &engine.symbolStoreOf(info->id, info->type);
  } catch (const std::logic_error &e) {
    throw ConfigError(symbols.location(), e.what());
  }
}

sockaddr_storage resolveParam(const ConfigValue &params, std::string_view key) {
  const ConfigValue &value = params.at(key);
  try {
    return resolve(value.asString());
  } catch (const std::invalid_argument &e) {
    throw ConfigError(value.location(), e.what());
  }
}

IoMode readIoMode(const ConfigValue &params) {
  if (!params.has("io")) {
    return IoMode::Libuv;
  }
  const ConfigValue &io = params["io"];
  if (io.asString() == "libuv") {
    return IoMode::Libuv;
  }
  if (io.asString() == "busy") {
    return IoMode::Busy;
  }
  throw ConfigError(io.location(), "io: libuv (waits for its sockets) or busy (never waits, a core of its own)");
}

int readCpu(const ConfigValue &params) { return params.has("cpu") ? int(params["cpu"].asUnsigned(4096)) : -1; }

// IoThread

IoThread::IoThread(std::string name, IoMode mode, int cpu, util::NanoDuration tick, log::Logger *logger)
    : _name(std::move(name)), _mode(mode), _cpu(cpu), _tick(tick), _logger(logger) {}

IoThread::~IoThread() { stop(); }

void IoThread::start(Work work) {
  _work = std::move(work);
  // Before the thread: other threads call wake() from now on
  uv_loop_init(&_loop);
  uv_async_init(&_loop, &_async, [](uv_async_t *) {});
  uv_timer_init(&_loop, &_timer);
  _stop.store(false, std::memory_order_relaxed);
  _stopSent.store(false, std::memory_order_relaxed);
  _thread = std::thread([this] { run(); });
}

void IoThread::stop() {
  if (!_thread.joinable()) {
    return;
  }
  _stop.store(true, std::memory_order_release);
  uv_async_send(&_async);
  _stopSent.store(true, std::memory_order_release); // the thread may close the handle now
  _thread.join();
}

IoThread::Watch &IoThread::watchOf(int fd) {
  for (const std::unique_ptr<Watch> &watch : _watches) {
    if (watch->fd == fd) {
      return *watch;
    }
  }
  _watches.push_back(std::make_unique<Watch>(Watch{fd, false, false, {}, nullptr}));
  return *_watches.back();
}

void IoThread::watch(int fd, bool readable, bool writable) {
  Watch &watch = watchOf(fd);
  watch.readable = readable;
  watch.writable = writable;
  apply(watch);
}

void IoThread::onReadable(int fd, std::function<void()> callback) {
  Watch &watch = watchOf(fd);
  watch.onReadable = std::move(callback);
  apply(watch);
}

void IoThread::apply(Watch &watch) {
  if (_mode != IoMode::Libuv || !_loopRunning) {
    return; // run() creates the polls
  }
  if (watch.poll == nullptr) {
    watch.poll = new uv_poll_t;
    uv_poll_init_socket(&_loop, watch.poll, watch.fd);
    watch.poll->data = &watch;
  }
  const int events = (watch.readable || watch.onReadable ? UV_READABLE : 0) | (watch.writable ? UV_WRITABLE : 0);
  if (events == 0) {
    uv_poll_stop(watch.poll);
    return;
  }
  uv_poll_start(watch.poll, events, [](uv_poll_t *poll, int status, int events) {
    auto *watch = static_cast<Watch *>(poll->data);
    if (watch != nullptr && watch->onReadable && (status < 0 || (events & UV_READABLE) != 0)) {
      const std::function<void()> callback = watch->onReadable; // it may unwatch, which frees watch
      callback();
    }
  });
}

void IoThread::unwatch(int fd) {
  for (auto it = _watches.begin(); it != _watches.end(); ++it) {
    if ((*it)->fd != fd) {
      continue;
    }
    if (uv_poll_t *poll = (*it)->poll) {
      uv_poll_stop(poll);
      poll->data = nullptr;
      uv_close(reinterpret_cast<uv_handle_t *>(poll),
               [](uv_handle_t *handle) { delete reinterpret_cast<uv_poll_t *>(handle); });
    }
    _watches.erase(it);
    return;
  }
}

void IoThread::pollReadable() {
  _readableFds.clear();
  for (const std::unique_ptr<Watch> &watch : _watches) {
    if (watch->onReadable) {
      _readableFds.push_back(watch->fd);
    }
  }
  for (int fd : _readableFds) { // a callback may unwatch any socket
    for (const std::unique_ptr<Watch> &watch : _watches) {
      if (watch->fd == fd) {
        const std::function<void()> callback = watch->onReadable;
        callback();
        break;
      }
    }
  }
}

void IoThread::run() {
  util::setThreadName(_name);
  if (_cpu >= 0) {
    if (const std::error_code error = util::pinThread(unsigned(_cpu))) {
      NN_LOG_WARNING(_logger, "thread {} runs unpinned: cpu {}: {}", _name, _cpu, error.message());
    }
  }
  _loopRunning = true;
  for (const std::unique_ptr<Watch> &watch : _watches) {
    apply(*watch);
  }
  if (_mode == IoMode::Libuv) {
    const auto ms =
        uint64_t(std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(_tick).count()));
    uv_timer_start(&_timer, [](uv_timer_t *) {}, ms, ms);
  }
  auto nextTick = std::chrono::steady_clock::now() + _tick;
  auto nextPoll = std::chrono::steady_clock::now();
  while (!_stop.load(std::memory_order_acquire)) {
    bool worked = _work.step();
    const auto now = std::chrono::steady_clock::now();
    if (now >= nextTick) {
      _work.tick();
      nextTick = now + _tick;
      worked = true;
    }
    if (_mode == IoMode::Busy) {
      if (now >= nextPoll) {
        pollReadable();
        nextPoll = now + std::chrono::milliseconds(1);
      } else if (!worked) {
        util::cpuRelax();
      }
      continue;
    }
    if (worked) {
      uv_run(&_loop, UV_RUN_NOWAIT);
      continue;
    }
    // Sleep, unless a publisher put something in while this thread said it sleeps: see wake()
    _sleeping.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!_work.step() && !_stop.load(std::memory_order_acquire)) {
      uv_run(&_loop, UV_RUN_ONCE);
    }
    _sleeping.store(false, std::memory_order_relaxed);
  }
  _work.finish();
  while (!_watches.empty()) {
    unwatch(_watches.back()->fd);
  }
  _loopRunning = false;
  while (!_stopSent.load(std::memory_order_acquire)) {
    std::this_thread::yield(); // stop() is still in uv_async_send()
  }
  uv_close(reinterpret_cast<uv_handle_t *>(&_timer), nullptr);
  uv_close(reinterpret_cast<uv_handle_t *>(&_async), nullptr);
  uv_run(&_loop, UV_RUN_DEFAULT);
  uv_loop_close(&_loop);
}

} // namespace native::engine::netio
