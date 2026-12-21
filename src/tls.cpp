#include "native/tls.hpp"
#include "tls/utils.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace native {
namespace tls {

std::string lastError(const std::string &iContext) {
  const unsigned long code = ERR_get_error();
  ERR_clear_error();
  if (code == 0) {
    return iContext;
  }
  char text[256];
  ERR_error_string_n(code, text, sizeof(text));
  return iContext + ": " + text;
}

void setPeerName(SSL *iSsl, const std::string &iHost) {
  unsigned char ip[16];
  if (uv_inet_pton(AF_INET, iHost.c_str(), ip) == 0 || uv_inet_pton(AF_INET6, iHost.c_str(), ip) == 0) {
    // SNI doesn't allow IP addresses
    X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(iSsl), iHost.c_str());
  } else {
    SSL_set_tlsext_host_name(iSsl, iHost.c_str());
    X509_VERIFY_PARAM_set1_host(SSL_get0_param(iSsl), iHost.c_str(), iHost.size());
  }
}

namespace {

int selectAlpn(SSL *, const unsigned char **out, unsigned char *outlen, const unsigned char *in, unsigned int inlen, void *arg) {
  const std::string &supported = static_cast<Context *>(arg)->getAlpn();
  unsigned char *selected = nullptr;
  if (SSL_select_next_proto(&selected, outlen, reinterpret_cast<const unsigned char *>(supported.data()),
                            supported.size(), in, inlen) != OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_ALERT_FATAL;
  }
  *out = selected;
  return SSL_TLSEXT_ERR_OK;
}

class TlsSocket : public net::Socket {
public:
  TlsSocket(std::shared_ptr<net::Tcp> iTcp, std::shared_ptr<Context> iContext, const std::string *iHost)
      : _tcp(std::move(iTcp)), _context(std::move(iContext)), _ssl(SSL_new(_context->get())), _ready(false),
        _closed(false) {
    if (_ssl == nullptr) {
      throw Exception(lastError("SSL_new"));
    }
    _in = BIO_new(BIO_s_mem());
    _out = BIO_new(BIO_s_mem());
    SSL_set_bio(_ssl, _in, _out); // takes the ownership
    if (iHost != nullptr) {
      SSL_set_connect_state(_ssl);
      setPeerName(_ssl, *iHost);
    } else {
      SSL_set_accept_state(_ssl);
    }
  }

  ~TlsSocket() override { SSL_free(_ssl); }

  void start(ReadyCallback iReady, DataCallback iData) override {
    _readyCb = std::move(iReady);
    _dataCb = std::move(iData);
    // The TCP read callback keeps this instance until close()
    std::shared_ptr<Socket> instance = shared_from_this();
    _tcp->readStart([this, instance](const char *buf, ssize_t len) { onData(buf, len); });
    handshake();
  }

  void setDataCallback(DataCallback iData) override { _dataCb = std::move(iData); }

  Future<void> write(std::string iData) override {
    if (_closed || !_ready) {
      return Promise<void>::Reject(_tcp->getLoop(), FutureError(UV_ENOTCONN, "TLS write"));
    }
    ERR_clear_error();
    size_t written = 0;
    if (!iData.empty() && SSL_write_ex(_ssl, iData.data(), iData.size(), &written) != 1) {
      return Promise<void>::Reject(_tcp->getLoop(), lastError("SSL_write"));
    }
    return _tcp->write(takeOutput());
  }

  Future<void> close() override {
    if (!_closed) {
      _closed = true;
      if (_ready && !_failed) {
        ERR_clear_error();
        SSL_shutdown(_ssl);
      }
      // libuv tries to write synchronously, so close_notify or the alert normally goes before close
      flush();
      _tcp->readStop();
      _dataCb = nullptr;
      notifyReady(Error(UV_ECANCELED));
    }
    return _tcp->close().then([](std::shared_ptr<base::Handle>) {});
  }

  void setRef(const bool iRef) override { iRef ? _tcp->ref() : _tcp->unref(); }

  bool isSecure() const override { return true; }

  std::shared_ptr<const PeerCertificate> getPeerCertificate() const override {
    if (!_ready || _failed) {
      return {};
    }
    if (!_peerRead) {
      _peerRead = true;
      _peer = peerCertificateOf(_ssl);
    }
    return _peer;
  }

  std::string getProtocol() const override {
    const unsigned char *data = nullptr;
    unsigned int len = 0;
    SSL_get0_alpn_selected(_ssl, &data, &len);
    return std::string(reinterpret_cast<const char *>(data), len);
  }

private:
  std::string takeOutput() {
    std::string data;
    if (const size_t pending = BIO_ctrl_pending(_out)) {
      // Avoid to fill the buffer with zeros
      data.resize_and_overwrite(pending, [this](char *buf, size_t size) {
        return static_cast<size_t>(std::max(BIO_read(_out, buf, static_cast<int>(size)), 0));
      });
    }
    return data;
  }

  void flush() {
    std::string data = takeOutput();
    if (!data.empty()) {
      _tcp->write(std::move(data));
    }
  }

  void notifyReady(const Error &iError) {
    ReadyCallback cb = std::move(_readyCb);
    _readyCb = nullptr;
    if (cb) {
      cb(iError);
    }
  }

  void fail(const ssize_t iStatus, const std::string &iMessage) {
    _failed = true;
    flush(); // send the alert
    if (!_ready) {
      notifyReady(iMessage.empty() ? Error(static_cast<int>(iStatus)) : Error(iMessage));
    } else if (DataCallback cb = _dataCb) {
      cb(nullptr, iStatus);
    }
  }

  bool handshake() {
    ERR_clear_error();
    const int result = SSL_do_handshake(_ssl);
    if (result == 1) {
      flush();
      _ready = true;
      notifyReady(Error());
      return !_closed;
    }
    const int error = SSL_get_error(_ssl, result);
    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
      fail(UV_EPROTO, lastError("TLS handshake"));
      return false;
    }
    flush();
    return false;
  }

  void onData(const char *buf, ssize_t len) {
    if (_closed || _failed) {
      return;
    }
    if (len < 0) {
      fail(len, "");
      return;
    }
    BIO_write(_in, buf, static_cast<int>(len));
    if (!_ready && !handshake()) {
      return;
    }

    char data[16 * 1024];
    while (!_closed) {
      ERR_clear_error();
      const int count = SSL_read(_ssl, data, sizeof(data));
      if (count > 0) {
        if (DataCallback cb = _dataCb) {
          cb(data, count);
        }
        continue;
      }
      const int error = SSL_get_error(_ssl, count);
      flush(); // key updates, alerts
      if (error == SSL_ERROR_ZERO_RETURN) {
        fail(UV_EOF, "");
      } else if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
        ERR_clear_error();
        fail(UV_EPROTO, "");
      }
      return;
    }
  }

  std::shared_ptr<net::Tcp> _tcp;
  std::shared_ptr<Context> _context;
  SSL *_ssl;
  BIO *_in;
  BIO *_out;
  bool _ready;
  bool _closed;
  bool _failed = false;
  mutable bool _peerRead = false; // _peer is known
  mutable std::shared_ptr<const PeerCertificate> _peer;
  ReadyCallback _readyCb;
  DataCallback _dataCb;
};

} /* namespace */

Context::Context() : _ctx(SSL_CTX_new(TLS_method())) {
  if (_ctx == nullptr) {
    throw Exception(lastError("SSL_CTX_new"));
  }
  SSL_CTX_set_min_proto_version(_ctx, TLS1_2_VERSION);
  SSL_CTX_set_mode(_ctx, SSL_MODE_RELEASE_BUFFERS);
  SSL_CTX_set_options(_ctx, SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
}

Context::~Context() { SSL_CTX_free(_ctx); }

static std::string encodeAlpn(const std::vector<std::string> &iProtocols) {
  std::string result;
  for (const std::string &protocol : iProtocols) {
    if (protocol.empty() || protocol.size() > 255) {
      throw Exception("Invalid ALPN protocol");
    }
    result += static_cast<char>(protocol.size());
    result += protocol;
  }
  return result;
}

std::shared_ptr<Context> Context::CreateServer(const std::string &iCertFile,
                                               const std::string &iKeyFile,
                                               const std::vector<std::string> &iAlpn,
                                               const ClientAuth &iClientAuth) {
  std::shared_ptr<Context> context(new Context());
  context->_alpn = encodeAlpn(iAlpn);
  SSL_CTX *ctx = context->_ctx;
  if (SSL_CTX_use_certificate_chain_file(ctx, iCertFile.c_str()) != 1) {
    throw Exception(lastError("Cannot load certificate " + iCertFile));
  }
  if (SSL_CTX_use_PrivateKey_file(ctx, iKeyFile.c_str(), SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(ctx) != 1) {
    throw Exception(lastError("Cannot load private key " + iKeyFile));
  }
  SSL_CTX_set_alpn_select_cb(ctx, selectAlpn, context.get());
  if (!iClientAuth.caFile.empty()) {
    if (SSL_CTX_load_verify_locations(ctx, iClientAuth.caFile.c_str(), nullptr) != 1) {
      throw Exception(lastError("Cannot load the authorities of the clients " + iClientAuth.caFile));
    }
    // The authorities the client may choose its certificate from
    STACK_OF(X509_NAME) *names = SSL_load_client_CA_file(iClientAuth.caFile.c_str());
    if (names == nullptr) {
      throw Exception(lastError("Cannot read the authorities of the clients " + iClientAuth.caFile));
    }
    SSL_CTX_set_client_CA_list(ctx, names);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | (iClientAuth.required ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0), nullptr);
    // Sessions resumed by tickets keep the client's certificate: see peerCertificateOf()
    static const unsigned char sessionContext[] = "nodenative";
    SSL_CTX_set_session_id_context(ctx, sessionContext, sizeof(sessionContext) - 1);
  }
  return context;
}

std::shared_ptr<Context> Context::CreateClient(const std::vector<std::string> &iAlpn,
                                               const bool iVerifyPeer,
                                               const std::string &iCaFile,
                                               const std::string &iCertFile,
                                               const std::string &iKeyFile) {
  std::shared_ptr<Context> context(new Context());
  context->_alpn = encodeAlpn(iAlpn);
  SSL_CTX *ctx = context->_ctx;
  if (!context->_alpn.empty()) {
    SSL_CTX_set_alpn_protos(ctx, reinterpret_cast<const unsigned char *>(context->_alpn.data()), context->_alpn.size());
  }
  if (iVerifyPeer) {
    const int loaded = iCaFile.empty() ? SSL_CTX_set_default_verify_paths(ctx)
                                       : SSL_CTX_load_verify_locations(ctx, iCaFile.c_str(), nullptr);
    if (loaded != 1) {
      throw Exception(lastError("Cannot load trusted certificates"));
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
  }
  if (!iCertFile.empty()) {
    if (SSL_CTX_use_certificate_chain_file(ctx, iCertFile.c_str()) != 1) {
      throw Exception(lastError("Cannot load certificate " + iCertFile));
    }
    if (SSL_CTX_use_PrivateKey_file(ctx, iKeyFile.c_str(), SSL_FILETYPE_PEM) != 1 ||
        SSL_CTX_check_private_key(ctx) != 1) {
      throw Exception(lastError("Cannot load private key " + iKeyFile));
    }
  }
  return context;
}

namespace {
std::string nameText(const X509_NAME *iName) {
  BIO *bio = BIO_new(BIO_s_mem());
  X509_NAME_print_ex(bio, iName, 0, XN_FLAG_RFC2253);
  char *data = nullptr;
  const long size = BIO_get_mem_data(bio, &data);
  std::string text(data, size_t(std::max(size, 0L)));
  BIO_free(bio);
  return text;
}

std::string asn1Text(const ASN1_STRING *iText) {
  unsigned char *utf8 = nullptr;
  const int size = ASN1_STRING_to_UTF8(&utf8, iText);
  if (size < 0) {
    return {};
  }
  std::string text(reinterpret_cast<char *>(utf8), size_t(size));
  OPENSSL_free(utf8);
  return text;
}

std::string hex(const unsigned char *iData, const size_t iSize) {
  static const char digits[] = "0123456789abcdef";
  std::string text;
  for (size_t i = 0; i < iSize; ++i) {
    text += digits[iData[i] >> 4];
    text += digits[iData[i] & 15];
  }
  return text;
}
} // namespace

std::shared_ptr<const PeerCertificate> peerCertificateOf(SSL *iSsl) {
  // Also after a resumed session: OpenSSL keeps the peer's certificate in the session
  if (iSsl == nullptr || SSL_get_verify_result(iSsl) != X509_V_OK) {
    return {};
  }
  X509 *certificate = SSL_get1_peer_certificate(iSsl);
  if (certificate == nullptr) {
    return {};
  }
  std::shared_ptr<PeerCertificate> result = std::make_shared<PeerCertificate>();
  const X509_NAME *subject = X509_get_subject_name(certificate);
  result->subject = nameText(subject);
  result->issuer = nameText(X509_get_issuer_name(certificate));
  const int cn = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
  if (cn >= 0) {
    result->commonName = asn1Text(X509_NAME_ENTRY_get_data(X509_NAME_get_entry(subject, cn)));
  }
  GENERAL_NAMES *names =
      static_cast<GENERAL_NAMES *>(X509_get_ext_d2i(certificate, NID_subject_alt_name, nullptr, nullptr));
  for (int i = 0; names != nullptr && i < sk_GENERAL_NAME_num(names); ++i) {
    const GENERAL_NAME *name = sk_GENERAL_NAME_value(names, i);
    if (name->type == GEN_EMAIL) {
      result->emails.push_back(asn1Text(name->d.rfc822Name));
    } else if (name->type == GEN_DNS) {
      result->dnsNames.push_back(asn1Text(name->d.dNSName));
    }
  }
  GENERAL_NAMES_free(names);
  if (BIGNUM *serial = ASN1_INTEGER_to_BN(X509_get0_serialNumber(certificate), nullptr)) {
    if (char *text = BN_bn2hex(serial)) {
      result->serialNumber = text;
      OPENSSL_free(text);
    }
    BN_free(serial);
  }
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  if (X509_digest(certificate, EVP_sha256(), digest, &size) == 1) {
    result->fingerprint = hex(digest, size);
  }
  X509_free(certificate);
  return result;
}

std::shared_ptr<net::Socket> CreateServerSocket(std::shared_ptr<net::Tcp> iTcp, std::shared_ptr<Context> iContext) {
  return std::make_shared<TlsSocket>(std::move(iTcp), std::move(iContext), nullptr);
}

std::shared_ptr<net::Socket>
CreateClientSocket(std::shared_ptr<net::Tcp> iTcp, std::shared_ptr<Context> iContext, const std::string &iHost) {
  return std::make_shared<TlsSocket>(std::move(iTcp), std::move(iContext), &iHost);
}

} /* namespace tls */
} /* namespace native */
