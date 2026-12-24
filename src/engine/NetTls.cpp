#include "NetTls.hpp"
#include "NetIo.hpp"

#include "../tls/utils.hpp"
#include "native/Error.hpp"
#include "native/tls.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

namespace native::engine::netio {

namespace {

/// A file param, relative to the config file: a ConfigError at its place if it can't be read
std::string fileOf(const ConfigValue &tls, std::string_view key) {
  if (!tls.has(key)) {
    return {};
  }
  std::string file = configPath(tls[key]);
  std::FILE *readable = std::fopen(file.c_str(), "rb");
  if (readable == nullptr) {
    throw ConfigError(tls[key].location(), std::string(key) + " " + file + ": " + errorText(errno));
  }
  std::fclose(readable);
  return file;
}

void checkKeys(const ConfigValue &tls,
               std::string_view param,
               std::initializer_list<std::string_view> allowed,
               const char *list) {
  for (const std::string &key : tls.keys()) {
    if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
      throw ConfigError(tls[key].location(), "unknown key " + key + " in " + std::string(param) + ": " + list);
    }
  }
}

} // namespace

std::shared_ptr<tls::Context> readServerTls(const ConfigValue &tls, std::string_view param) {
  const std::string name(param);
  if (tls.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(tls.location(), name + " of a publisher: {cert, key, clientCa}");
  }
  checkKeys(tls, param, {"cert", "key", "clientCa"}, "cert, key, clientCa");
  if (!tls.has("cert") || !tls.has("key")) {
    throw ConfigError(tls.location(), name + " needs cert and key: the publisher's certificate and its private key");
  }
  std::shared_ptr<tls::Context> context;
  try {
    context = tls::Context::CreateServer(fileOf(tls, "cert"), fileOf(tls, "key"), {TlsProtocol},
                                         {fileOf(tls, "clientCa"), true});
  } catch (const Exception &e) { // a file that can't be used
    throw ConfigError(tls.location(), e.message());
  }
  SSL_CTX_set_num_tickets(context->get(), 0); // a subscriber connects again with a full handshake: no ticket to send
  return context;
}

std::shared_ptr<tls::Context> readClientTls(const ConfigValue &tls, std::string &serverName, std::string_view param) {
  const std::string name(param);
  if (tls.kind() == ConfigValue::Kind::Bool) {
    if (!tls.asBool()) {
      return nullptr;
    }
  } else if (tls.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(tls.location(), name + " of a subscriber: true, or {ca, cert, key, serverName}");
  } else {
    checkKeys(tls, param, {"ca", "cert", "key", "serverName"}, "ca, cert, key, serverName");
    if (tls.has("cert") != tls.has("key")) {
      throw ConfigError(tls.location(),
                        name + " needs both cert and key: the subscriber's certificate and its private key");
    }
    if (tls.has("serverName")) {
      serverName = tls["serverName"].asString();
    }
  }
  try {
    return tls::Context::CreateClient({TlsProtocol}, true, fileOf(tls, "ca"), fileOf(tls, "cert"), fileOf(tls, "key"));
  } catch (const Exception &e) { // a file that can't be used
    throw ConfigError(tls.location(), e.message());
  }
}

Tls::Tls(std::shared_ptr<tls::Context> context, int fd, bool isClient)
    : _context(std::move(context)), _ssl(SSL_new(_context->get())) {
  if (_ssl == nullptr || SSL_set_fd(_ssl, fd) != 1) {
    SSL_free(_ssl);
    throw std::runtime_error(tls::lastError("SSL_new"));
  }
  // send() hands over the rest of a buffer that grew or moved since a write that waited
  SSL_set_mode(_ssl, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
  // The frames say where a stream ends: a peer that closes without close_notify is the end, not an error
  SSL_set_options(_ssl, SSL_OP_IGNORE_UNEXPECTED_EOF);
  if (isClient) {
    SSL_set_connect_state(_ssl);
  } else {
    SSL_set_accept_state(_ssl);
  }
}

std::unique_ptr<Tls> Tls::server(std::shared_ptr<tls::Context> context, int fd) {
  return std::unique_ptr<Tls>(new Tls(std::move(context), fd, false));
}

std::unique_ptr<Tls> Tls::client(std::shared_ptr<tls::Context> context, int fd, const std::string &serverName) {
  std::unique_ptr<Tls> tls(new Tls(context, fd, true));
  tls::setPeerName(tls->_ssl, serverName);
  const std::string &alpn = context->getAlpn();
  SSL_set_alpn_protos(tls->_ssl, reinterpret_cast<const unsigned char *>(alpn.data()), unsigned(alpn.size()));
  return tls;
}

Tls::~Tls() { SSL_free(_ssl); }

bool Tls::established() const { return SSL_is_init_finished(_ssl) == 1; }

int Tls::failure(int result, const char *what) {
  const int savedErrno = errno;
  const int kind = SSL_get_error(_ssl, result);
  switch (kind) {
  case SSL_ERROR_WANT_READ:
    _wantsWrite = false;
    return 0;
  case SSL_ERROR_WANT_WRITE:
    _wantsWrite = true;
    return 0;
  default:
    break;
  }
  _wantsWrite = false;
  _error = tls::lastError(what);
  const long verified = SSL_get_verify_result(_ssl);
  if (verified != X509_V_OK) {
    _error += std::string(": ") + X509_verify_cert_error_string(verified);
  } else if (kind == SSL_ERROR_SYSCALL && savedErrno != 0) {
    _error += std::string(": ") + errorText(savedErrno);
  }
  return -1;
}

int Tls::handshake() {
  if (established()) {
    return 1;
  }
  ERR_clear_error();
  const int result = SSL_do_handshake(_ssl);
  return result == 1 ? 1 : failure(result, "TLS handshake");
}

ssize_t Tls::send(const void *data, size_t size) {
  size_t sent = 0;
  while (sent < size) {
    ERR_clear_error();
    size_t written = 0;
    const int result = SSL_write_ex(_ssl, static_cast<const char *>(data) + sent, size - sent, &written);
    if (result != 1) {
      if (failure(result, "TLS write") < 0) {
        return -1;
      }
      break;
    }
    _wantsWrite = false;
    sent += written;
  }
  return ssize_t(sent);
}

ssize_t Tls::receive(void *data, size_t size) {
  ERR_clear_error();
  size_t read = 0;
  const int result = SSL_read_ex(_ssl, data, size, &read);
  if (result == 1) {
    _wantsWrite = false;
    return ssize_t(read);
  }
  if (SSL_get_error(_ssl, result) == SSL_ERROR_ZERO_RETURN) {
    return 0; // close_notify, or closed (SSL_OP_IGNORE_UNEXPECTED_EOF)
  }
  if (failure(result, "TLS read") == 0) {
    errno = EAGAIN;
  }
  return -1;
}

std::string Tls::describe() const {
  std::string text = std::string(SSL_get_version(_ssl)) + " " + SSL_get_cipher_name(_ssl);
  if (const std::shared_ptr<const tls::PeerCertificate> peer = tls::peerCertificateOf(_ssl)) {
    text += ", certificate " + peer->subject;
  }
  return text;
}

void Tls::shutdown() {
  if (established()) {
    ERR_clear_error();
    SSL_shutdown(_ssl);
    ERR_clear_error();
  }
}

} // namespace native::engine::netio
