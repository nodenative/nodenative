#pragma once

// Sockets and the I/O thread of the network nodes (NetNodes.hpp). Internal: not installed with the headers.

#include "native/engine/Config.hpp"
#include "native/engine/Node.hpp"
#include "native/log.hpp"
#include "native/util/NanoTime.hpp"

#include <uv.h>

#include <netinet/in.h>
#include <sys/socket.h>

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace native::engine::netio {

/// "host:port", "[::1]:port" or ":port" (any address). Throws std::invalid_argument.
sockaddr_storage resolve(std::string_view hostPort);
/// resolve() of a param: a ConfigError at its place if it is wrong, so that a node fails when it is added
sockaddr_storage resolveParam(const ConfigValue &params, std::string_view key);
/// An address without port, for a multicast interface: "127.0.0.1"
in_addr resolveIPv4(std::string_view host);
std::string describe(const sockaddr_storage &address);
socklen_t lengthOf(const sockaddr_storage &address);
uint16_t portOf(const sockaddr_storage &address);
/// The same host with another port
sockaddr_storage withPort(sockaddr_storage address, uint16_t port);
bool isMulticast(const sockaddr_storage &address);

/// A socket, closed by its destructor
class Socket {
public:
  Socket() = default;
  explicit Socket(int fd) : _fd(fd) {}
  Socket(Socket &&other) noexcept : _fd(std::exchange(other._fd, -1)) {}
  Socket &operator=(Socket &&other) noexcept {
    if (this != &other) {
      close();
      _fd = std::exchange(other._fd, -1);
    }
    return *this;
  }
  ~Socket() { close(); }
  int fd() const { return _fd; }
  explicit operator bool() const { return _fd >= 0; }
  void close();
  sockaddr_storage localAddress() const;

private:
  int _fd = -1;
};

/// Non-blocking sockets. Errors throw std::runtime_error with the address and the reason.
Socket tcpListen(const sockaddr_storage &address);
/// An accepted connection with TCP_NODELAY, or an invalid Socket when there is none
Socket tcpAccept(const Socket &listener);
/// Starts connecting: connectResult() says when it is done
Socket tcpConnect(const sockaddr_storage &address);
/// 0 connected, EINPROGRESS not yet, or the errno of the failure
int connectResult(const Socket &socket);
/// Connected to the destination: send() sends to it. Multicast: interface, ttl, and loopback (on to receive on this
/// host)
Socket udpSender(const sockaddr_storage &destination, std::string_view interface, int ttl);
/// Bound to the port, and in the group if the address is a multicast one
Socket udpReceiver(const sockaddr_storage &address, std::string_view interface, int receiveBuffer);

/// Bytes sent, 0 when the socket can't take more now, -1 on error (errno)
ssize_t sendSome(const Socket &socket, const void *data, size_t size);
/// Bytes received, 0 at the end of the stream, -1 when there is nothing (errno EAGAIN) or on error
ssize_t receiveSome(const Socket &socket, void *data, size_t size);

/// libuv: the thread waits for its sockets, wake() and a timer. busy: it never waits, on a core of its own.
enum class IoMode { Libuv, Busy };

/// The params of a network node: a map with these keys only. Throws ConfigError.
const ConfigValue &
readParams(const NodeConfig &config, std::string_view type, std::initializer_list<std::string_view> keys);
/// A positive duration, or the default without the key
util::NanoDuration readInterval(const ConfigValue &params, std::string_view key, util::NanoDuration otherwise);
/// The symbol table of the type in params `symbols`, nullptr without the key
SymbolStore *readSymbols(Engine &engine, const ConfigValue &params);

/// The params io (libuv or busy) and cpu (to pin the thread to, -1 for none)
IoMode readIoMode(const ConfigValue &params);
int readCpu(const ConfigValue &params);

/// The thread of a network node. step() does the non-blocking work and says whether it did something; tick() runs
/// every tick interval; finish() runs last, on the thread.
class IoThread {
public:
  struct Work {
    std::function<bool()> step;
    std::function<void()> tick;
    std::function<void()> finish;
  };

  IoThread(std::string name, IoMode mode, int cpu, util::NanoDuration tick, log::Logger *logger);
  ~IoThread();
  IoThread(const IoThread &) = delete;
  IoThread &operator=(const IoThread &) = delete;

  void start(Work work);
  /// From another thread: ends the loop after finish(), and joins
  void stop();
  bool started() const { return _thread.joinable(); }

  /// From any thread: the thread runs step() soon. Costs a load (and a fence) while the thread is awake, a wakeup of
  /// the loop when it sleeps; nothing in busy mode.
  void wake() {
    if (_mode == IoMode::Libuv) {
      std::atomic_thread_fence(std::memory_order_seq_cst); // pairs with the one before the thread sleeps
      if (_sleeping.load(std::memory_order_relaxed)) {
        uv_async_send(&_async);
      }
    }
  }

  /// Before start() or on the thread, libuv mode: the events of a socket that wake the loop (then step() runs).
  /// Unwatch a socket before closing it.
  void watch(int fd, bool readable, bool writable);
  /// Before start() or on the thread: calls onReadable when the socket is readable (libuv mode), or every millisecond
  /// (busy mode), so that step() doesn't call the system for rare events: new connections, closed ones.
  void onReadable(int fd, std::function<void()> callback);
  void unwatch(int fd);

private:
  void run();

  std::string _name;
  IoMode _mode;
  int _cpu;
  util::NanoDuration _tick;
  log::Logger *_logger;
  Work _work;
  uv_loop_t _loop{};
  uv_async_t _async{};
  uv_timer_t _timer{};
  struct Watch {
    int fd;
    bool readable = false;
    bool writable = false;
    std::function<void()> onReadable;
    uv_poll_t *poll = nullptr;
  };
  Watch &watchOf(int fd);
  void apply(Watch &watch);
  void pollReadable(); // busy mode
  std::vector<std::unique_ptr<Watch>> _watches;
  std::vector<int> _readableFds; // scratch of pollReadable()
  bool _loopRunning = false;     // run() started: the polls exist
  std::atomic<bool> _stop{false};
  std::atomic<bool> _sleeping{false};
  std::atomic<bool> _stopSent{false};
  std::thread _thread;
};

} // namespace native::engine::netio
