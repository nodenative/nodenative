#pragma once

// What the tests need of the system, the same on Linux, macOS and Windows: temporary folders, the pid, the
// environment, and blocking sockets that talk raw to the servers under test.

#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <uv.h> // ssize_t, and winsock2.h before windows.h
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace nntest {

inline int64_t processId() {
#ifdef _WIN32
  return int64_t(GetCurrentProcessId());
#else
  return int64_t(::getpid());
#endif
}

inline void setEnv(const std::string &name, const std::string &value) {
#ifdef _WIN32
  _putenv_s(name.c_str(), value.c_str());
#else
  ::setenv(name.c_str(), value.c_str(), 1);
#endif
}

inline void unsetEnv(const std::string &name) {
#ifdef _WIN32
  _putenv_s(name.c_str(), ""); // an empty value removes it
#else
  ::unsetenv(name.c_str());
#endif
}

/// A new folder in the temporary folder of the system, removed with what is in it by the destructor
class TempDir {
public:
  explicit TempDir(std::string_view prefix) {
    std::random_device random;
    const std::filesystem::path base = std::filesystem::temp_directory_path();
    for (int attempt = 0; attempt < 100; ++attempt) {
      const std::filesystem::path path = base / (std::string(prefix) + "-" + std::to_string(random() % 1000000000));
      std::error_code error;
      if (std::filesystem::create_directory(path, error)) {
        _path = path.generic_string();
        return;
      }
    }
    throw std::runtime_error("no new folder in " + base.string());
  }
  TempDir(const TempDir &) = delete;
  TempDir &operator=(const TempDir &) = delete;
  ~TempDir() {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }
  const std::string &path() const { return _path; }

private:
  std::string _path;
};

/// A blocking socket to a port of 127.0.0.1, closed by its destructor
class TestSocket {
public:
  /// A TCP connection, with the receive buffer of the system if receiveBuffer is 0; invalid if it is refused
  static TestSocket tcp(uint16_t port, int receiveBuffer = 0) {
    TestSocket socket(SOCK_STREAM);
    socket.setReceiveBuffer(receiveBuffer); // before the connect: the window scale depends on it
    const sockaddr_in address = loopback(port);
    if (::connect(socket._fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
      socket.close();
    }
    return socket;
  }
  /// A UDP socket, to send with sendTo()
  static TestSocket udp() { return TestSocket(SOCK_DGRAM); }
  /// A UDP socket bound to a port of 127.0.0.1, a free one if port is 0, to receive: port() says which; invalid if
  /// the port is taken
  static TestSocket udpBound(int receiveBuffer = 0, uint16_t port = 0) {
    TestSocket socket(SOCK_DGRAM);
    socket.setReceiveBuffer(receiveBuffer);
    const sockaddr_in address = loopback(port);
    if (::bind(socket._fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0) {
      socket.close();
    }
    return socket;
  }
  /// A TCP socket that listens on a free port of 127.0.0.1, and never accepts: the system does the handshakes
  static TestSocket tcpListener() {
    TestSocket socket(SOCK_STREAM);
    const sockaddr_in address = loopback(0);
    if (::bind(socket._fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) != 0 ||
        ::listen(socket._fd, 16) != 0) {
      socket.close();
    }
    return socket;
  }

  TestSocket(TestSocket &&other) noexcept : _fd(std::exchange(other._fd, Invalid)) {}
  TestSocket &operator=(TestSocket &&other) noexcept {
    if (this != &other) {
      close();
      _fd = std::exchange(other._fd, Invalid);
    }
    return *this;
  }
  ~TestSocket() { close(); }

  explicit operator bool() const { return _fd != Invalid; }

  /// The local port
  uint16_t port() const {
    sockaddr_in address{};
    socklen_t length = sizeof(address);
    ::getsockname(_fd, reinterpret_cast<sockaddr *>(&address), &length);
    return ntohs(address.sin_port);
  }
  /// SO_RCVBUF, if size is not 0
  void setReceiveBuffer(int size) const {
    if (size != 0) {
      ::setsockopt(_fd, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&size), sizeof(size));
    }
  }

  /// Bytes sent, or -1
  ssize_t send(std::string_view data) const { return ::send(_fd, data.data(), Length(data.size()), 0); }
  ssize_t sendTo(std::string_view data, uint16_t port) const {
    const sockaddr_in address = loopback(port);
    return ::sendto(_fd, data.data(), Length(data.size()), 0, reinterpret_cast<const sockaddr *>(&address),
                    sizeof(address));
  }
  /// Bytes received, 0 at the end, -1 on an error. all: waits for size bytes or the end.
  ssize_t receive(void *data, size_t size, bool all = false) const {
    return ::recv(_fd, static_cast<char *>(data), Length(size), all ? MSG_WAITALL : 0);
  }
  /// Waits up to timeout milliseconds for something to read, or the end
  bool readable(int timeout) const {
#ifdef _WIN32
    WSAPOLLFD entry{_fd, POLLIN, 0};
    return WSAPoll(&entry, 1, timeout) > 0;
#else
    pollfd entry{_fd, POLLIN, 0};
    return ::poll(&entry, 1, timeout) > 0;
#endif
  }
  /// No more sending: the peer reads the end
  void shutdownSend() const {
#ifdef _WIN32
    ::shutdown(_fd, SD_SEND);
#else
    ::shutdown(_fd, SHUT_WR);
#endif
  }
  void close() {
    if (_fd != Invalid) {
#ifdef _WIN32
      closesocket(_fd);
#else
      ::close(_fd);
#endif
      _fd = Invalid;
    }
  }

private:
#ifdef _WIN32
  using Handle = SOCKET;
  using Length = int;
  static constexpr Handle Invalid = INVALID_SOCKET;
#else
  using Handle = int;
  using Length = size_t;
  static constexpr Handle Invalid = -1;
#endif

  explicit TestSocket(int type) {
#ifdef _WIN32
    static const bool started = [] {
      WSADATA data;
      return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    (void)started;
#endif
    _fd = ::socket(AF_INET, type, 0);
  }

  static sockaddr_in loopback(uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
  }

  Handle _fd = Invalid;
};

} // namespace nntest
