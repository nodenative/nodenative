#ifndef __NATIVE_NET_SHAREDPORT_HPP__
#define __NATIVE_NET_SHAREDPORT_HPP__

#include "../Error.hpp"

#include <functional>

namespace native {
namespace net {

/** Lets many loops to use the same port. The first bind decides how:
 * - each one has its own socket and the kernel distributes the load, if the system supports it
 * - all of them use the same socket
 */
class SharedPort {
public:
  explicit SharedPort(const int iPort) : _port(iPort) {}

  /// The real port after the first bind
  int getPort() const { return _port; }
  bool isBalanced() const { return _balanced; }

  /** Used by Tcp and Udp
   * @param iHandle uv_tcp_t or uv_udp_t
   * @param iBind   bind to the port with or without balancing
   * @param iOpen   use an existing socket
   */
  Error bind(uv_handle_t *iHandle,
             const std::function<int(int port, bool balanced)> &iBind,
             const std::function<int(int fd)> &iOpen);

private:
  int _port;
  bool _first = true;
  bool _balanced = true;
  uv_os_fd_t _socket{};
};

} /* namespace net */
} /* namespace native */

#endif /* __NATIVE_NET_SHAREDPORT_HPP__ */
