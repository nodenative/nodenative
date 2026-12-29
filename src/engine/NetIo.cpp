#include "NetIo.hpp"

#ifdef _WIN32
#include <mstcpip.h>
#include <mutex>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <stdexcept>
#include <system_error>

// Linux sends and reads a batch of datagrams in one system call. -DNNATIVE_NO_SENDMMSG or -DNNATIVE_NO_RECVMMSG
// measure one call per datagram instead.
#if defined(__linux__) && !defined(NNATIVE_NO_SENDMMSG)
#define NNATIVE_SENDMMSG 1
#endif
#if defined(__linux__) && !defined(NNATIVE_NO_RECVMMSG)
#define NNATIVE_RECVMMSG 1
#endif

namespace native::engine::netio {

namespace {

// The calls of the sockets, the same on every platform: -1 or the result, and the error in errno. The descriptors are
// ints, a SOCKET on Windows: what libuv's uv_poll_init_socket() and OpenSSL's SSL_set_fd() take there too.
namespace sys {

#ifdef _WIN32

SOCKET socketOf(int fd) { return SOCKET(fd); }

/// Winsock's error as errno: the nodes read errno, as on POSIX
int errnoOf(int error) {
  switch (error) {
  case WSAEWOULDBLOCK:
    return EAGAIN;
  case WSAEINPROGRESS:
  case WSAEALREADY:
    return EINPROGRESS;
  case WSAECONNRESET:
    return ECONNRESET;
  case WSAECONNABORTED:
    return ECONNABORTED;
  case WSAECONNREFUSED:
    return ECONNREFUSED;
  case WSAENOBUFS:
    return ENOBUFS;
  case WSAEADDRINUSE:
    return EADDRINUSE;
  case WSAEADDRNOTAVAIL:
    return EADDRNOTAVAIL;
  case WSAENETDOWN:
    return ENETDOWN;
  case WSAENETUNREACH:
    return ENETUNREACH;
  case WSAEHOSTUNREACH:
    return EHOSTUNREACH;
  case WSAETIMEDOUT:
    return ETIMEDOUT;
  case WSAENOTCONN:
    return ENOTCONN;
  case WSAEMSGSIZE:
    return EMSGSIZE;
  case WSAESHUTDOWN:
    return EPIPE;
  case WSAEINVAL:
    return EINVAL;
  case WSAEACCES:
    return EACCES;
  case WSAEMFILE:
    return EMFILE;
  case WSAEAFNOSUPPORT:
    return EAFNOSUPPORT;
  default:
    return EIO;
  }
}

int failed() {
  errno = errnoOf(WSAGetLastError());
  return -1;
}

/// libuv starts Winsock with its loops; resolve() may come first
void startWinsock() {
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
  });
}

int socket(int family, int type) {
  startWinsock();
  const SOCKET handle = ::socket(family, type, 0);
  if (handle == INVALID_SOCKET) {
    return failed();
  }
  if (handle > SOCKET(INT_MAX)) {
    closesocket(handle);
    errno = EMFILE;
    return -1;
  }
  if (type == SOCK_DGRAM) {
    // A datagram that a closed port refused (ICMP) must not fail the next receive with WSAECONNRESET
    BOOL report = FALSE;
    DWORD bytes = 0;
    WSAIoctl(handle, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
  }
  return int(handle);
}

int setNonBlocking(int fd) {
  u_long on = 1;
  return ioctlsocket(socketOf(fd), FIONBIO, &on) == 0 ? 0 : failed();
}

int close(int fd) { return closesocket(socketOf(fd)) == 0 ? 0 : failed(); }

int setOption(int fd, int level, int name, const void *value, socklen_t size) {
  return setsockopt(socketOf(fd), level, name, static_cast<const char *>(value), size) == 0 ? 0 : failed();
}

int getOption(int fd, int level, int name, void *value, socklen_t *size) {
  return getsockopt(socketOf(fd), level, name, static_cast<char *>(value), size) == 0 ? 0 : failed();
}

int bind(int fd, const sockaddr *address, socklen_t length) {
  return ::bind(socketOf(fd), address, length) == 0 ? 0 : failed();
}

int listen(int fd, int backlog) { return ::listen(socketOf(fd), backlog) == 0 ? 0 : failed(); }

int accept(int fd) {
  const SOCKET handle = ::accept(socketOf(fd), nullptr, nullptr);
  return handle == INVALID_SOCKET ? failed() : int(handle);
}

/// 0, or the error: EINPROGRESS while a non-blocking connect goes on
int connect(int fd, const sockaddr *address, socklen_t length) {
  if (::connect(socketOf(fd), address, length) == 0) {
    return 0;
  }
  const int error = WSAGetLastError();
  return error == WSAEWOULDBLOCK ? EINPROGRESS : errnoOf(error);
}

/// 1 when the socket can take more, 0 not yet
int writable(int fd) {
  WSAPOLLFD entry{socketOf(fd), POLLOUT, 0};
  return WSAPoll(&entry, 1, 0);
}

/// 1 when the socket is ready to write (or read), or closed; 0 when the time ran out, -1 on error
int ready(int fd, bool write, int milliseconds) {
  WSAPOLLFD entry{socketOf(fd), short(write ? POLLOUT : POLLIN), 0};
  const int result = WSAPoll(&entry, 1, milliseconds);
  return result >= 0 ? result : failed();
}

int clamp(size_t size) { return int(std::min<size_t>(size, INT_MAX)); }

ssize_t send(int fd, const void *data, size_t size, int flags) {
  const int sent = ::send(socketOf(fd), static_cast<const char *>(data), clamp(size), flags);
  return sent < 0 ? failed() : sent;
}

ssize_t sendTo(int fd, const void *data, size_t size, int flags, const sockaddr *to, socklen_t length) {
  const int sent = ::sendto(socketOf(fd), static_cast<const char *>(data), clamp(size), flags, to, length);
  return sent < 0 ? failed() : sent;
}

/// Up to 16 parts in one call: the caller sends the rest after
ssize_t sendParts(int fd, const iovec *parts, size_t count, int flags) {
  WSABUF buffers[16];
  const size_t n = std::min<size_t>(count, 16);
  for (size_t i = 0; i < n; ++i) {
    buffers[i].buf = static_cast<CHAR *>(parts[i].iov_base);
    buffers[i].len = ULONG(std::min<size_t>(parts[i].iov_len, INT_MAX));
  }
  DWORD sent = 0;
  return WSASend(socketOf(fd), buffers, DWORD(n), &sent, DWORD(flags), nullptr, nullptr) != 0 ? failed()
                                                                                              : ssize_t(sent);
}

ssize_t recv(int fd, void *data, size_t size, int flags) {
  const int read = ::recv(socketOf(fd), static_cast<char *>(data), clamp(size), flags);
  return read < 0 ? failed() : read;
}

ssize_t recvFrom(int fd, void *data, size_t size, int flags, sockaddr *from, socklen_t *length) {
  const int read = ::recvfrom(socketOf(fd), static_cast<char *>(data), clamp(size), flags, from, length);
  return read < 0 ? failed() : read;
}

int localAddress(int fd, sockaddr *address, socklen_t *length) {
  return ::getsockname(socketOf(fd), address, length) == 0 ? 0 : failed();
}

int peerAddress(int fd, sockaddr *address, socklen_t *length) {
  return ::getpeername(socketOf(fd), address, length) == 0 ? 0 : failed();
}

#else

void startWinsock() {}

int socket(int family, int type) { return ::socket(family, type, 0); }

int setNonBlocking(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int close(int fd) { return ::close(fd); }

int setOption(int fd, int level, int name, const void *value, socklen_t size) {
  return setsockopt(fd, level, name, value, size);
}

int getOption(int fd, int level, int name, void *value, socklen_t *size) {
  return getsockopt(fd, level, name, value, size);
}

int bind(int fd, const sockaddr *address, socklen_t length) { return ::bind(fd, address, length); }

int listen(int fd, int backlog) { return ::listen(fd, backlog); }

int accept(int fd) { return ::accept(fd, nullptr, nullptr); }

/// 0, or the error: EINPROGRESS while a non-blocking connect goes on
int connect(int fd, const sockaddr *address, socklen_t length) {
  return ::connect(fd, address, length) == 0 ? 0 : errno;
}

/// 1 when the socket can take more, 0 not yet
int writable(int fd) {
  pollfd entry{fd, POLLOUT, 0};
  return poll(&entry, 1, 0);
}

/// 1 when the socket is ready to write (or read), or closed; 0 when the time ran out, -1 on error
int ready(int fd, bool write, int milliseconds) {
  pollfd entry{fd, short(write ? POLLOUT : POLLIN), 0};
  int result;
  do {
    result = poll(&entry, 1, milliseconds);
  } while (result < 0 && errno == EINTR);
  return result;
}

ssize_t send(int fd, const void *data, size_t size, int flags) { return ::send(fd, data, size, flags); }

ssize_t sendParts(int fd, const iovec *parts, size_t count, int flags) {
  msghdr message{};
  message.msg_iov = const_cast<iovec *>(parts);
  message.msg_iovlen = decltype(message.msg_iovlen)(std::min<size_t>(count, 64)); // below every IOV_MAX
  return ::sendmsg(fd, &message, flags);
}

ssize_t sendTo(int fd, const void *data, size_t size, int flags, const sockaddr *to, socklen_t length) {
  return ::sendto(fd, data, size, flags, to, length);
}

ssize_t recv(int fd, void *data, size_t size, int flags) { return ::recv(fd, data, size, flags); }

ssize_t recvFrom(int fd, void *data, size_t size, int flags, sockaddr *from, socklen_t *length) {
  return ::recvfrom(fd, data, size, flags, from, length);
}

int localAddress(int fd, sockaddr *address, socklen_t *length) { return ::getsockname(fd, address, length); }

int peerAddress(int fd, sockaddr *address, socklen_t *length) { return ::getpeername(fd, address, length); }

#endif

} // namespace sys

[[noreturn]] void failErrno(const std::string &what) { throw std::runtime_error(what + ": " + errorText(errno)); }

void setNonBlocking(int fd) {
  if (sys::setNonBlocking(fd) < 0) {
    failErrno("O_NONBLOCK");
  }
}

void setOption(int fd, int level, int name, int value, const char *what) {
  if (sys::setOption(fd, level, name, &value, sizeof(value)) < 0) {
    failErrno(what);
  }
}

void setBuffersOf(int fd, Buffers buffers) {
  if (buffers.send > 0) {
    setOption(fd, SOL_SOCKET, SO_SNDBUF, buffers.send, "SO_SNDBUF");
  }
  if (buffers.receive > 0) {
    setOption(fd, SOL_SOCKET, SO_RCVBUF, buffers.receive, "SO_RCVBUF");
  }
}

/// A socket that doesn't end the process with SIGPIPE when the peer is gone (macOS; Linux: MSG_NOSIGNAL)
Socket newSocket(int family, int type) {
  Socket socket(sys::socket(family, type));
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

std::string errorText(int error) { return std::generic_category().message(error); }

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
  sys::startWinsock();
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
    sys::close(_fd);
    _fd = -1;
  }
}

sockaddr_storage Socket::localAddress() const {
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  sys::localAddress(_fd, reinterpret_cast<sockaddr *>(&address), &length);
  return address;
}

sockaddr_storage Socket::peerAddress() const {
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  sys::peerAddress(_fd, reinterpret_cast<sockaddr *>(&address), &length);
  return address;
}

void setBuffers(const Socket &socket, Buffers buffers) { setBuffersOf(socket.fd(), buffers); }

Socket tcpListen(const sockaddr_storage &address, Buffers buffers) {
  Socket socket = newSocket(address.ss_family, SOCK_STREAM);
#ifdef _WIN32
  // Windows' SO_REUSEADDR lets another socket take the port; it needs nothing for the connections that close
  setOption(socket.fd(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1, "SO_EXCLUSIVEADDRUSE");
#else
  setOption(socket.fd(), SOL_SOCKET, SO_REUSEADDR, 1, "SO_REUSEADDR");
#endif
  setBuffersOf(socket.fd(), buffers); // before listen(): the window scale of the connections depends on it
  if (sys::bind(socket.fd(), reinterpret_cast<const sockaddr *>(&address), lengthOf(address)) < 0) {
    failErrno("listen on " + describe(address));
  }
  if (sys::listen(socket.fd(), 128) < 0) {
    failErrno("listen on " + describe(address));
  }
  return socket;
}

Socket tcpAccept(const Socket &listener) {
  Socket socket(sys::accept(listener.fd()));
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

Socket tcpConnect(const sockaddr_storage &address, Buffers buffers) {
  Socket socket = newSocket(address.ss_family, SOCK_STREAM);
  setOption(socket.fd(), IPPROTO_TCP, TCP_NODELAY, 1, "TCP_NODELAY");
  setBuffersOf(socket.fd(), buffers); // before connect(): the window scale depends on it
  if (const int error = sys::connect(socket.fd(), reinterpret_cast<const sockaddr *>(&address), lengthOf(address));
      error != 0 && error != EINPROGRESS) {
    errno = error;
    failErrno("connect to " + describe(address));
  }
  return socket;
}

bool waitReady(const Socket &socket, bool writable, std::chrono::milliseconds timeout) {
  const int result = sys::ready(socket.fd(), writable, int(std::clamp<int64_t>(timeout.count(), 0, INT_MAX)));
  if (result < 0) {
    failErrno("poll");
  }
  return result > 0;
}

int connectResult(const Socket &socket) {
  if (sys::writable(socket.fd()) == 0) {
    return EINPROGRESS;
  }
  int error = 0;
  socklen_t length = sizeof(error);
  sys::getOption(socket.fd(), SOL_SOCKET, SO_ERROR, &error, &length);
#ifdef _WIN32
  return error == 0 ? 0 : sys::errnoOf(error);
#else
  return error;
#endif
}

Socket udpSender(const sockaddr_storage &destination, std::string_view interface, int ttl, int sendBuffer) {
  Socket socket = newSocket(destination.ss_family, SOCK_DGRAM);
  setBuffersOf(socket.fd(), {sendBuffer, 0}); // macOS: also the largest datagram, 9216 bytes by default
  if (isMulticast(destination)) {
    if (destination.ss_family == AF_INET) {
#ifdef _WIN32
      using Byte = DWORD; // Windows takes a DWORD
#else
      using Byte = unsigned char;
#endif
      const auto hops = static_cast<Byte>(ttl);
      const Byte loop = 1;
      if (sys::setOption(socket.fd(), IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof(hops)) < 0 ||
          sys::setOption(socket.fd(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)) < 0) {
        failErrno("multicast options");
      }
      if (!interface.empty()) {
        const in_addr address = resolveIPv4(interface);
        if (sys::setOption(socket.fd(), IPPROTO_IP, IP_MULTICAST_IF, &address, sizeof(address)) < 0) {
          failErrno("multicast interface " + std::string(interface));
        }
      }
    } else {
      setOption(socket.fd(), IPPROTO_IPV6, IPV6_MULTICAST_HOPS, ttl, "IPV6_MULTICAST_HOPS");
      setOption(socket.fd(), IPPROTO_IPV6, IPV6_MULTICAST_LOOP, 1, "IPV6_MULTICAST_LOOP");
    }
  }
  if (const int error =
          sys::connect(socket.fd(), reinterpret_cast<const sockaddr *>(&destination), lengthOf(destination))) {
    errno = error;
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
      reinterpret_cast<sockaddr_in6 &>(local).sin6_addr = in6_addr{}; // any
    }
  }
  if (sys::bind(socket.fd(), reinterpret_cast<const sockaddr *>(&local), lengthOf(local)) < 0) {
    failErrno("UDP on " + describe(address));
  }
  if (multicast) {
    if (address.ss_family == AF_INET) {
      ip_mreq request{};
      request.imr_multiaddr = reinterpret_cast<const sockaddr_in &>(address).sin_addr;
      request.imr_interface.s_addr = interface.empty() ? htonl(INADDR_ANY) : resolveIPv4(interface).s_addr;
      if (sys::setOption(socket.fd(), IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) < 0) {
        failErrno("join " + describe(address));
      }
    } else {
      ipv6_mreq request{};
      request.ipv6mr_multiaddr = reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr;
      if (sys::setOption(socket.fd(), IPPROTO_IPV6, IPV6_JOIN_GROUP, &request, sizeof(request)) < 0) {
        failErrno("join " + describe(address));
      }
    }
  }
  return socket;
}

ssize_t sendSome(const Socket &socket, const void *data, size_t size) {
  const ssize_t sent = sys::send(socket.fd(), data, size, SendFlags);
  if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) {
    return 0;
  }
  return sent;
}

ssize_t sendParts(const Socket &socket, std::span<const iovec> parts) {
  const ssize_t sent = sys::sendParts(socket.fd(), parts.data(), parts.size(), SendFlags);
  if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS)) {
    return 0;
  }
  return sent;
}

ssize_t receiveSome(const Socket &socket, void *data, size_t size) { return sys::recv(socket.fd(), data, size, 0); }

ssize_t sendTo(const Socket &socket, const void *data, size_t size, const sockaddr *to, socklen_t length) {
  return sys::sendTo(socket.fd(), data, size, SendFlags, to, length);
}

Buffers buffersOf(const Socket &socket) {
  Buffers buffers;
  socklen_t length = sizeof(int);
  sys::getOption(socket.fd(), SOL_SOCKET, SO_SNDBUF, &buffers.send, &length);
  length = sizeof(int);
  sys::getOption(socket.fd(), SOL_SOCKET, SO_RCVBUF, &buffers.receive, &length);
  return buffers;
}

namespace {

/// A datagram the system refused because it is full: lost, but no error to report
bool isFull(int error) { return error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS; }

} // namespace

size_t DatagramSender::send(const Socket &socket, int &error) {
  const std::span<const iovec> datagrams = _datagrams;
  size_t lost = 0;
  error = 0;
#ifdef NNATIVE_SENDMMSG
  if (_headers == nullptr) {
    _headers = std::make_unique<std::byte[]>(sizeof(mmsghdr) * Batch);
  }
  auto *headers = reinterpret_cast<mmsghdr *>(_headers.get());
  size_t next = 0;
  while (next < datagrams.size()) {
    const size_t count = std::min(Batch, datagrams.size() - next);
    for (size_t i = 0; i < count; ++i) {
      headers[i] = {};
      headers[i].msg_hdr.msg_iov = const_cast<iovec *>(&datagrams[next + i]);
      headers[i].msg_hdr.msg_iovlen = 1;
    }
    const int sent = sendmmsg(socket.fd(), headers, unsigned(count), SendFlags);
    if (sent <= 0) {
      // The first datagram failed: lost, the next call tries the others
      if (!isFull(errno)) {
        error = errno;
      }
      ++lost;
      ++next;
    } else {
      next += size_t(sent);
    }
  }
#else
  for (const iovec &datagram : datagrams) {
    if (sys::send(socket.fd(), datagram.iov_base, datagram.iov_len, SendFlags) < 0) {
      if (!isFull(errno)) {
        error = errno;
      }
      ++lost;
    }
  }
#endif
  _datagrams.clear();
  return lost;
}

struct DatagramReceiver::Slots {
#ifdef NNATIVE_RECVMMSG
  static constexpr size_t Count = 16;
#else
  static constexpr size_t Count = 1;
#endif
  std::unique_ptr<uint64_t[]> buffers = std::make_unique<uint64_t[]>(Count * MaxDatagram / 8);
  sockaddr_storage from[Count];
  socklen_t fromLength[Count];
  size_t size[Count];
#ifdef NNATIVE_RECVMMSG
  iovec iov[Count];
  mmsghdr headers[Count];
#endif
  std::byte *buffer(size_t i) const { return reinterpret_cast<std::byte *>(buffers.get()) + i * MaxDatagram; }
};

DatagramReceiver::DatagramReceiver() : _slots(std::make_unique<Slots>()) {}

DatagramReceiver::~DatagramReceiver() = default;

size_t DatagramReceiver::receive(const Socket &socket) {
  Slots &slots = *_slots;
#ifdef NNATIVE_RECVMMSG
  for (size_t i = 0; i < Slots::Count; ++i) {
    slots.iov[i] = {slots.buffer(i), MaxDatagram};
    slots.headers[i] = {};
    slots.headers[i].msg_hdr.msg_name = &slots.from[i];
    slots.headers[i].msg_hdr.msg_namelen = sizeof(sockaddr_storage);
    slots.headers[i].msg_hdr.msg_iov = &slots.iov[i];
    slots.headers[i].msg_hdr.msg_iovlen = 1;
  }
  const int count = recvmmsg(socket.fd(), slots.headers, unsigned(Slots::Count), MSG_DONTWAIT, nullptr);
  if (count <= 0) {
    return 0;
  }
  for (size_t i = 0; i < size_t(count); ++i) {
    slots.size[i] = slots.headers[i].msg_len;
    slots.fromLength[i] = slots.headers[i].msg_hdr.msg_namelen;
  }
  return size_t(count);
#else
  slots.fromLength[0] = sizeof(sockaddr_storage);
  const ssize_t count = sys::recvFrom(socket.fd(), slots.buffer(0), MaxDatagram, 0,
                                      reinterpret_cast<sockaddr *>(&slots.from[0]), &slots.fromLength[0]);
  if (count <= 0) {
    return 0;
  }
  slots.size[0] = size_t(count);
  return 1;
#endif
}

std::span<const std::byte> DatagramReceiver::data(size_t i) const { return {_slots->buffer(i), _slots->size[i]}; }

const sockaddr_storage &DatagramReceiver::from(size_t i) const { return _slots->from[i]; }

socklen_t DatagramReceiver::fromLength(size_t i) const { return _slots->fromLength[i]; }

size_t DatagramReceiver::batch() const { return Slots::Count; }

sockaddr_storage resolveParam(const ConfigValue &params, std::string_view key) {
  const ConfigValue &value = params.at(key);
  try {
    return resolve(value.asString());
  } catch (const std::invalid_argument &e) {
    throw ConfigError(value.location(), e.what());
  }
}

} // namespace native::engine::netio
