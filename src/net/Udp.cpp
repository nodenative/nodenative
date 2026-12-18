#include "native/net/Udp.hpp"
#include "native/Error.hpp"
#include "native/net/net_utils.hpp"

namespace native {
namespace net {

std::shared_ptr<Udp> Udp::Create(std::shared_ptr<Loop> iLoop) {
  std::shared_ptr<Udp> instance(new Udp(iLoop));
  instance->init(reinterpret_cast<uv_handle_t *>(&instance->_uvUdp));
  const int result = uv_udp_init(iLoop->get(), &instance->_uvUdp);
  NNATIVE_ASSERT(result == 0);
  return instance;
}

Udp::Udp(std::shared_ptr<Loop> iLoop) : base::Handle(iLoop), _buffer(64 * 1024) {}

int Udp::bind(const std::string &ip, const int port, const unsigned int flags) {
  sockaddr_storage address = {};
  Error error;
  const bool valid = ip.find(':') == std::string::npos
                         ? to_ip4_addr(ip, port, reinterpret_cast<ip4_addr &>(address), error)
                         : to_ip6_addr(ip, port, reinterpret_cast<ip6_addr &>(address), error);
  return valid ? uv_udp_bind(&_uvUdp, reinterpret_cast<sockaddr *>(&address), flags) : error.code();
}

Error Udp::bind(const std::string &ip, const int port) { return Error(bind(ip, port, 0)); }

Error Udp::bind(const std::string &ip, SharedPort &ioPort) {
  return ioPort.bind(get(),
                     [&](int port, bool balanced) { return bind(ip, port, balanced ? UV_UDP_REUSEPORT : 0); },
                     [&](int fd) { return uv_udp_open(&_uvUdp, fd); });
}

Error Udp::connect(const sockaddr *iPeer, std::function<void(const Error &)> iErrorCallback) {
  _errorCallback = std::move(iErrorCallback);
  return Error(uv_udp_connect(&_uvUdp, iPeer));
}

Error Udp::receiveStart(ReceiveCallback iCallback) {
  _callback = std::move(iCallback);
  return Error(uv_udp_recv_start(
      &_uvUdp,
      [](uv_handle_t *handle, size_t, uv_buf_t *buf) {
        Udp *instance = static_cast<Udp *>(handle->data);
        *buf = uv_buf_init(instance->_buffer.data(), instance->_buffer.size());
      },
      [](uv_udp_t *handle, ssize_t size, const uv_buf_t *buf, const sockaddr *from, unsigned flags) {
        if (size < 0) {
          std::shared_ptr<Handle> instance = static_cast<Udp *>(handle->data)->getInstanceHandle();
          auto errorCallback = static_cast<Udp *>(handle->data)->_errorCallback;
          if (errorCallback) {
            errorCallback(Error(static_cast<int>(size)));
          }
          return;
        }
        if (size == 0 || from == nullptr || (flags & UV_UDP_PARTIAL)) {
          return;
        }
        std::shared_ptr<Handle> instance = static_cast<Udp *>(handle->data)->getInstanceHandle();
        ReceiveCallback callback = static_cast<Udp *>(handle->data)->_callback;
        if (callback) {
          callback(reinterpret_cast<const uint8_t *>(buf->base), static_cast<size_t>(size), from);
        }
      }));
}

void Udp::receiveStop() {
  uv_udp_recv_stop(&_uvUdp);
  _callback = nullptr;
  _errorCallback = nullptr;
}

void Udp::send(const sockaddr *iTo, const uint8_t *iData, const size_t iSize) {
  struct Request {
    uv_udp_send_t request;
    std::string data;
  };

  if (isClosing()) {
    return;
  }
  if (_errorCallback) {
    iTo = nullptr; // connected
  }
  uv_buf_t buf = uv_buf_init(reinterpret_cast<char *>(const_cast<uint8_t *>(iData)), iSize);
  const int result = uv_udp_try_send(&_uvUdp, &buf, 1, iTo);
  if (result != UV_EAGAIN) {
    if (result < 0 && _errorCallback) {
      // The system reports a refused packet only once, by the next call for this socket. It may be this one.
      // The caller may be in the middle of something, so tell it later
      std::shared_ptr<Udp> instance = std::static_pointer_cast<Udp>(getInstanceHandle());
      _loop->post([instance, result]() {
        if (auto errorCallback = instance->_errorCallback) {
          errorCallback(Error(result));
        }
      });
    }
    return; // sent, or lost because of other errors
  }
  auto request = std::make_unique<Request>();
  request->request.data = request.get();
  request->data.assign(buf.base, buf.len);
  buf = uv_buf_init(request->data.data(), request->data.size());
  if (uv_udp_send(&request->request, &_uvUdp, &buf, 1, iTo,
                  [](uv_udp_send_t *req, int) { delete static_cast<Request *>(req->data); }) == 0) {
    request.release();
  }
}

bool Udp::getLocalAddress(sockaddr_storage &oAddress) {
  int size = sizeof(oAddress);
  return uv_udp_getsockname(&_uvUdp, reinterpret_cast<sockaddr *>(&oAddress), &size) == 0;
}

} /* namespace net */
} /* namespace native */
