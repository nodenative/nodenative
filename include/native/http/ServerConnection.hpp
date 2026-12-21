#ifndef __NATIVE_HTTP_SERVERCONNECTION_HPP__
#define __NATIVE_HTTP_SERVERCONNECTION_HPP__

#include "../Timer.hpp"
#include "../net/Socket.hpp"
#include "MessageBase.hpp"

#include <memory>

namespace native {

namespace http {

class Server;
class ConnectionTimeouts;
struct ConnectionTimeoutList;
class ServerRequest;
class ServerResponse;
struct Principal;

/** Sends a response over one HTTP/2 or HTTP/3 stream.
 */
class ServerStream {
public:
  virtual ~ServerStream() {}
  /** Queue a part of the response.
   * @param iHeaders set only for the first part
   * @param iLast    it is the end of the response
   * @return resolved when the data was passed to the transport, so it can be used to limit the memory
   */
  virtual Future<void> send(const int iStatus, const Headers *iHeaders, const std::string &iBody, const bool iLast) = 0;
  /// Cancel the stream
  virtual void reset() = 0;
  /// TLS: the verified certificate of the client, nullptr without one
  virtual std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const { return {}; }
};

/** One request and its response.
 * HTTP/1.x connection processes the requests one by one and uses the same instance for all of them.
 * With HTTP/2 and HTTP/3 each stream has its own instance.
 */
class ServerConnection : public std::enable_shared_from_this<ServerConnection> {
  friend class ServerRequest;
  friend class ServerResponse;
  friend class Server;
  friend class ServerPlugin;
  friend class StreamExchange;
  friend class ConnectionTimeouts;

protected:
  /// Accept the pending connection of the server
  ServerConnection(std::shared_ptr<Server> server);
  ServerConnection(std::shared_ptr<Server> server, std::shared_ptr<ServerStream> stream);

public:
  static std::shared_ptr<ServerConnection> Create(std::shared_ptr<Server> iServer);
  static std::shared_ptr<ServerConnection> Create(std::shared_ptr<Server> iServer,
                                                  std::shared_ptr<ServerStream> iStream);
  virtual ~ServerConnection();

  std::shared_ptr<ServerConnection> getInstance() { return this->shared_from_this(); }
  std::shared_ptr<Server> getServer() { return _server; }

  ServerRequest &getRequest();
  ServerResponse &getResponse();
  /// TLS: the certificate of the client, verified with the authorities of the listener's tls::ClientAuth; nullptr
  /// without one. The same for HTTP/1.1, HTTP/2 and HTTP/3.
  std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const;

  /// HTTP/1.1: a user that the connection keeps for its next requests, as connection-based authentication (Negotiate)
  /// asks: the plugin that authenticated it gives it to them. Ignored on an HTTP/2 or HTTP/3 stream, whose
  /// ServerConnection ends with the stream.
  void keepPrincipal(std::shared_ptr<const Principal> iPrincipal) {
    if (!_stream) {
      _keptPrincipal = std::move(iPrincipal);
    }
  }
  /// nullptr if none
  const std::shared_ptr<const Principal> &keptPrincipal() const { return _keptPrincipal; }

  /** Takes the connection over for another protocol, after its handshake (WebSocket::Accept()): sends the response's
   * headers, 101 Switching Protocols on HTTP/1.1 (iHeaders has Upgrade) or 200 on a stream of HTTP/2 or HTTP/3
   * (extended CONNECT), then gives iData what the client sends from now, and calls iEnd when the client ends it. The
   * request's body received so far comes first. The response, and the server's timeouts, don't apply anymore; close()
   * still closes it, and so does the server's close().
   */
  void upgrade(const Headers &iHeaders, std::function<void(const char *, size_t)> iData, std::function<void()> iEnd);
  bool isUpgraded() const { return _upgraded; }
  /// After upgrade(): sends data. The Future is resolved when the transport took it.
  Future<void> writeUpgraded(std::string iData);
  /// After upgrade(): the end of what the server sends (the end of the stream; HTTP/1.1 closes the socket)
  void endUpgraded();
  /// After upgrade(): close() after iSeconds unless called again, 0 for never. Uses the server's single timer.
  void setUpgradedTimeout(uint64_t iSeconds);

  Future<void> close();
  bool isClosed() const { return _closed; }
  /// The time this response may take, instead of the server's response timeout: 0 for none, e.g. a stream of events
  /// that the client reads as long as it wants. Only while the response is not sent.
  void setResponseTimeout(uint64_t iSeconds);
  void onClose(std::function<void()> cb) { _closeCbs.push_back(cb); }
  void onRequestReceived(std::function<void()> cb) { _requestReceivedCbs.push_back(cb); }
  void onResponseSent(std::function<void()> cb) { _responseSentCbs.push_back(cb); }

private:
  void startRead();
  void onData(const char *buf, ssize_t len);
  bool detectHttp2();
  void parse();
  void processRequest();
  void handlerFinished(const FutureError *iError);
  void responseSent();
  void finishExchange();
  void sendError(const int iStatus);
  void setTimeout(const uint64_t iSeconds);
  void notifyClosed();
  void onUpgradedData(const char *buf, size_t len);
  void onUpgradedEnd();

protected:
  virtual std::unique_ptr<ServerRequest> createRequest();
  virtual std::unique_ptr<ServerResponse> createResponse();

  std::shared_ptr<Server> _server;
  std::shared_ptr<native::net::Socket> _socket;
  std::shared_ptr<ServerStream> _stream;
  std::unique_ptr<ServerRequest> _request;
  std::unique_ptr<ServerResponse> _response;
  std::shared_ptr<const Principal> _keptPrincipal;
  std::list<std::function<void()>> _closeCbs;
  std::list<std::function<void()>> _requestReceivedCbs;
  std::list<std::function<void()>> _responseSentCbs;

private:
  std::string _input;
  bool _inputEnd = false;
  bool _detecting;
  bool _continueSent;
  bool _parsing;
  bool _processing;
  bool _handlerDone;
  bool _responseDone;
  bool _closed;
  bool _upgraded = false;
  std::function<void(const char *, size_t)> _upgradedData;
  std::function<void()> _upgradedEnd;

  // Place in the timeouts of the server, see ConnectionTimeouts
  ConnectionTimeoutList *_timeoutList = nullptr;
  ServerConnection *_timeoutPrev = nullptr;
  ServerConnection *_timeoutNext = nullptr;
  uint64_t _timeoutDeadline = 0;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_SERVERCONNECTION_HPP__ */
