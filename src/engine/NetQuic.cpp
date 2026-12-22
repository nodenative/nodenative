#include "NetQuic.hpp"

#include "native/Timer.hpp"
#include "native/engine/EngineThread.hpp"

#include <chrono>
#include <stdexcept>

#ifdef NNATIVE_HTTP3
#include "../tls/utils.hpp"
#include "native/tls.hpp"

#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>
#endif

namespace native::engine::netio {

uint64_t Quic::now() {
  return uint64_t(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

QuicTimer::QuicTimer(EngineThread &thread, std::function<void()> onExpiry)
    : _thread(thread), _timer(Timer::Create(thread.loop(), std::move(onExpiry))) {}

QuicTimer::~QuicTimer() = default;

void QuicTimer::set(uint64_t expiry) {
  _expiry = expiry;
  if (!_timer || expiry == _armed) {
    return;
  }
  _armed = expiry;
  if (expiry == UINT64_MAX) {
    _timer->stop();
    return;
  }
  const uint64_t now = Quic::now();
  const uint64_t ms = expiry <= now ? 0 : (expiry - now + 999'999) / 1'000'000;
  _thread.loop()->update_time(); // the loop's clock moves once per round
  _timer->start(ms, 1000);       // a repeat: a timer without one closes itself
}

void QuicTimer::close() {
  if (_timer) {
    _timer->close();
    _timer.reset();
  }
}

#ifdef NNATIVE_HTTP3

namespace {

constexpr size_t CidSize = 16;     // of the connection IDs: a publisher finds the connection of a packet by them
constexpr size_t MaxPacket = 1452; // ngtcp2's default max_tx_udp_payload_size
/// A short header (connection ID, packet number), the AEAD tag and the header of the DATAGRAM frame, with a margin
constexpr size_t DatagramOverhead = 64;
constexpr ngtcp2_duration IdleTimeout = 5 * NGTCP2_SECONDS;
constexpr ngtcp2_duration HandshakeTimeout = 5 * NGTCP2_SECONDS;
/// What a subscriber takes on its streams before it says it read it: a whole snapshot of latest values
constexpr uint64_t SubscriberWindow = 64u << 20;
/// What a publisher takes on a stream: the request of a recovery
constexpr uint64_t PublisherWindow = 64u << 10;

#ifdef MSG_NOSIGNAL
constexpr int SendFlags = MSG_NOSIGNAL;
#else
constexpr int SendFlags = 0;
#endif

ngtcp2_addr addrOf(const sockaddr_storage &address) {
  return {reinterpret_cast<ngtcp2_sockaddr *>(const_cast<sockaddr_storage *>(&address)), lengthOf(address)};
}

std::string_view viewOf(const uint8_t *data, size_t size) { return {reinterpret_cast<const char *>(data), size}; }

ngtcp2_cid randomCid() {
  ngtcp2_cid cid;
  cid.datalen = CidSize;
  if (RAND_bytes(cid.data, int(CidSize)) != 1) {
    throw std::runtime_error("QUIC: RAND_bytes failed");
  }
  return cid;
}

/// The name of a TLS alert: SSL_alert_desc_string_long() doesn't know those of TLS 1.3
std::string alertText(uint8_t alert) {
  switch (alert) {
  case 109:
    return "missing extension";
  case 116:
    return "certificate required";
  case 120:
    return "no application protocol";
  default:
    return SSL_alert_desc_string_long(alert);
  }
}

void initCrypto() {
  static const int result = ngtcp2_crypto_ossl_init();
  if (result != 0) {
    throw std::runtime_error("QUIC: ngtcp2_crypto_ossl_init failed");
  }
}

} // namespace

struct Quic::State {
  State(Events &events,
        std::shared_ptr<tls::Context> context,
        const sockaddr_storage &local,
        const sockaddr_storage &remote)
      : events(events), context(std::move(context)), local(local), remote(remote) {
    ngtcp2_ccerr_default(&lastError);
    ref.user_data = this;
    ref.get_conn = [](ngtcp2_crypto_conn_ref *ref) { return static_cast<State *>(ref->user_data)->conn; };
  }
  ~State() {
    if (ssl != nullptr) {
      SSL_set_app_data(ssl, nullptr); // freeing the TLS state must not call the connection
    }
    ngtcp2_conn_del(conn);
    ngtcp2_crypto_ossl_ctx_del(crypto);
    SSL_free(ssl);
  }

  Events &events;
  Quic *owner = nullptr;
  std::shared_ptr<tls::Context> context;
  sockaddr_storage local, remote;
  ngtcp2_conn *conn = nullptr;
  SSL *ssl = nullptr;
  ngtcp2_crypto_ossl_ctx *crypto = nullptr;
  ngtcp2_crypto_conn_ref ref{};
  ngtcp2_ccerr lastError; // sent in the CONNECTION_CLOSE
  std::vector<std::string> cids;
  struct Outgoing {
    std::string data; // kept until the stream ends: ngtcp2 doesn't copy it
    size_t offset = 0;
    bool fin = false, finSent = false;
  };
  std::map<int64_t, Outgoing> streams;
  bool closed = false, refused = false, closeSent = false;
  std::string error;

  void initTls(const std::string *serverName) {
    initCrypto();
    ssl = SSL_new(context->get());
    if (ssl == nullptr || ngtcp2_crypto_ossl_ctx_new(&crypto, ssl) != 0) {
      throw std::runtime_error(tls::lastError("QUIC TLS"));
    }
    SSL_set_min_proto_version(ssl, TLS1_3_VERSION);
    SSL_set_app_data(ssl, &ref);
    if (serverName == nullptr) {
      SSL_set_accept_state(ssl);
    } else {
      SSL_set_connect_state(ssl);
      tls::setPeerName(ssl, *serverName);
      const std::string &alpn = context->getAlpn();
      SSL_set_alpn_protos(ssl, reinterpret_cast<const unsigned char *>(alpn.data()), unsigned(alpn.size()));
    }
    if ((serverName == nullptr ? ngtcp2_crypto_ossl_configure_server_session(ssl)
                               : ngtcp2_crypto_ossl_configure_client_session(ssl)) != 0) {
      throw std::runtime_error(tls::lastError("QUIC TLS"));
    }
    ngtcp2_conn_set_tls_native_handle(conn, crypto);
  }

  /// The connection ended with an error of ngtcp2
  void fail(int result) {
    if (closed) {
      return;
    }
    closed = true;
    const bool handshaking = ngtcp2_conn_get_handshake_completed2(conn) == 0;
    switch (result) {
    case NGTCP2_ERR_DRAINING: { // the peer closed it
      const ngtcp2_ccerr *received = ngtcp2_conn_get_ccerr2(conn);
      const bool alert = received->type == NGTCP2_CCERR_TYPE_TRANSPORT && received->error_code >= NGTCP2_CRYPTO_ERROR &&
                         received->error_code < NGTCP2_CRYPTO_ERROR + 256;
      error = "closed by the peer";
      if (alert) {
        error += ": TLS alert " + alertText(uint8_t(received->error_code & 0xff));
        refused = handshaking;
      } else if (received->type == NGTCP2_CCERR_TYPE_TRANSPORT && received->error_code != NGTCP2_NO_ERROR) {
        error += ": QUIC error " + std::to_string(received->error_code);
      }
      closeSent = true;
      return;
    }
    case NGTCP2_ERR_IDLE_CLOSE:
      error = "no packet for " + std::to_string(IdleTimeout / NGTCP2_SECONDS) + "s";
      closeSent = true; // ends silently
      return;
    case NGTCP2_ERR_HANDSHAKE_TIMEOUT:
      error = "QUIC handshake not done after " + std::to_string(HandshakeTimeout / NGTCP2_SECONDS) + "s";
      refused = true;
      closeSent = true;
      return;
    case NGTCP2_ERR_CLOSING:
    case NGTCP2_ERR_DROP_CONN:
      error = std::string("QUIC: ") + ngtcp2_strerror(result);
      closeSent = true;
      return;
    case NGTCP2_ERR_CRYPTO: {
      const uint8_t alert = ngtcp2_conn_get_tls_alert2(conn);
      ngtcp2_ccerr_set_tls_alert(&lastError, alert, nullptr, 0);
      const long verified = SSL_get_verify_result(ssl);
      error = "QUIC TLS handshake: " +
              (verified != X509_V_OK ? std::string(X509_verify_cert_error_string(verified)) : alertText(alert));
      refused = true;
      return;
    }
    default:
      if (lastError.error_code == 0) {
        ngtcp2_ccerr_set_liberr(&lastError, result, nullptr, 0);
      }
      error = std::string("QUIC: ") + ngtcp2_strerror(result);
      refused = handshaking;
    }
  }

  void send(const Socket &socket, const ngtcp2_path &path, const uint8_t *data, size_t size) const {
    // A packet the system refuses is lost: QUIC sends the lost stream data again
    ::sendto(socket.fd(), data, size, SendFlags, reinterpret_cast<const sockaddr *>(path.remote.addr),
             path.remote.addrlen);
  }
};

namespace {

struct Callbacks {
  static Quic::State &self(void *data) { return *static_cast<Quic::State *>(data); }

  static void random(uint8_t *dest, size_t size, const ngtcp2_rand_ctx *) { RAND_bytes(dest, int(size)); }

  static int
  newConnectionId(ngtcp2_conn *, ngtcp2_cid *cid, ngtcp2_stateless_reset_token *token, size_t size, void *data) {
    cid->datalen = size;
    if (RAND_bytes(cid->data, int(size)) != 1 || RAND_bytes(token->data, int(sizeof(token->data))) != 1) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    try {
      self(data).cids.emplace_back(viewOf(cid->data, cid->datalen));
    } catch (...) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
  }

  static int removeConnectionId(ngtcp2_conn *, const ngtcp2_cid *cid, void *data) {
    std::vector<std::string> &cids = self(data).cids;
    const std::string_view removed = viewOf(cid->data, cid->datalen);
    cids.erase(std::remove(cids.begin(), cids.end(), removed), cids.end());
    return 0;
  }

  static int handshakeCompleted(ngtcp2_conn *, void *data) {
    Quic::State &state = self(data);
    try {
      state.events.onHandshake(*state.owner);
    } catch (...) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
  }

  static int datagram(ngtcp2_conn *, uint32_t, const uint8_t *data, size_t size, void *user) {
    Quic::State &state = self(user);
    try {
      state.events.onDatagram(*state.owner, {reinterpret_cast<const std::byte *>(data), size});
    } catch (...) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
  }

  static int streamData(
      ngtcp2_conn *conn, uint32_t flags, int64_t id, uint64_t, const uint8_t *data, size_t size, void *user, void *) {
    Quic::State &state = self(user);
    try {
      state.events.onStreamData(*state.owner, id, {reinterpret_cast<const std::byte *>(data), size},
                                (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0);
    } catch (...) {
      return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    // Read: the peer may send as much again
    ngtcp2_conn_extend_max_stream_offset(conn, id, size);
    ngtcp2_conn_extend_max_offset(conn, size);
    return 0;
  }

  static int streamClose(ngtcp2_conn *, uint32_t, int64_t id, uint64_t, void *user, void *) {
    self(user).streams.erase(id);
    return 0;
  }

  static ngtcp2_callbacks of(bool server) {
    ngtcp2_callbacks callbacks = {};
    if (server) {
      callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    } else {
      callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
      callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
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
    callbacks.handshake_completed = handshakeCompleted;
    callbacks.recv_datagram = datagram;
    callbacks.recv_stream_data = streamData;
    callbacks.stream_close = streamClose;
    return callbacks;
  }
};

void initSettings(ngtcp2_settings &settings, ngtcp2_transport_params &params, bool server) {
  ngtcp2_settings_default(&settings);
  settings.initial_ts = Quic::now();
  settings.handshake_timeout = HandshakeTimeout;
  ngtcp2_transport_params_default(&params);
  params.max_idle_timeout = IdleTimeout;
  params.max_datagram_frame_size = 65535;
  if (server) {
    params.initial_max_streams_bidi = 4; // recoveries the subscriber asks for at once
    params.initial_max_stream_data_bidi_remote = PublisherWindow;
    params.initial_max_data = PublisherWindow * 4;
  } else {
    params.initial_max_stream_data_bidi_local = SubscriberWindow;
    params.initial_max_data = SubscriberWindow;
  }
}

} // namespace

bool Quic::available() { return true; }

std::string_view Quic::destinationOf(std::span<const uint8_t> packet) {
  ngtcp2_version_cid cid;
  if (ngtcp2_pkt_decode_version_cid(&cid, packet.data(), packet.size(), CidSize) != 0) {
    return {}; // not QUIC, or a version to negotiate: it ends with a timeout of the client
  }
  return viewOf(cid.dcid, cid.dcidlen);
}

Quic::Quic(std::unique_ptr<State> state) : _state(std::move(state)) { _state->owner = this; }

Quic::~Quic() = default;

std::unique_ptr<Quic> Quic::accept(std::shared_ptr<tls::Context> context,
                                   Events &events,
                                   const sockaddr_storage &local,
                                   const sockaddr_storage &remote,
                                   std::span<const uint8_t> packet) {
  ngtcp2_pkt_hd header;
  if (ngtcp2_accept(&header, packet.data(), packet.size()) != 0) {
    return nullptr;
  }
  auto state = std::make_unique<State>(events, std::move(context), local, remote);
  ngtcp2_settings settings;
  ngtcp2_transport_params params;
  initSettings(settings, params, true);
  params.original_dcid = header.dcid;
  params.original_dcid_present = 1;
  const ngtcp2_cid scid = randomCid();
  const ngtcp2_callbacks callbacks = Callbacks::of(true);
  const ngtcp2_path path = {addrOf(state->local), addrOf(state->remote), nullptr};
  const int result = ngtcp2_conn_server_new(&state->conn, &header.scid, &scid, &path, header.version, &callbacks,
                                            &settings, &params, nullptr, state.get());
  if (result != 0) {
    throw std::runtime_error(std::string("QUIC connection: ") + ngtcp2_strerror(result));
  }
  // The client sends to the connection ID it chose until it gets ours
  state->cids = {std::string(viewOf(header.dcid.data, header.dcid.datalen)),
                 std::string(viewOf(scid.data, scid.datalen))};
  state->initTls(nullptr);
  return std::unique_ptr<Quic>(new Quic(std::move(state)));
}

std::unique_ptr<Quic> Quic::connect(std::shared_ptr<tls::Context> context,
                                    Events &events,
                                    const sockaddr_storage &local,
                                    const sockaddr_storage &remote,
                                    const std::string &serverName) {
  auto state = std::make_unique<State>(events, std::move(context), local, remote);
  ngtcp2_settings settings;
  ngtcp2_transport_params params;
  initSettings(settings, params, false);
  const ngtcp2_cid dcid = randomCid();
  const ngtcp2_cid scid = randomCid();
  const ngtcp2_callbacks callbacks = Callbacks::of(false);
  const ngtcp2_path path = {addrOf(state->local), addrOf(state->remote), nullptr};
  const int result = ngtcp2_conn_client_new(&state->conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &callbacks,
                                            &settings, &params, nullptr, state.get());
  if (result != 0) {
    throw std::runtime_error(std::string("QUIC connection: ") + ngtcp2_strerror(result));
  }
  state->cids = {std::string(viewOf(scid.data, scid.datalen))};
  state->initTls(&serverName);
  return std::unique_ptr<Quic>(new Quic(std::move(state)));
}

bool Quic::owns(std::string_view cid) const {
  return std::find(_state->cids.begin(), _state->cids.end(), cid) != _state->cids.end();
}

bool Quic::receive(std::span<const uint8_t> packet, const sockaddr_storage &from) {
  State &state = *_state;
  if (state.closed) {
    return false;
  }
  const ngtcp2_path path = {addrOf(state.local), addrOf(from), nullptr};
  const ngtcp2_pkt_info info = {};
  const int result = ngtcp2_conn_read_pkt(state.conn, &path, &info, packet.data(), packet.size(), now());
  if (result != 0) {
    state.fail(result);
    return false;
  }
  return true;
}

size_t Quic::maxDatagram() const {
  return ngtcp2_conn_get_path_max_tx_udp_payload_size2(_state->conn) - DatagramOverhead;
}

int Quic::sendDatagram(const Socket &socket, std::span<const std::byte> data) {
  State &state = *_state;
  if (state.closed) {
    return -1;
  }
  uint8_t out[MaxPacket];
  const uint64_t ts = now();
  const ngtcp2_vec vec = {reinterpret_cast<uint8_t *>(const_cast<std::byte *>(data.data())), data.size()};
  for (;;) {
    ngtcp2_path_storage path;
    ngtcp2_path_storage_zero(&path);
    ngtcp2_pkt_info info;
    int accepted = 0;
    const ngtcp2_ssize size = ngtcp2_conn_writev_datagram(state.conn, &path.path, &info, out, sizeof(out), &accepted,
                                                          NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, &vec, 1, ts);
    if (size < 0) {
      state.fail(int(size));
      return -1;
    }
    if (size == 0) {
      return 0; // the congestion window is full
    }
    state.send(socket, path.path, out, size_t(size));
    if (accepted != 0) {
      return 1;
    }
    // A packet of what was due before (acknowledgements): the datagram goes in the next one
  }
}

int64_t Quic::openStream() {
  int64_t id = -1;
  return ngtcp2_conn_open_bidi_stream(_state->conn, &id, nullptr) == 0 ? id : -1;
}

void Quic::writeStream(int64_t stream, std::string data, bool fin) {
  State::Outgoing &outgoing = _state->streams[stream];
  outgoing.data += data;
  outgoing.fin = outgoing.fin || fin;
}

bool Quic::flush(const Socket &socket) {
  State &state = *_state;
  if (state.closed) {
    return false;
  }
  uint8_t out[MaxPacket];
  const uint64_t ts = now();
  std::vector<int64_t> blocked; // streams that wait for the peer in this flush
  for (;;) {
    int64_t id = -1;
    State::Outgoing *outgoing = nullptr;
    for (auto &[stream, pending] : state.streams) {
      if ((pending.offset < pending.data.size() || (pending.fin && !pending.finSent)) &&
          std::find(blocked.begin(), blocked.end(), stream) == blocked.end()) {
        id = stream;
        outgoing = &pending;
        break;
      }
    }
    ngtcp2_vec vec = {};
    size_t count = 0;
    uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
    if (outgoing != nullptr) {
      vec = {reinterpret_cast<uint8_t *>(outgoing->data.data()) + outgoing->offset,
             outgoing->data.size() - outgoing->offset};
      count = vec.len != 0 ? 1 : 0;
      flags |= outgoing->fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0;
    }
    ngtcp2_path_storage path;
    ngtcp2_path_storage_zero(&path);
    ngtcp2_pkt_info info;
    ngtcp2_ssize written = -1;
    const ngtcp2_ssize size = ngtcp2_conn_writev_stream(state.conn, &path.path, &info, out, sizeof(out), &written,
                                                        flags, id, count != 0 ? &vec : nullptr, count, ts);
    if (outgoing != nullptr && written >= 0) {
      outgoing->offset += size_t(written);
      outgoing->finSent = outgoing->fin && outgoing->offset == outgoing->data.size();
    }
    if (size == NGTCP2_ERR_WRITE_MORE) {
      continue;
    }
    if (size == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
      blocked.push_back(id);
      continue;
    }
    if (size == NGTCP2_ERR_STREAM_SHUT_WR || size == NGTCP2_ERR_STREAM_NOT_FOUND) {
      state.streams.erase(id);
      continue;
    }
    if (size < 0) {
      state.fail(int(size));
      return false;
    }
    if (size == 0) {
      return true; // nothing more, or the congestion window is full
    }
    state.send(socket, path.path, out, size_t(size));
  }
}

size_t Quic::unsent(int64_t stream) const {
  const auto it = _state->streams.find(stream);
  return it == _state->streams.end() ? 0 : it->second.data.size() - it->second.offset;
}

bool Quic::streaming() const {
  for (const auto &[stream, pending] : _state->streams) {
    if (pending.offset < pending.data.size() || (pending.fin && !pending.finSent)) {
      return true;
    }
  }
  return false;
}

uint64_t Quic::expiry() const { return _state->closed ? UINT64_MAX : ngtcp2_conn_get_expiry2(_state->conn); }

bool Quic::expire(const Socket &socket) {
  State &state = *_state;
  if (state.closed) {
    return false;
  }
  const int result = ngtcp2_conn_handle_expiry(state.conn, now());
  if (result != 0) {
    state.fail(result);
    return false;
  }
  return flush(socket);
}

void Quic::close(const Socket &socket) {
  State &state = *_state;
  state.closed = true;
  if (state.closeSent || ngtcp2_conn_in_closing_period2(state.conn) || ngtcp2_conn_in_draining_period2(state.conn)) {
    return;
  }
  state.closeSent = true;
  uint8_t out[MaxPacket];
  ngtcp2_path_storage path;
  ngtcp2_path_storage_zero(&path);
  ngtcp2_pkt_info info;
  const ngtcp2_ssize size =
      ngtcp2_conn_write_connection_close(state.conn, &path.path, &info, out, sizeof(out), &state.lastError, now());
  if (size > 0) {
    state.send(socket, path.path, out, size_t(size));
  }
}

bool Quic::established() const { return ngtcp2_conn_get_handshake_completed2(_state->conn) != 0; }

bool Quic::closed() const { return _state->closed; }

const std::string &Quic::error() const { return _state->error; }

bool Quic::refused() const { return _state->refused; }

std::string Quic::describe() const {
  SSL *ssl = _state->ssl;
  std::string text = std::string("QUIC ") + SSL_get_version(ssl) + " " + SSL_get_cipher_name(ssl);
  if (const std::shared_ptr<const tls::PeerCertificate> peer = tls::peerCertificateOf(ssl)) {
    text += ", certificate " + peer->subject;
  }
  return text;
}

std::string Quic::stats() const {
  ngtcp2_conn_info info;
  ngtcp2_conn_get_conn_info2(_state->conn, &info);
  return "rtt " + std::to_string(info.smoothed_rtt / 1000) + "us, cwnd " + std::to_string(info.cwnd) + ", " +
         std::to_string(info.pkt_sent) + " packets sent, " + std::to_string(info.pkt_recv) + " received, " +
         std::to_string(info.pkt_lost) + " lost";
}

uint64_t Quic::packetsSent() const {
  ngtcp2_conn_info info;
  ngtcp2_conn_get_conn_info2(_state->conn, &info);
  return info.pkt_sent;
}

const sockaddr_storage &Quic::remote() const { return _state->remote; }

#else // without ngtcp2

struct Quic::State {};

bool Quic::available() { return false; }
std::string_view Quic::destinationOf(std::span<const uint8_t>) { return {}; }
Quic::Quic(std::unique_ptr<State> state) : _state(std::move(state)) {}
Quic::~Quic() = default;
std::unique_ptr<Quic> Quic::accept(std::shared_ptr<tls::Context>,
                                   Events &,
                                   const sockaddr_storage &,
                                   const sockaddr_storage &,
                                   std::span<const uint8_t>) {
  throw std::runtime_error("QUIC needs a build with -DNNATIVE_HTTP3=ON");
}
std::unique_ptr<Quic> Quic::connect(
    std::shared_ptr<tls::Context>, Events &, const sockaddr_storage &, const sockaddr_storage &, const std::string &) {
  throw std::runtime_error("QUIC needs a build with -DNNATIVE_HTTP3=ON");
}
bool Quic::owns(std::string_view) const { return false; }
bool Quic::receive(std::span<const uint8_t>, const sockaddr_storage &) { return false; }
int Quic::sendDatagram(const Socket &, std::span<const std::byte>) { return -1; }
size_t Quic::maxDatagram() const { return 0; }
int64_t Quic::openStream() { return -1; }
void Quic::writeStream(int64_t, std::string, bool) {}
size_t Quic::unsent(int64_t) const { return 0; }
bool Quic::flush(const Socket &) { return false; }
bool Quic::streaming() const { return false; }
uint64_t Quic::expiry() const { return UINT64_MAX; }
bool Quic::expire(const Socket &) { return false; }
void Quic::close(const Socket &) {}
bool Quic::established() const { return false; }
bool Quic::closed() const { return true; }
const std::string &Quic::error() const {
  static const std::string none;
  return none;
}
bool Quic::refused() const { return false; }
std::string Quic::describe() const { return {}; }
std::string Quic::stats() const { return {}; }
uint64_t Quic::packetsSent() const { return 0; }
const sockaddr_storage &Quic::remote() const {
  static const sockaddr_storage none{};
  return none;
}

#endif

} // namespace native::engine::netio
