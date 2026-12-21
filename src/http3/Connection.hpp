#ifndef __NATIVE_SRC_HTTP3_CONNECTION_HPP__
#define __NATIVE_SRC_HTTP3_CONNECTION_HPP__

#include "../http/StreamExchange.hpp"
#include "Endpoint.hpp"
#include "native/Timer.hpp"

#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>

#include <map>
#include <optional>
#include <set>

namespace native {
namespace http3 {

/** HTTP/3 session over one QUIC connection, for server and client.
 * The endpoint owns it until it is closed.
 */
class Connection : public http::StreamSession, public std::enable_shared_from_this<Connection> {
public:
  /** Accept a client
   * @param iOriginalDcid connection id before Retry, nullptr if there was no Retry
   */
  static std::shared_ptr<Connection> CreateServer(std::shared_ptr<Endpoint> iEndpoint,
                                                  const ngtcp2_pkt_hd &iHeader,
                                                  const ngtcp2_cid *iOriginalDcid,
                                                  const sockaddr *iRemote);
  static std::shared_ptr<Connection>
  CreateClient(std::shared_ptr<Endpoint> iEndpoint, const sockaddr *iRemote, const std::string &iHost);
  ~Connection() override;

  void onPacket(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom);
  std::shared_ptr<http::StreamExchange> request(const http::StreamRequest &iRequest);
  /// Client side: the handshake is done
  Future<void> ready() { return _ready->getFuture(); }
  bool isOpen() const;
  void setRef(const bool iRef);
  void onSocketError(const Error &iError);
  /// Send pending data
  void flush();
  void close();

  // StreamSession
  void submitResponse(http::StreamExchange &iExchange, const http::HeaderList &iHeaders, const bool iHasBody) override;
  void resume(http::StreamExchange &iExchange) override;
  void resetStream(http::StreamExchange &iExchange) override;
  std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const override;

private:
  struct Callbacks;
  friend struct Callbacks;
  struct PendingRequest {
    http::HeaderList headers;
    std::shared_ptr<http::StreamExchange> exchange;
  };

  Connection(std::shared_ptr<Endpoint> iEndpoint, const sockaddr *iRemote, const bool iIsServer);
  void initTls(const std::string *iHost);
  void initSettings(ngtcp2_settings &oSettings, ngtcp2_transport_params &oParams);
  void registerCid(const ngtcp2_cid &iCid);
  int setupHttp();
  void submitPending();
  void updateKeepAlive();
  void fail(const int iError);
  void shutdown(const FutureError &iError, const bool iNotifyPeer);
  void restartTimer();

  std::shared_ptr<Endpoint> _endpoint;
  std::shared_ptr<http::Server> _server;
  sockaddr_storage _remote;
  ngtcp2_path_storage _path;
  ngtcp2_conn *_conn;
  nghttp3_conn *_http;
  SSL *_ssl;
  mutable bool _peerRead = false; // _peer is known
  mutable std::shared_ptr<const tls::PeerCertificate> _peer;
  ngtcp2_crypto_ossl_ctx *_crypto;
  ngtcp2_crypto_conn_ref _connRef;
  ngtcp2_ccerr _lastError;
  std::shared_ptr<Timer> _timer;
  std::set<std::string> _cids;
  std::map<int64_t, std::shared_ptr<http::StreamExchange>> _streams;
  std::vector<PendingRequest> _pending;
  bool _handshakeDone;
  std::optional<Promise<void>> _ready;
  std::vector<std::weak_ptr<http::StreamExchange>> _newStreams;
  bool _busy; // the libraries don't allow to send from their callbacks
  bool _goaway = false;
  bool _closed;
};

} /* namespace http3 */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP3_CONNECTION_HPP__ */
