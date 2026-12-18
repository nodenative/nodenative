#include "native/net/SharedPort.hpp"

#ifndef _WIN32
#include <fcntl.h>
#include <netinet/in.h>
#include <unistd.h>
#endif

namespace native {
namespace net {

Error SharedPort::bind(uv_handle_t *iHandle,
                       const std::function<int(int port, bool balanced)> &iBind,
                       const std::function<int(int fd)> &iOpen) {
#ifdef _WIN32
  return Error(UV_ENOTSUP);
#else
  if (!_first) {
    if (_balanced) {
      return Error(iBind(_port, true));
    }
    const int fd = fcntl(_socket, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
      return Error(uv_translate_sys_error(errno));
    }
    const int result = iOpen(fd);
    if (result != 0) {
      ::close(fd);
    }
    return Error(result);
  }

  int result = iBind(_port, true);
  if (result == UV_ENOTSUP) {
    _balanced = false;
    result = iBind(_port, false);
  }
  if (result == 0) {
    result = uv_fileno(iHandle, &_socket);
  }
  if (result != 0) {
    return Error(result);
  }
  if (_port == 0) {
    sockaddr_storage address = {};
    socklen_t size = sizeof(address);
    if (getsockname(_socket, reinterpret_cast<sockaddr *>(&address), &size) != 0) {
      return Error(uv_translate_sys_error(errno));
    }
    _port = ntohs(address.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6 &>(address).sin6_port
                                                : reinterpret_cast<sockaddr_in &>(address).sin_port);
  }
  _first = false;
  return Error();
#endif
}

} /* namespace net */
} /* namespace native */
