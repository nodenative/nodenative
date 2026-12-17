#include "native/net/Socket.hpp"

namespace native {
namespace net {

namespace {

class TcpSocket : public Socket {
public:
  explicit TcpSocket(std::shared_ptr<Tcp> iTcp) : _tcp(std::move(iTcp)) {}

  void start(ReadyCallback iReady, DataCallback iData) override {
    _dataCb = std::move(iData);
    // The TCP read callback keeps this instance until close()
    std::shared_ptr<Socket> instance = shared_from_this();
    _tcp->readStart([this, instance](const char *buf, ssize_t len) {
      if (DataCallback cb = _dataCb) {
        cb(buf, len);
      }
    });
    iReady(Error());
  }

  void setDataCallback(DataCallback iData) override { _dataCb = std::move(iData); }

  Future<void> write(std::string iData) override { return _tcp->write(std::move(iData)); }

  Future<void> close() override {
    _tcp->readStop();
    _dataCb = nullptr;
    return _tcp->close().then([](std::shared_ptr<base::Handle>) {});
  }

  void setRef(const bool iRef) override { iRef ? _tcp->ref() : _tcp->unref(); }

  bool isSecure() const override { return false; }

private:
  std::shared_ptr<Tcp> _tcp;
  DataCallback _dataCb;
};

} /* namespace */

std::shared_ptr<Socket> Socket::Create(std::shared_ptr<Tcp> iTcp) {
  return std::make_shared<TcpSocket>(std::move(iTcp));
}

} /* namespace net */
} /* namespace native */
