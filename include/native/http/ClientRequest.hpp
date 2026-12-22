#ifndef __NATIVE_HTTP_CLIENTREQUEST_HPP__
#define __NATIVE_HTTP_CLIENTREQUEST_HPP__

#include "../Timer.hpp"
#include "../net/Socket.hpp"
#include "../net/dns.hpp"
#include "Agent.hpp"
#include "OutgoingMessage.hpp"

#include <memory>
#include <string>

namespace native {

namespace http {

class ClientResponse;
class ClientTransport;
class StreamExchange;
struct CancelToken;

enum class HttpVersion {
  Auto,  ///< https: HTTP/2 or HTTP/1.1, selected by the server. http: HTTP/1.1
  Http1, ///< HTTP/1.1
  Http2, ///< HTTP/2, without TLS the server must support it without negotiation
  Http3  ///< HTTP/3 over QUIC, only for https
};

class ClientRequest : public OutgoingMessage {
protected:
  ClientRequest(std::shared_ptr<Loop> iLoop,
                const std::string &method,
                const std::string &schema,
                const std::string &host,
                const int port,
                const std::string &path);

  void setHeaderFirstLine(std::string &ioMessageRaw) const override;
  Future<void> sendData(const std::string &data) override;

public:
  ClientRequest() = delete;
  virtual ~ClientRequest();
  static std::shared_ptr<ClientRequest>
  Create(std::shared_ptr<Loop> iLoop, const std::string &method, const std::string &uri);
  static std::shared_ptr<ClientRequest> Create(std::shared_ptr<Loop> iLoop,
                                               const std::string &method,
                                               const std::string &host,
                                               const int &port,
                                               const std::string &path);

  std::shared_ptr<ClientRequest> getInstance() {
    return std::static_pointer_cast<ClientRequest>(OutgoingMessage::getInstance());
  }

  void setHttpVersion(const HttpVersion iVersion) { _version = iVersion; }
  /// Trust the certificates from a PEM file instead of the system ones
  void setCaFile(const std::string &iCaFile) { _caFile = iCaFile; }
  /// The certificate of the client (PEM files), for a server that asks for one (mutual TLS)
  void setCertificate(const std::string &iCertFile, const std::string &iKeyFile) {
    _certFile = iCertFile;
    _keyFile = iKeyFile;
  }
  /// Disable only for tests: the server identity is not checked
  void setVerifyPeer(const bool iVerify) { _verifyPeer = iVerify; }
  /// Time limit for the whole request, default is 60 seconds
  void setTimeout(const uint64_t iSeconds) { _timeoutSeconds = iSeconds; }

  /** Send the request, it can be called only once.
   * The Future is resolved when the whole response is received.
   */
  Future<std::shared_ptr<ClientResponse>> end(const std::string &data = "");
  /// Stop the request: the Future of end() is rejected with UV_ECANCELED, and the connection closed
  void abort();

  /// Reuse the connections of the agent. Without it there is one connection for each request
  void setAgent(std::shared_ptr<Agent> iAgent) { _agent = iAgent; }

private:
  static Future<std::shared_ptr<ClientResponse>>
  Run(std::shared_ptr<Loop> iLoop, std::shared_ptr<ClientRequest> iRequest, std::string iBody);
  Future<std::shared_ptr<ClientResponse>> send(std::shared_ptr<ClientTransport> iTransport, const std::string &iBody);
  Future<std::shared_ptr<ClientResponse>> sendHttp1(std::shared_ptr<ClientTransport> iTransport, const std::string &iBody);
  Future<std::shared_ptr<ClientResponse>> sendStream(std::shared_ptr<ClientTransport> iTransport, const std::string &iBody);
  /// It is safe to send it again if the connection was closed
  bool canRepeat() const;
  std::string getAuthority() const;

  std::string _method;
  std::string _schema;
  std::string _host;
  int _port;
  std::string _path;
  HttpVersion _version;
  std::string _caFile;
  std::string _certFile;
  std::string _keyFile;
  bool _verifyPeer;
  uint64_t _timeoutSeconds;

  std::shared_ptr<Loop> _loop;
  std::shared_ptr<Agent> _agent;
  std::shared_ptr<net::Socket> _socket;
  std::shared_ptr<StreamExchange> _stream;
  std::shared_ptr<ClientResponse> _response;
  std::shared_ptr<CancelToken> _token;
  bool _started;
  bool _received; // a part of the response
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_CLIENTREQUEST_HPP__ */
