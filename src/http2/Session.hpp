#ifndef __NATIVE_SRC_HTTP2_SESSION_HPP__
#define __NATIVE_SRC_HTTP2_SESSION_HPP__

#include "../http/StreamExchange.hpp"
#include "native/Timer.hpp"
#include "native/net/Socket.hpp"

#include <map>
#include <memory>

struct nghttp2_session;

namespace native {
namespace http2 {

/** HTTP/2 connection for server and client.
 * It is kept alive from start() to close().
 */
class Session : public http::StreamSession, public http::ServerSession, public std::enable_shared_from_this<Session> {
public:
  static std::shared_ptr<Session> CreateServer(std::shared_ptr<net::Socket> iSocket, std::shared_ptr<http::Server> iServer);
  static std::shared_ptr<Session> CreateClient(std::shared_ptr<net::Socket> iSocket, std::shared_ptr<Loop> iLoop);
  ~Session() override;

  /** Take over the socket, which is ready to be used
   * @param iData data that is already received
   */
  void start(const std::string &iData = "");
  void close() override;

  /// Send a request, only for client
  std::shared_ptr<http::StreamExchange> request(const http::StreamRequest &iRequest);
  /// false if it is closed or if the server doesn't accept new requests
  bool isOpen() const;
  void setRef(const bool iRef) { _socket->setRef(iRef); }

  // StreamSession
  void submitResponse(http::StreamExchange &iExchange, const http::HeaderList &iHeaders, const bool iHasBody) override;
  void resume(http::StreamExchange &iExchange) override;
  void resetStream(http::StreamExchange &iExchange) override;
  std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const override {
    return _socket->getPeerCertificate();
  }

private:
  struct Callbacks;
  friend struct Callbacks;

  Session(std::shared_ptr<net::Socket> iSocket, std::shared_ptr<http::Server> iServer, std::shared_ptr<Loop> iLoop);
  void onData(const char *buf, ssize_t len);
  void flush();
  void shutdown(const FutureError &iError);
  void restartIdleTimer();

  std::shared_ptr<net::Socket> _socket;
  std::shared_ptr<http::Server> _server;
  std::shared_ptr<Loop> _loop;
  std::shared_ptr<Timer> _idleTimer;
  std::shared_ptr<Session> _self;
  nghttp2_session *_session;
  std::map<int64_t, std::shared_ptr<http::StreamExchange>> _streams;
  size_t _pendingWrite;
  std::vector<std::weak_ptr<http::StreamExchange>> _newStreams;
  bool _busy; // nghttp2 doesn't allow to send from its callbacks
  bool _restartIdle = false;
  bool _closed;
};

} /* namespace http2 */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP2_SESSION_HPP__ */
