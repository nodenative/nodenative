#include "native/net/Tcp.hpp"
#include "native/async.hpp"
#include "native/async.ipp"
#include "native/async/RequestPromise.hpp"
#include "native/net/net_utils.hpp"

#ifndef _WIN32
#include <fcntl.h>
#endif

namespace native {
namespace net {

namespace {

bool toSockAddr(const std::string &ip, const int port, const int version, sockaddr_storage &oAddr, Error &oError) {
  if (version == 4) {
    return to_ip4_addr(ip, port, reinterpret_cast<ip4_addr &>(oAddr), oError);
  }
  if (version == 6) {
    return to_ip6_addr(ip, port, reinterpret_cast<ip6_addr &>(oAddr), oError);
  }
  oError = UV_EAFNOSUPPORT;
  return false;
}

} /* namespace */

std::shared_ptr<Tcp> Tcp::Create() {
  std::shared_ptr<Tcp> instance(new Tcp(Loop::GetInstanceSafe()));
  instance->init();
  return instance;
}

std::shared_ptr<Tcp> Tcp::Create(std::shared_ptr<native::Loop> iLoop) {
  std::shared_ptr<Tcp> instance(new Tcp(iLoop));
  instance->init();
  return instance;
}

Tcp::Tcp(std::shared_ptr<native::Loop> iLoop)
    : base::Stream(iLoop), _uvTcpInstance(new uv_tcp_t), _connecting(false), _connected(false) {
  NNATIVE_FCALL();

}

Tcp::~Tcp() { }

void Tcp::init() {
  init(reinterpret_cast<uv_handle_t *>(_uvTcpInstance.get()));
  uv_tcp_init(_loop->get(), get<uv_tcp_t>());
}

void Tcp::init(uv_handle_t *iHandlePtr) { Stream::init(iHandlePtr); }

bool Tcp::bind(const std::string &ip, const int port, Error &oError, const int version) {
  sockaddr_storage addr = {};
  if (!toSockAddr(ip, port, version, addr, oError)) {
    NNATIVE_DEBUG("wrong address: " << oError.str());
    return false;
  }

  oError = uv_tcp_bind(get<uv_tcp_t>(), reinterpret_cast<sockaddr *>(&addr), 0);
  NNATIVE_DEBUG("uv_tcp_bind result: " << oError.code());
  return !oError;
}

bool Tcp::bind(const std::string &ip, const int port, const int version) {
  Error err;
  return bind(ip, port, err, version);
}

Error Tcp::bind(const std::string &ip, SharedPort &ioPort) {
  return ioPort.bind(get(),
                     [&](int port, bool balanced) -> int {
                       sockaddr_storage addr = {};
                       Error error;
                       if (!toSockAddr(ip, port, ip.find(':') == std::string::npos ? 4 : 6, addr, error)) {
                         return error.code();
                       }
                       return uv_tcp_bind(get<uv_tcp_t>(), reinterpret_cast<sockaddr *>(&addr),
                                          balanced ? UV_TCP_REUSEPORT : 0);
                     },
                     [&](int fd) -> int { return uv_tcp_open(get<uv_tcp_t>(), fd); });
}

int Tcp::duplicate() const {
#ifdef _WIN32
  return -1;
#else
  uv_os_fd_t socket;
  return uv_fileno(get(), &socket) == 0 ? fcntl(socket, F_DUPFD_CLOEXEC, 0) : -1;
#endif
}

void Tcp::Connect(uv_connect_t *req, int status) {
  std::unique_ptr<RequestPromiseInstance<void, uv_connect_t, Tcp>> reqInstance(
      static_cast<RequestPromiseInstance<void, uv_connect_t, Tcp> *>(req->data));
    reqInstance->_instance->_connected = (status == 0);
  reqInstance->_instance->_connecting = false;
  if (status == 0) {
    reqInstance->_promise.resolve();
  } else {
    reqInstance->_promise.reject(FutureError(status, "Error in uv_tcp_connect"));
  }
}

Future<void> Tcp::connect(const std::string &ip, const int port, const int version) {
  if (_connected || _connecting) {
    return Promise<void>::Reject(_loop, "Already connected");
  }

  Error currError;
  sockaddr_storage addr = {};
  if (!toSockAddr(ip, port, version, addr, currError)) {
    return Promise<void>::Reject(_loop, FutureError(currError.code(), "wrong socket address"));
  }

  std::unique_ptr<RequestPromiseInstance<void, uv_connect_t, Tcp>> reqInstance(
      new RequestPromiseInstance<void, uv_connect_t, Tcp>(_loop, getInstanceTcp()));
  currError = uv_tcp_connect(&reqInstance->_req, get<uv_tcp_t>(), reinterpret_cast<sockaddr *>(&addr), &Tcp::Connect);

  if (currError) {
    return Promise<void>::Reject(_loop, FutureError(currError.code(), "Error in uv_tcp_connect"));
  }

  Future<void> future = reqInstance->_promise.getFuture();

  reqInstance.release();
  _connecting = true;
  return future;
}

bool Tcp::getsockname(bool &ip4, std::string &ip, int &port) {
  struct sockaddr_storage addr;
  int len = sizeof(addr);
  if (uv_tcp_getsockname(get<uv_tcp_t>(), reinterpret_cast<struct sockaddr *>(&addr), &len) == 0) {
    ip4 = (addr.ss_family == AF_INET);
    if (ip4)
      return from_ip4_addr(reinterpret_cast<ip4_addr *>(&addr), ip, port);
    else
      return from_ip6_addr(reinterpret_cast<ip6_addr *>(&addr), ip, port);
  }
  return false;
}

bool Tcp::getpeername(bool &ip4, std::string &ip, int &port) {
  struct sockaddr_storage addr;
  int len = sizeof(addr);
  if (uv_tcp_getpeername(get<uv_tcp_t>(), reinterpret_cast<struct sockaddr *>(&addr), &len) == 0) {
    ip4 = (addr.ss_family == AF_INET);
    if (ip4)
      return from_ip4_addr(reinterpret_cast<ip4_addr *>(&addr), ip, port);
    else
      return from_ip6_addr(reinterpret_cast<ip6_addr *>(&addr), ip, port);
  }
  return false;
}

} /* namespace native */
} /* namespace net */
