#pragma once

// Sockets of the network nodes (NetNodes.hpp). Internal: not installed with the headers.

#include "native/engine/Config.hpp"
#include "native/engine/Node.hpp"

#ifdef _WIN32
#include <uv.h> // ssize_t, and winsock2.h before windows.h
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#endif

#include <chrono>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace native::engine::netio {

#ifdef _WIN32
/// The data of a datagram, as POSIX's iovec
struct iovec {
  void *iov_base;
  size_t iov_len;
};
#else
using ::iovec; // netio::iovec on every system
#endif

/// The text of an errno, a network one included (MSVC's strerror() doesn't know them)
std::string errorText(int error);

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
  sockaddr_storage peerAddress() const;

private:
  int _fd = -1;
};

/// The sizes of the system's buffers of a socket (SO_SNDBUF, SO_RCVBUF), 0 for the default
struct Buffers {
  int send = 0;
  int receive = 0;
};

/// Sets the sizes that are not 0
void setBuffers(const Socket &socket, Buffers buffers);

/// Non-blocking sockets. Errors throw std::runtime_error with the address and the reason.
/// The accepted connections get the buffers of the listener.
Socket tcpListen(const sockaddr_storage &address, Buffers buffers = {});
/// An accepted connection with TCP_NODELAY, or an invalid Socket when there is none
Socket tcpAccept(const Socket &listener);
/// Starts connecting: connectResult() says when it is done
Socket tcpConnect(const sockaddr_storage &address, Buffers buffers = {});
/// 0 connected, EINPROGRESS not yet, or the errno of the failure
int connectResult(const Socket &socket);
/// Waits until the socket is ready to write (or to read), or closed: false when the time ran out. For the checks
/// before a start only: it blocks the thread.
bool waitReady(const Socket &socket, bool writable, std::chrono::milliseconds timeout);
/// Connected to the destination: send() sends to it. Multicast: interface, ttl, and loopback (on to receive on this
/// host)
Socket udpSender(const sockaddr_storage &destination, std::string_view interface, int ttl, int sendBuffer = 0);
/// Bound to the port, and in the group if the address is a multicast one
Socket udpReceiver(const sockaddr_storage &address, std::string_view interface, int receiveBuffer);

/// Bytes sent, 0 when the socket can't take more now, -1 on error (errno)
ssize_t sendSome(const Socket &socket, const void *data, size_t size);
/// The parts one after the other, as sendSome(): of the first 64 (16 on Windows) at most, the caller sends the
/// rest after
ssize_t sendParts(const Socket &socket, std::span<const iovec> parts);
/// Bytes received, 0 at the end of the stream, -1 when there is nothing (errno EAGAIN) or on error
ssize_t receiveSome(const Socket &socket, void *data, size_t size);
/// A datagram to an address: bytes sent, or -1 (errno)
ssize_t sendTo(const Socket &socket, const void *data, size_t size, const sockaddr *to, socklen_t length);
/// The buffer sizes the system gives the socket (Linux doubles what was asked)
Buffers buffersOf(const Socket &socket);

/// Datagrams sent in as few system calls as the system allows: Linux sends a batch with one sendmmsg
class DatagramSender {
public:
  static constexpr size_t Batch = 64;
  /// A datagram to send: the data must stay until send()
  void add(const void *data, size_t size) { _datagrams.push_back({const_cast<void *>(data), size}); }
  /// Sends each datagram added once, and forgets them; the ones the system refused are lost. Returns how many were
  /// lost, and in error the errno of the last failure that is not a full buffer (0 if none)
  size_t send(const Socket &socket, int &error);

private:
  std::vector<iovec> _datagrams;
  std::unique_ptr<std::byte[]> _headers; // Linux: mmsghdr[Batch]
};

/// Datagrams received in as few system calls as the system allows: Linux reads a batch with one recvmmsg. Each
/// datagram is in a buffer of its own, aligned to 8.
class DatagramReceiver {
public:
  static constexpr size_t MaxDatagram = 65536;
  DatagramReceiver();
  ~DatagramReceiver();
  /// Datagrams received, 0 if there is none (or on error)
  size_t receive(const Socket &socket);
  std::span<const std::byte> data(size_t i) const;
  const sockaddr_storage &from(size_t i) const;
  socklen_t fromLength(size_t i) const;
  /// Datagrams one receive() reads at most
  size_t batch() const;

private:
  struct Slots;
  std::unique_ptr<Slots> _slots;
};

} // namespace native::engine::netio
