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
  if (!_first) {
    if (_balanced) {
      return Error(iBind(_port, true));
    }
#ifdef _WIN32
    // A socket belongs to the completion port of one loop: the first one serves the port alone, see Cluster
    return Error(UV_ENOTSUP);
#else
    const int fd = fcntl(_socket, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) {
      return Error(uv_translate_sys_error(errno));
    }
    const int result = iOpen(fd);
    if (result != 0) {
      ::close(fd);
    }
    return Error(result);
#endif
  }

  int result = iBind(_port, true);
  if (result == UV_ENOTSUP) {
    _balanced = false;
    result = iBind(_port, false);
  }
#ifndef _WIN32
  if (result == 0) {
    result = uv_fileno(iHandle, &_socket);
  }
#endif
  if (result == 0 && _port == 0) {
    sockaddr_storage address = {};
    int size = sizeof(address);
    sockaddr *name = reinterpret_cast<sockaddr *>(&address);
    result = iHandle->type == UV_TCP ? uv_tcp_getsockname(reinterpret_cast<uv_tcp_t *>(iHandle), name, &size)
                                     : uv_udp_getsockname(reinterpret_cast<uv_udp_t *>(iHandle), name, &size);
    _port = ntohs(address.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6 &>(address).sin6_port
                                                : reinterpret_cast<sockaddr_in &>(address).sin_port);
  }
  if (result != 0) {
    return Error(result);
  }
  _first = false;
  return Error();
}

} /* namespace net */
} /* namespace native */
