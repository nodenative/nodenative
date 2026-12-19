#ifndef __NATIVE_NET_UDP_HPP__
#define __NATIVE_NET_UDP_HPP__

#include "../base/Handle.hpp"
#include "SharedPort.hpp"

#include <functional>
#include <string>
#include <vector>

namespace native {
namespace net {

class Udp : public base::Handle {
public:
  typedef std::function<void(const uint8_t *data, size_t size, const sockaddr *from)> ReceiveCallback;

  static std::shared_ptr<Udp> Create(std::shared_ptr<Loop> iLoop);

  Error bind(const std::string &ip, const int port);
  /// Use the same port in many loops
  Error bind(const std::string &ip, SharedPort &ioPort);
  /// Use only one peer. The errors sent back by its host are passed to the error callback
  Error connect(const sockaddr *iPeer, std::function<void(const Error &)> iErrorCallback);
  Error receiveStart(ReceiveCallback iCallback);
  void receiveStop();
  /// Send a datagram. Like for any UDP data, there is no guarantee that it arrives
  void send(const sockaddr *iTo, const uint8_t *iData, const size_t iSize);
  bool getLocalAddress(sockaddr_storage &oAddress);

protected:
  explicit Udp(std::shared_ptr<Loop> iLoop);

private:
  int bind(const std::string &ip, const int port, const unsigned int flags);
  uv_udp_t _uvUdp;
  ReceiveCallback _callback;
  std::function<void(const Error &)> _errorCallback;
  std::vector<char> _buffer;
};

} /* namespace net */
} /* namespace native */

#endif /* __NATIVE_NET_UDP_HPP__ */
