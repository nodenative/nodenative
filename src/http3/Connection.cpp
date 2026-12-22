#include "Connection.hpp"
#include "../tls/utils.hpp"

#include <openssl/rand.h>
#include <openssl/ssl.h>

#include <cstring>

namespace native {
namespace http3 {

namespace {

const uint64_t MaxStreams = 100;
const uint64_t StreamWindow = 1024 * 1024;
const uint64_t ConnectionWindow = 4 * 1024 * 1024;
const size_t MaxPacketSize = 1452;
const ngtcp2_duration IdleTimeout = 30 * NGTCP2_SECONDS; // only for client

ngtcp2_addr toAddr(const sockaddr_storage &iAddress) {
  ngtcp2_addr result;
  result.addr = reinterpret_cast<ngtcp2_sockaddr *>(const_cast<sockaddr_storage *>(&iAddress));
  result.addrlen = iAddress.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
  return result;
}

std::string toString(const ngtcp2_cid &iCid) {
  return std::string(reinterpret_cast<const char *>(iCid.data), iCid.datalen);
}

std::string toString(nghttp3_rcbuf *iBuf) {
  const nghttp3_vec buf = nghttp3_rcbuf_get_buf(iBuf);
  return std::string(reinterpret_cast<const char *>(buf.base), buf.len);
}

ngtcp2_cid createCid(const Endpoint &iEndpoint) {
  ngtcp2_cid cid;
  cid.datalen = CidSize;
  if (!iEndpoint.createCid(cid.data, CidSize)) {
    throw Exception("RAND_bytes failed");
  }
  return cid;
}

std::vector<nghttp3_nv> toNv(const http::HeaderList &iHeaders) {
  std::vector<nghttp3_nv> result;
  result.reserve(iHeaders.size());
  for (const auto &header : iHeaders) {
    nghttp3_nv nv = {};
    nv.name = reinterpret_cast<uint8_t *>(const_cast<char *>(header.first.data()));
    nv.namelen = header.first.size();
    nv.value = reinterpret_cast<uint8_t *>(const_cast<char *>(header.second.data()));
    nv.valuelen = header.second.size();
    nv.flags = NGHTTP3_NV_FLAG_NONE;
    result.push_back(nv);
  }
  return result;
}

} /* namespace */

struct Connection::Callbacks {
  static Connection &self(void *iData) { return *static_cast<Connection *>(iData); }

  static std::shared_ptr<http::StreamExchange> find(void *iData, const int64_t iId) {
    auto it = self(iData)._streams.find(iId);
    return it == self(iData)._streams.end() ? nullptr : it->second;
  }

  // ---- QUIC

  static void random(uint8_t *dest, size_t size, const ngtcp2_rand_ctx *) { RAND_bytes(dest, static_cast<int>(size)); }

  static int newConnectionId(ngtcp2_conn *, ngtcp2_cid *cid, ngtcp2_stateless_reset_token *token, size_t size, void *data) {
    Connection &connection = self(data);
    cid->datalen = size;
    const auto &secret = connection._endpoint->getSecret();
    if (!connection._endpoint->createCid(cid->data, size) ||
        ngtcp2_crypto_generate_stateless_reset_token(token->data, secret.data(), secret.size(), cid) != 0) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    connection.registerCid(*cid);
    return 0;
  }

  static int removeConnectionId(ngtcp2_conn *, const ngtcp2_cid *cid, void *data) {
    self(data)._cids.erase(toString(*cid));
    self(data)._endpoint->removeCid(toString(*cid));
    return 0;
  }

  static int receivedKey(ngtcp2_conn *, ngtcp2_encryption_level level, void *data) {
    return level == NGTCP2_ENCRYPTION_LEVEL_1RTT && self(data).setupHttp() != 0 ? NGTCP2_ERR_CALLBACK_FAILURE : 0;
  }

  static int handshakeCompleted(ngtcp2_conn *, void *data) {
    self(data)._handshakeDone = true;
    self(data).submitPending();
    self(data)._ready->resolve();
    return 0;
  }

  static int streamData(ngtcp2_conn *conn,
                        uint32_t flags,
                        int64_t id,
                        uint64_t,
                        const uint8_t *buf,
                        size_t size,
                        void *data,
                        void *) {
    Connection &connection = self(data);
    if (connection._http == nullptr) {
      return 0;
    }
    const nghttp3_ssize consumed = nghttp3_conn_read_stream2(connection._http, id, buf, size,
                                                             (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0, uv_hrtime());
    if (consumed < 0) {
      ngtcp2_ccerr_set_application_error(
          &connection._lastError, nghttp3_err_infer_quic_app_error_code(static_cast<int>(consumed)), nullptr, 0);
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    ngtcp2_conn_extend_max_stream_offset(conn, id, static_cast<uint64_t>(consumed));
    ngtcp2_conn_extend_max_offset(conn, static_cast<uint64_t>(consumed));
    return 0;
  }

  static int acknowledged(ngtcp2_conn *, int64_t id, uint64_t, uint64_t size, void *data, void *) {
    Connection &connection = self(data);
    if (connection._http != nullptr && nghttp3_conn_add_ack_offset(connection._http, id, size) != 0) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
  }

  static int streamClose(ngtcp2_conn *conn, uint32_t flags, int64_t id, uint64_t code, void *data, void *) {
    Connection &connection = self(data);
    if (!(flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET)) {
      code = NGHTTP3_H3_NO_ERROR;
    }
    if (connection._http != nullptr) {
      const int result = nghttp3_conn_close_stream(connection._http, id, code);
      if (result != 0 && result != NGHTTP3_ERR_STREAM_NOT_FOUND) {
        ngtcp2_ccerr_set_application_error(&connection._lastError, nghttp3_err_infer_quic_app_error_code(result),
                                           nullptr, 0);
        return NGTCP2_ERR_CALLBACK_FAILURE;
      }
    }
    if (connection._server && ngtcp2_is_bidi_stream(id)) {
      ngtcp2_conn_extend_max_streams_bidi(conn, 1);
    }
    auto it = connection._streams.find(id);
    if (it != connection._streams.end()) {
      std::shared_ptr<http::StreamExchange> stream = it->second;
      connection._streams.erase(it);
      if (code == NGHTTP3_H3_REQUEST_REJECTED) {
        stream->setRefused();
      }
      if (code == NGHTTP3_H3_NO_ERROR) {
        // Every stream ends so, a constant error avoids building the text each time
        static const FutureError Closed("HTTP/3 stream closed, code " + std::to_string(code));
        stream->onClosed(Closed);
      } else {
        stream->onClosed(FutureError("HTTP/3 stream closed, code " + std::to_string(code)));
      }
      if (connection._streams.empty()) {
        connection.updateKeepAlive();
      }
    }
    return 0;
  }

  static int streamReset(ngtcp2_conn *, int64_t id, uint64_t, uint64_t, void *data, void *) {
    Connection &connection = self(data);
    return connection._http != nullptr && nghttp3_conn_shutdown_stream_read(connection._http, id) != 0
               ? NGTCP2_ERR_CALLBACK_FAILURE
               : 0;
  }

  static int streamStopSending(ngtcp2_conn *, int64_t id, uint64_t, void *data, void *) {
    return streamReset(nullptr, id, 0, 0, data, nullptr);
  }

  static int extendStreamData(ngtcp2_conn *, int64_t id, uint64_t, void *data, void *) {
    Connection &connection = self(data);
    return connection._http != nullptr && nghttp3_conn_unblock_stream(connection._http, id) != 0
               ? NGTCP2_ERR_CALLBACK_FAILURE
               : 0;
  }

  static int extendLocalStreams(ngtcp2_conn *, uint64_t, void *data) {
    self(data).submitPending();
    return 0;
  }

  // ---- HTTP/3

  static void consume(void *data, const int64_t id, const size_t size) {
    ngtcp2_conn_extend_max_stream_offset(self(data)._conn, id, size);
    ngtcp2_conn_extend_max_offset(self(data)._conn, size);
  }

  static int deferredConsume(nghttp3_conn *, int64_t id, size_t size, void *data, void *) {
    consume(data, id, size);
    return 0;
  }

  static int beginHeaders(nghttp3_conn *, int64_t id, void *data, void *) {
    Connection &connection = self(data);
    if (connection._server && !connection._closed && connection._streams.find(id) == connection._streams.end()) {
      connection._streams[id] = http::StreamExchange::CreateServer(
          connection._server, std::weak_ptr<Connection>(connection.shared_from_this()), id, 3);
      connection._newStreams.push_back(connection._streams[id]);
    }
    return 0;
  }

  static int header(nghttp3_conn *, int64_t id, int32_t, nghttp3_rcbuf *name, nghttp3_rcbuf *value, uint8_t, void *data, void *) {
    if (std::shared_ptr<http::StreamExchange> stream = find(data, id)) {
      stream->onHeader(toString(name), toString(value));
    }
    return 0;
  }

  static int endHeaders(nghttp3_conn *, int64_t id, int, void *data, void *) {
    if (std::shared_ptr<http::StreamExchange> stream = find(data, id)) {
      stream->onHeadersComplete();
    }
    return 0;
  }

  static int body(nghttp3_conn *, int64_t id, const uint8_t *buf, size_t size, void *data, void *) {
    consume(data, id, size);
    if (std::shared_ptr<http::StreamExchange> stream = find(data, id)) {
      stream->onBody(reinterpret_cast<const char *>(buf), size);
    }
    return 0;
  }

  static int endStream(nghttp3_conn *, int64_t id, void *data, void *) {
    if (std::shared_ptr<http::StreamExchange> stream = find(data, id)) {
      stream->onComplete();
    }
    return 0;
  }

  static int bodyAcknowledged(nghttp3_conn *, int64_t id, uint64_t size, void *data, void *) {
    if (std::shared_ptr<http::StreamExchange> stream = find(data, id)) {
      stream->acknowledge(size);
    }
    return 0;
  }

  static int stopSending(nghttp3_conn *, int64_t id, uint64_t code, void *data, void *) {
    ngtcp2_conn_shutdown_stream_read(self(data)._conn, 0, id, code);
    return 0;
  }

  static int resetStream(nghttp3_conn *, int64_t id, uint64_t code, void *data, void *) {
    ngtcp2_conn_shutdown_stream_write(self(data)._conn, 0, id, code);
    return 0;
  }

  static int goaway(nghttp3_conn *, int64_t, void *data) {
    self(data)._goaway = true;
    return 0;
  }

  static nghttp3_ssize
  readBody(nghttp3_conn *, int64_t id, nghttp3_vec *vec, size_t, uint32_t *flags, void *data, void *) {
    std::shared_ptr<http::StreamExchange> stream = find(data, id);
    if (!stream) {
      return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    nghttp3_ssize count = 0;
    if (stream->hasData()) {
      const std::string &out = stream->retain();
      vec[0].base = reinterpret_cast<uint8_t *>(const_cast<char *>(out.data()));
      vec[0].len = out.size();
      count = 1;
    } else if (!stream->isLast()) {
      return NGHTTP3_ERR_WOULDBLOCK;
    }
    if (stream->isLast()) {
      *flags |= NGHTTP3_DATA_FLAG_EOF;
    }
    return count;
  }

  static ngtcp2_callbacks quic(const bool iIsServer) {
    ngtcp2_callbacks callbacks = {};
    if (iIsServer) {
      callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
      callbacks.recv_tx_key = receivedKey;
    } else {
      callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
      callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
      callbacks.recv_rx_key = receivedKey;
      callbacks.handshake_completed = handshakeCompleted;
      callbacks.extend_max_local_streams_bidi = extendLocalStreams;
    }
    callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    callbacks.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
    callbacks.rand = random;
    callbacks.get_new_connection_id2 = newConnectionId;
    callbacks.remove_connection_id = removeConnectionId;
    callbacks.recv_stream_data = streamData;
    callbacks.acked_stream_data_offset = acknowledged;
    callbacks.stream_close = streamClose;
    callbacks.stream_reset = streamReset;
    callbacks.stream_stop_sending = streamStopSending;
    callbacks.extend_max_stream_data = extendStreamData;
    return callbacks;
  }
};

Connection::Connection(std::shared_ptr<Endpoint> iEndpoint, const sockaddr *iRemote, const bool iIsServer)
    : _endpoint(iEndpoint), _server(iIsServer ? iEndpoint->getServer() : nullptr), _remote(), _conn(nullptr),
      _http(nullptr), _ssl(nullptr), _crypto(nullptr), _handshakeDone(false), _busy(false), _closed(false) {
  std::memcpy(&_remote, iRemote, iRemote->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in));
  const ngtcp2_addr local = toAddr(_endpoint->getLocalAddress());
  const ngtcp2_addr remote = toAddr(_remote);
  ngtcp2_path_storage_init(&_path, local.addr, local.addrlen, remote.addr, remote.addrlen, nullptr);
  ngtcp2_ccerr_default(&_lastError);
  _connRef.user_data = this;
  _connRef.get_conn = [](ngtcp2_crypto_conn_ref *ref) { return static_cast<Connection *>(ref->user_data)->_conn; };
}

Connection::~Connection() {
  if (_timer) {
    _timer->close();
  }
  if (_ssl != nullptr) {
    // Freeing the TLS state must not call back into the connection
    SSL_set_app_data(_ssl, nullptr);
  }
  nghttp3_conn_del(_http);
  ngtcp2_conn_del(_conn);
  ngtcp2_crypto_ossl_ctx_del(_crypto);
  SSL_free(_ssl);
}

void Connection::initTls(const std::string *iHost) {
  _ssl = SSL_new(_endpoint->getContext()->get());
  if (_ssl == nullptr || ngtcp2_crypto_ossl_ctx_new(&_crypto, _ssl) != 0) {
    throw Exception(tls::lastError("QUIC TLS"));
  }
  SSL_set_min_proto_version(_ssl, TLS1_3_VERSION);
  SSL_set_app_data(_ssl, &_connRef);
  if (iHost == nullptr) {
    SSL_set_accept_state(_ssl);
  } else {
    SSL_set_connect_state(_ssl);
    tls::setPeerName(_ssl, *iHost);
  }
  if ((iHost == nullptr ? ngtcp2_crypto_ossl_configure_server_session(_ssl)
                        : ngtcp2_crypto_ossl_configure_client_session(_ssl)) != 0) {
    throw Exception(tls::lastError("QUIC TLS"));
  }
  ngtcp2_conn_set_tls_native_handle(_conn, _crypto);
}

void Connection::initSettings(ngtcp2_settings &oSettings, ngtcp2_transport_params &oParams) {
  ngtcp2_settings_default(&oSettings);
  oSettings.initial_ts = uv_hrtime();
  oSettings.handshake_timeout = 10 * NGTCP2_SECONDS;

  ngtcp2_transport_params_default(&oParams);
  oParams.initial_max_stream_data_bidi_local = StreamWindow;
  oParams.initial_max_stream_data_bidi_remote = StreamWindow;
  oParams.initial_max_stream_data_uni = StreamWindow;
  oParams.initial_max_data = ConnectionWindow;
  oParams.initial_max_streams_bidi = _server ? MaxStreams : 0;
  oParams.initial_max_streams_uni = 3; // control stream and 2 for QPACK
  oParams.max_idle_timeout = _server ? _server->getIdleConnectionTimeoutSeconds() * NGTCP2_SECONDS : IdleTimeout;
}

std::shared_ptr<Connection> Connection::CreateServer(std::shared_ptr<Endpoint> iEndpoint,
                                                     const ngtcp2_pkt_hd &iHeader,
                                                     const ngtcp2_cid *iOriginalDcid,
                                                     const sockaddr *iRemote) {
  std::shared_ptr<Connection> instance(new Connection(iEndpoint, iRemote, true));
  ngtcp2_settings settings;
  ngtcp2_transport_params params;
  instance->initSettings(settings, params);
  const ngtcp2_cid scid = createCid(*iEndpoint);
  params.original_dcid_present = 1;
  if (iOriginalDcid != nullptr) {
    settings.token = iHeader.token;
    settings.tokenlen = iHeader.tokenlen;
    settings.token_type = NGTCP2_TOKEN_TYPE_RETRY;
    params.original_dcid = *iOriginalDcid;
    params.retry_scid = iHeader.dcid;
    params.retry_scid_present = 1;
  } else {
    params.original_dcid = iHeader.dcid;
  }
  const auto &secret = iEndpoint->getSecret();
  params.stateless_reset_token_present =
      ngtcp2_crypto_generate_stateless_reset_token(params.stateless_reset_token, secret.data(), secret.size(), &scid) == 0;

  const ngtcp2_callbacks callbacks = Callbacks::quic(true);
  const int result = ngtcp2_conn_server_new(&instance->_conn, &iHeader.scid, &scid, &instance->_path.path,
                                            iHeader.version, &callbacks, &settings, &params, nullptr, instance.get());
  if (result != 0) {
    throw Exception(std::string("QUIC connection: ") + ngtcp2_strerror(result));
  }
  instance->initTls(nullptr);
  iEndpoint->addConnection(instance);
  instance->registerCid(iHeader.dcid); // used by the client until it receives the new one
  instance->registerCid(scid);
  return instance;
}

std::shared_ptr<Connection>
Connection::CreateClient(std::shared_ptr<Endpoint> iEndpoint, const sockaddr *iRemote, const std::string &iHost) {
  std::shared_ptr<Connection> instance(new Connection(iEndpoint, iRemote, false));
  instance->_ready.emplace(iEndpoint->getLoop());
  ngtcp2_settings settings;
  ngtcp2_transport_params params;
  instance->initSettings(settings, params);
  const ngtcp2_cid dcid = createCid(*iEndpoint);
  const ngtcp2_cid scid = createCid(*iEndpoint);
  const ngtcp2_callbacks callbacks = Callbacks::quic(false);
  const int result =
      ngtcp2_conn_client_new(&instance->_conn, &dcid, &scid, &instance->_path.path, NGTCP2_PROTO_VER_V1, &callbacks,
                             &settings, &params, nullptr, instance.get());
  if (result != 0) {
    throw Exception(std::string("QUIC connection: ") + ngtcp2_strerror(result));
  }
  instance->initTls(&iHost);
  iEndpoint->addConnection(instance);
  instance->registerCid(scid);
  instance->flush();
  return instance;
}

void Connection::registerCid(const ngtcp2_cid &iCid) {
  _cids.insert(toString(iCid));
  _endpoint->addCid(toString(iCid), shared_from_this());
}

int Connection::setupHttp() {
  if (_http != nullptr) {
    return 0;
  }
  nghttp3_callbacks callbacks = {};
  callbacks.acked_stream_data = Callbacks::bodyAcknowledged;
  callbacks.recv_data = Callbacks::body;
  callbacks.deferred_consume = Callbacks::deferredConsume;
  callbacks.begin_headers = Callbacks::beginHeaders;
  callbacks.recv_header = Callbacks::header;
  callbacks.end_headers = Callbacks::endHeaders;
  callbacks.end_stream = Callbacks::endStream;
  callbacks.stop_sending = Callbacks::stopSending;
  callbacks.reset_stream = Callbacks::resetStream;
  callbacks.shutdown = Callbacks::goaway;
  nghttp3_settings settings;
  nghttp3_settings_default(&settings);
  settings.qpack_max_dtable_capacity = 4096;
  settings.qpack_blocked_streams = MaxStreams;
  settings.enable_connect_protocol = _server ? 1 : 0; // WebSocket, RFC 9220

  int64_t control, encoder, decoder;
  if ((_server ? nghttp3_conn_server_new(&_http, &callbacks, &settings, nullptr, this)
               : nghttp3_conn_client_new(&_http, &callbacks, &settings, nullptr, this)) != 0 ||
      ngtcp2_conn_open_uni_stream(_conn, &control, nullptr) != 0 ||
      ngtcp2_conn_open_uni_stream(_conn, &encoder, nullptr) != 0 ||
      ngtcp2_conn_open_uni_stream(_conn, &decoder, nullptr) != 0 ||
      nghttp3_conn_bind_control_stream(_http, control) != 0 ||
      nghttp3_conn_bind_qpack_streams(_http, encoder, decoder) != 0) {
    return -1;
  }
  if (_server) {
    nghttp3_conn_set_max_client_streams_bidi(_http, MaxStreams);
  }
  return 0;
}

bool Connection::isOpen() const { return !_closed && !_goaway; }

void Connection::setRef(const bool iRef) {
  if (_timer) {
    iRef ? _timer->ref() : _timer->unref();
  }
}

std::shared_ptr<http::StreamExchange> Connection::request(const http::StreamRequest &iRequest) {
  std::shared_ptr<http::StreamExchange> exchange = http::StreamExchange::CreateClient(
      _endpoint->getLoop(), std::weak_ptr<Connection>(shared_from_this()), iRequest, 3);
  if (_closed) {
    exchange->onClosed(FutureError(UV_ECANCELED, "HTTP/3 connection"));
  } else {
    _pending.push_back({iRequest.headers, exchange});
    submitPending();
    flush();
  }
  return exchange;
}

void Connection::submitPending() {
  if (!_handshakeDone || _http == nullptr) {
    return;
  }
  size_t submitted = 0;
  for (; submitted < _pending.size(); ++submitted) {
    PendingRequest &pending = _pending[submitted];
    int64_t id;
    if (ngtcp2_conn_open_bidi_stream(_conn, &id, nullptr) != 0) {
      break; // the limit of the streams is reached
    }
    const std::vector<nghttp3_nv> headers = toNv(pending.headers);
    nghttp3_data_reader reader = {Callbacks::readBody};
    pending.exchange->setId(id);
    _streams[id] = pending.exchange;
    if (nghttp3_conn_submit_request(_http, id, headers.data(), headers.size(),
                                    pending.exchange->hasData() || !pending.exchange->isLast() ? &reader : nullptr,
                                    nullptr) != 0) {
      _streams.erase(id);
      pending.exchange->onClosed(FutureError("Cannot send the HTTP/3 request"));
    }
  }
  _pending.erase(_pending.begin(), _pending.begin() + static_cast<std::ptrdiff_t>(submitted));
  updateKeepAlive();
}

void Connection::updateKeepAlive() {
  if (_server || !_handshakeDone) {
    return;
  }
  // A slow response must not be lost because of the QUIC idle timeout
  ngtcp2_duration timeout = IdleTimeout;
  const ngtcp2_transport_params *remote = ngtcp2_conn_get_remote_transport_params2(_conn);
  if (remote != nullptr && remote->max_idle_timeout > 0) {
    timeout = std::min(timeout, remote->max_idle_timeout);
  }
  ngtcp2_conn_set_keep_alive_timeout(_conn, _streams.empty() ? UINT64_MAX : timeout / 3);
}

void Connection::onPacket(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom) {
  if (_closed) {
    return;
  }
  std::shared_ptr<Connection> instance = shared_from_this();
  sockaddr_storage from = {};
  std::memcpy(&from, iFrom, iFrom->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in));
  const ngtcp2_path path = {toAddr(_endpoint->getLocalAddress()), toAddr(from), nullptr};
  const ngtcp2_pkt_info info = {};

  _busy = true;
  const int result = ngtcp2_conn_read_pkt(_conn, &path, &info, iData, iSize, uv_hrtime());
  _busy = false;
  for (const std::weak_ptr<http::StreamExchange> &streamWeak : _newStreams) {
    if (std::shared_ptr<http::StreamExchange> stream = streamWeak.lock()) {
      stream->startTimeout();
    }
  }
  _newStreams.clear();
  if (result != 0) {
    fail(result);
    return;
  }
  flush();
}

void Connection::flush() {
  if (_busy || _closed) {
    return;
  }

  std::shared_ptr<Connection> instance = shared_from_this();
  const ngtcp2_tstamp now = uv_hrtime();
  uint8_t out[MaxPacketSize];
  _busy = true;
  int error = 0;
  while (true) {
    int64_t id = -1;
    int fin = 0;
    nghttp3_vec data[16];
    nghttp3_ssize count = 0;
    if (_http != nullptr && ngtcp2_conn_get_max_data_left2(_conn) > 0) {
      count = nghttp3_conn_writev_stream(_http, &id, &fin, data, 16);
      if (count < 0) {
        ngtcp2_ccerr_set_application_error(
            &_lastError, nghttp3_err_infer_quic_app_error_code(static_cast<int>(count)), nullptr, 0);
        error = NGTCP2_ERR_CALLBACK_FAILURE;
        break;
      }
    }

    ngtcp2_path_storage path;
    ngtcp2_path_storage_zero(&path);
    ngtcp2_pkt_info info;
    ngtcp2_ssize written = -1;
    const uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE | (fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0);
    const ngtcp2_ssize size =
        ngtcp2_conn_writev_stream(_conn, &path.path, &info, out, sizeof(out), &written, flags, id,
                                  reinterpret_cast<const ngtcp2_vec *>(data), static_cast<size_t>(count), now);
    if (written >= 0 && nghttp3_conn_add_write_offset(_http, id, static_cast<size_t>(written)) != 0) {
      error = NGTCP2_ERR_CALLBACK_FAILURE;
      break;
    }
    if (size == NGTCP2_ERR_WRITE_MORE) {
      continue;
    }
    if (size == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
      nghttp3_conn_block_stream(_http, id);
      continue;
    }
    if (size == NGTCP2_ERR_STREAM_SHUT_WR || size == NGTCP2_ERR_STREAM_NOT_FOUND) {
      nghttp3_conn_shutdown_stream_write(_http, id);
      continue;
    }
    if (size < 0) {
      error = static_cast<int>(size);
      break;
    }
    if (size == 0) {
      break; // nothing to send, or limited by the congestion control
    }
    _endpoint->send(reinterpret_cast<const sockaddr *>(path.path.remote.addr), out, static_cast<size_t>(size));
  }
  ngtcp2_conn_update_pkt_tx_time(_conn, now);
  _busy = false;

  if (error != 0) {
    fail(error);
    return;
  }
  restartTimer();
}

void Connection::restartTimer() {
  if (!_timer) {
    std::weak_ptr<Connection> instanceWeak = shared_from_this();
    _timer = Timer::Create(_endpoint->getLoop(), [instanceWeak]() {
      std::shared_ptr<Connection> instance = instanceWeak.lock();
      if (!instance || instance->_closed) {
        return;
      }
      instance->_busy = true;
      const int result = ngtcp2_conn_handle_expiry(instance->_conn, uv_hrtime());
      instance->_busy = false;
      if (result != 0) {
        instance->fail(result);
      } else {
        instance->flush();
      }
    });
  }
  const ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry2(_conn);
  if (expiry == UINT64_MAX) {
    _timer->stop();
    return;
  }
  const ngtcp2_tstamp now = uv_hrtime();
  const uint64_t delay = expiry <= now ? 1 : (expiry - now + NGTCP2_MILLISECONDS - 1) / NGTCP2_MILLISECONDS;
  // The libuv clock is updated once for each iteration. Repeat only avoids that Timer closes itself
  _endpoint->getLoop()->update_time();
  _timer->start(delay, 1000);
}

void Connection::fail(const int iError) {
  switch (iError) {
  case NGTCP2_ERR_DRAINING: // closed by peer
  case NGTCP2_ERR_CLOSING:
  case NGTCP2_ERR_IDLE_CLOSE:
  case NGTCP2_ERR_DROP_CONN:
  case NGTCP2_ERR_RETRY:
  case NGTCP2_ERR_HANDSHAKE_TIMEOUT:
    shutdown(FutureError(std::string("QUIC connection: ") + ngtcp2_strerror(iError)), false);
    return;
  case NGTCP2_ERR_CRYPTO: {
    const uint8_t alert = ngtcp2_conn_get_tls_alert2(_conn);
    ngtcp2_ccerr_set_tls_alert(&_lastError, alert, nullptr, 0);
    const long verify = SSL_get_verify_result(_ssl);
    shutdown(FutureError(std::string("QUIC TLS handshake: ") +
                         (verify != X509_V_OK ? X509_verify_cert_error_string(verify) : SSL_alert_desc_string_long(alert))),
             true);
    return;
  }
  default:
    if (_lastError.error_code == 0) {
      ngtcp2_ccerr_set_liberr(&_lastError, iError, nullptr, 0);
    }
    shutdown(FutureError(std::string("QUIC connection: ") + ngtcp2_strerror(iError)), true);
  }
}

void Connection::onSocketError(const Error &iError) {
  // After the handshake it may be temporary or even forged, and QUIC detects itself a lost peer
  if (!_handshakeDone) {
    shutdown(FutureError(iError.code(), "QUIC connection"), false);
  }
}

void Connection::close() {
  if (_lastError.error_code == 0) {
    ngtcp2_ccerr_set_application_error(&_lastError, NGHTTP3_H3_NO_ERROR, nullptr, 0);
  }
  shutdown(FutureError(UV_ECANCELED, "HTTP/3 connection"), true);
}

void Connection::shutdown(const FutureError &iError, const bool iNotifyPeer) {
  if (_closed) {
    return;
  }
  std::shared_ptr<Connection> instance = shared_from_this();
  _closed = true;
  if (_ready && !_handshakeDone) {
    _ready->reject(iError);
  }

  // It is not possible to write from a callback, the peer will detect it with its idle timeout
  if (iNotifyPeer && !_busy) {
    uint8_t out[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
    ngtcp2_path_storage path;
    ngtcp2_path_storage_zero(&path);
    ngtcp2_pkt_info info;
    const ngtcp2_ssize size =
        ngtcp2_conn_write_connection_close(_conn, &path.path, &info, out, sizeof(out), &_lastError, uv_hrtime());
    if (size > 0) {
      _endpoint->send(reinterpret_cast<const sockaddr *>(path.path.remote.addr), out, static_cast<size_t>(size));
    }
  }

  if (_timer) {
    _timer->close();
    _timer.reset();
  }
  std::map<int64_t, std::shared_ptr<http::StreamExchange>> streams;
  streams.swap(_streams);
  for (auto &stream : streams) {
    stream.second->onClosed(iError);
  }
  std::vector<PendingRequest> pending;
  pending.swap(_pending);
  for (PendingRequest &request : pending) {
    request.exchange->onClosed(iError);
  }
  for (const std::string &cid : _cids) {
    _endpoint->removeCid(cid);
  }
  _cids.clear();
  _endpoint->removeConnection(instance);
}

void Connection::submitResponse(http::StreamExchange &iExchange, const http::HeaderList &iHeaders, const bool iHasBody) {
  if (_closed) {
    return;
  }
  const std::vector<nghttp3_nv> headers = toNv(iHeaders);
  nghttp3_data_reader reader = {Callbacks::readBody};
  if (nghttp3_conn_submit_response(_http, iExchange.getId(), headers.data(), headers.size(),
                                   iHasBody ? &reader : nullptr) != 0) {
    resetStream(iExchange);
    return;
  }
  flush();
}

void Connection::resume(http::StreamExchange &iExchange) {
  if (!_closed) {
    nghttp3_conn_resume_stream(_http, iExchange.getId());
    flush();
  }
}

void Connection::resetStream(http::StreamExchange &iExchange) {
  if (iExchange.getId() < 0) {
    // Not sent yet
    for (auto it = _pending.begin(); it != _pending.end(); ++it) {
      if (it->exchange.get() == &iExchange) {
        _pending.erase(it);
        break;
      }
    }
    return;
  }
  if (!_closed) {
    ngtcp2_conn_shutdown_stream(_conn, 0, iExchange.getId(), NGHTTP3_H3_REQUEST_CANCELLED);
    flush();
  }
}

std::shared_ptr<const tls::PeerCertificate> Connection::getPeerCertificate() const {
  if (!_peerRead && _ssl != nullptr && ngtcp2_conn_get_handshake_completed(_conn)) {
    _peerRead = true;
    _peer = tls::peerCertificateOf(_ssl);
  }
  return _peer;
}

} /* namespace http3 */
} /* namespace native */
