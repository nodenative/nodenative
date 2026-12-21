#ifndef __NATIVE_HTTP_SERVER_HPP__
#define __NATIVE_HTTP_SERVER_HPP__

#include "../net.hpp"
#include "../tls.hpp"
#include "ServerConnection.hpp"
#include "ServerPlugin.hpp"

namespace native {

namespace http {
/** HTTP/2 or HTTP/3 connection, or a listening QUIC socket, owned by the server
 */
class ServerSession {
public:
  virtual ~ServerSession() {}
  virtual void close() = 0;
};

/**
 * HTTP Server class. See example:
 * @example webserver.cpp
 */
class Server : public ServerPlugin {
  friend class ServerConnection;
  friend class ServerPlugin;
  friend class Cluster;

protected:
  Server(std::shared_ptr<Loop> iLoop);
  std::shared_ptr<ServerPlugin> getDefaultPlugin();

public:
  Server() = delete;
  virtual ~Server();

  /** Listen for HTTP/1.x and for HTTP/2 without TLS (h2c with prior knowledge)
   */
  bool listen(const std::string &ip, int port);

  /** Listen for HTTPS. HTTP/2 or HTTP/1.1 is selected by ALPN.
   * @param iClientAuth the certificates to ask the clients for: ServerConnection::getPeerCertificate()
   */
  bool listenTls(const std::string &ip,
                 int port,
                 const std::string &iCertFile,
                 const std::string &iKeyFile,
                 const tls::ClientAuth &iClientAuth = {});

  /** Listen for HTTP/3 over QUIC, `port` is an UDP port.
   * The responses sent by `listenTls()` advertise it with the header Alt-Svc.
   */
  bool listenQuic(const std::string &ip,
                  int port,
                  const std::string &iCertFile,
                  const std::string &iKeyFile,
                  const tls::ClientAuth &iClientAuth = {});

  Future<std::shared_ptr<Server>> close();

  static std::shared_ptr<Server> Create();
  static std::shared_ptr<Server> Create(std::shared_ptr<Loop> iLoop);
  std::shared_ptr<Server> getInstance();
  std::shared_ptr<Loop> getLoop() { return _loop; }

  /**
   * Add error callback, `errorCb`.
   *
   * @param errorCb error callback
   */
  void onError(std::function<void(const native::Error &)> errorCb);
  /// Called by close(), before the connections close: e.g. to cancel requests of the handlers, so that the loop ends
  void onClose(std::function<void()> iCallback) { _closeCbs.push_back(std::move(iCallback)); }

  /**
   * Send an error to Server
   * @param error error data
   */
  void error(const native::Error &error);

  /**
   * Add create connection callback.
   *
   * if callback refuze to create connection, then a default connection will be created.
   *
   * @param createConnectionCb create connection callback
   */
  void onCreateConnection(std::function<std::shared_ptr<ServerConnection>(std::shared_ptr<Server>)> createConnectionCb);

  /**
   * Create connection method. This method usually is called when a new connection is created.
   *
   * @return new connection
   */
  std::shared_ptr<ServerConnection> createConnection();

  /**
   * Set the idle timeout.
   * Idle timeout is the time between the connection is created and the request is received for the first request,
   * or the time between a sent response and the next received request.
   * The new timeout will take efect only for new connections.
   *
   * If the timeout is reached, the connection is closed.
   *
   * @param seconds timeout in seconds. Default value is 30 seconds
   */
  void setIdleConnectionTimeout(const uint64_t &seconds = 30) {
    NNATIVE_ASSERT(seconds > 0);
    _idleConnectionTimeoutSeconds = seconds;
  }

  const uint64_t &getIdleConnectionTimeoutSeconds() const { return _idleConnectionTimeoutSeconds; }

  /**
   * Set response timeout in seconds.
   * If the timeout is reached, the connection is closed.
   * @param seconds timeout value in seconds. Default value is 60 seconds
   */
  void setResponseTimeout(const uint64_t &seconds = 60) {
    NNATIVE_ASSERT(seconds > 0);
    _responseTimeoutSeconds = seconds;
  }
  const uint64_t &getResponseTimeoutSeconds() const { return _responseTimeoutSeconds; }

  /** Set the maximum size of the request body. A bigger request is refused with the status 413.
   * @param bytes Default value is 64 MiB
   */
  void setMaxBodySize(const size_t bytes) { _maxBodySize = bytes; }
  size_t getMaxBodySize() const { return _maxBodySize; }

  /// Value of the header Alt-Svc, empty if HTTP/3 is not used
  const std::string &getAltSvc() const { return _altSvc; }

  // Used by connections
  std::shared_ptr<net::Socket> takePendingSocket();
  void addSession(std::shared_ptr<ServerSession> iSession) { _sessions.insert(iSession); }
  void removeSession(std::shared_ptr<ServerSession> iSession) { _sessions.erase(iSession); }
  /// A request handler failed, the client gets only the status 500
  void handlerError(const FutureError &error);

private:
  /** Listen on a port
   * @param ioPort     used if the port is shared with other loops
   * @param iGiveAway  receives each new connection, it returns true if other server takes it
   */
  std::shared_ptr<net::Tcp> listenTcp(const std::string &ip,
                                      int port,
                                      std::shared_ptr<tls::Context> iContext,
                                      net::SharedPort *ioPort = nullptr,
                                      std::function<bool(std::shared_ptr<net::Tcp>)> iGiveAway = {});
  void addClient(std::shared_ptr<net::Tcp> iClient, std::shared_ptr<tls::Context> iContext);
  void closeListener(std::shared_ptr<net::Tcp> iSocket);
  void setAltSvc(const int iPort);

protected:
  std::shared_ptr<Loop> _loop;
  std::list<std::shared_ptr<native::net::Tcp>> _sockets;
  std::shared_ptr<native::net::Socket> _pendingSocket;
  std::set<std::shared_ptr<ServerSession>> _sessions;
  std::string _altSvc;
  size_t _maxBodySize;
  std::shared_ptr<Server> _instance;
  std::function<void(const native::Error &)> _errorCb;
  std::vector<std::function<void()>> _closeCbs;
  std::list<std::shared_ptr<ServerConnection>> _connections;
  std::function<std::shared_ptr<ServerConnection>(std::shared_ptr<Server>)> _createConnectionCb;
  uint64_t _idleConnectionTimeoutSeconds;
  uint64_t _responseTimeoutSeconds;
  std::unique_ptr<ConnectionTimeouts> _timeouts;
};

} // namespace http
} // namespace native

#endif /* __NATIVE_HTTP_SERVER_HPP__ */
