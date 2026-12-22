#pragma once

// Sockets of the network nodes (NetNodes.hpp). Internal: not installed with the headers.

#include "native/engine/Config.hpp"
#include "native/engine/Node.hpp"

#include <netinet/in.h>
#include <sys/socket.h>

#include <string>
#include <string_view>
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

} // namespace native::engine::netio
