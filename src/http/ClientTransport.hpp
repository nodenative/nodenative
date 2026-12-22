#ifndef __NATIVE_SRC_HTTP_CLIENTTRANSPORT_HPP__
#define __NATIVE_SRC_HTTP_CLIENTTRANSPORT_HPP__

#include "StreamExchange.hpp"
#include "native/http/ClientRequest.hpp"
#include "native/net/Socket.hpp"
#include "native/tls.hpp"

namespace native {

namespace http2 {
class Session;
}
namespace http3 {
class Client;
}

namespace http {

/// Stops an operation that waits for network
struct CancelToken {
  bool cancelled = false;
  bool aborted = false; // by the caller, not by the timeout
  std::function<void()> abort;

  void cancel() {
    cancelled = true;
    if (std::function<void()> callback = std::move(abort)) {
      abort = nullptr;
      callback();
    }
  }
};

/// Everything that makes two connections different
struct ConnectOptions {
  std::string host;
  int port;
  bool secure;
  HttpVersion version;
  bool verifyPeer;
  std::string caFile;
  std::string certFile; // of the client, for a server that asks for it
  std::string keyFile;

  std::string getKey() const;
  std::shared_ptr<tls::Context> createContext() const;
};

/** Connection of a client, ready to send requests.
 * It stays open until close() is called or the peer closes it.
 */
class ClientTransport : public std::enable_shared_from_this<ClientTransport> {
public:
  /// @param iContext not used without TLS
  static Future<std::shared_ptr<ClientTransport>> Open(std::shared_ptr<Loop> iLoop,
                                                       ConnectOptions iOptions,
                                                       std::shared_ptr<tls::Context> iContext,
                                                       std::shared_ptr<CancelToken> iToken);

  /// Many simultaneous requests are possible: HTTP/2 and HTTP/3
  bool isMultiplexed() const { return !_socket; }
  /// A new request can be sent
  bool isOpen() const;
  void close();
  /// Keep the loop running
  void setRef(const bool iRef);

  /// Only if it is multiplexed
  std::shared_ptr<StreamExchange> request(const StreamRequest &iRequest);

  /// Only for HTTP/1.1, close the connection if something is received when there is no request
  void waitForRequest();
  const std::shared_ptr<net::Socket> &getSocket() const { return _socket; }

  // State for the owner
  bool reusable = true;  // false: no new requests, HTTP/1.1 connection that isn't in a clean state
  size_t active = 0;     // number of requests
  uint64_t idleEnd = 0;  // loop time when it should be closed if it is not used
  uint64_t idleLimit = UINT64_MAX; // milliseconds, requested by server
  std::string key;

private:
  static Future<std::shared_ptr<net::Tcp>> OpenTcp(std::shared_ptr<Loop> iLoop,
                                                   std::vector<net::Address> iAddresses,
                                                   int iPort,
                                                   std::shared_ptr<CancelToken> iToken);

  bool _closed = false;
  std::shared_ptr<net::Socket> _socket;
  std::shared_ptr<http2::Session> _http2;
  std::shared_ptr<http3::Client> _http3;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP_CLIENTTRANSPORT_HPP__ */
