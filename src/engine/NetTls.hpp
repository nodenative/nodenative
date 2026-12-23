#pragma once

// TLS on the sockets of the network nodes (NetIo.hpp), and its params. Internal: not installed with the headers.

#include "native/engine/Config.hpp"

#include <memory>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <uv.h> // ssize_t
#else
#include <sys/types.h>
#endif

typedef struct ssl_st SSL;

namespace native::tls {
class Context;
} // namespace native::tls

namespace native::engine::netio {

/// The protocol the TLS handshake agrees on (ALPN): a client of another protocol is refused
inline constexpr const char *TlsProtocol = "nn-engine";

/// The `tls` param of a publisher (or `quic`): {cert, key, clientCa}. With clientCa, a subscriber must present a
/// certificate that one of these authorities signed. Throws a ConfigError at the place of what is wrong, a file that
/// can't be used too.
std::shared_ptr<tls::Context> readServerTls(const ConfigValue &tls, std::string_view param = "tls");
/// The `tls` param of a subscriber (or `quic`): true (the system's authorities), or {ca, cert, key, serverName}: the
/// authorities of the publisher's certificate, the subscriber's own certificate, the name it checks (the host of the
/// address by default). serverName is set to the name to check; null for false. Throws a ConfigError.
std::shared_ptr<tls::Context>
readClientTls(const ConfigValue &tls, std::string &serverName, std::string_view param = "tls");

/// TLS over a connected non-blocking socket: OpenSSL reads and writes the socket itself. The handshake runs within
/// send() and receive(), whichever comes first. On the I/O thread only.
class Tls {
public:
  static std::unique_ptr<Tls> server(std::shared_ptr<tls::Context> context, int fd);
  /// Verifies the publisher's certificate and that it is for serverName (a host name or an IP address)
  static std::unique_ptr<Tls> client(std::shared_ptr<tls::Context> context, int fd, const std::string &serverName);
  ~Tls();
  Tls(const Tls &) = delete;
  Tls &operator=(const Tls &) = delete;

  /// Advances the handshake: 1 done, 0 waits for the socket (wantsWrite() says for what), -1 failed (error())
  int handshake();
  /// Bytes sent, as many as the socket takes; 0 when it takes none now (full, or the handshake waits for the peer),
  /// -1 on an error (error())
  ssize_t send(const void *data, size_t size);
  /// Bytes received; 0 at the end of the stream; -1 when there is nothing now (errno EAGAIN), or on an error (error())
  ssize_t receive(void *data, size_t size);
  /// The last send() or receive() waits for the socket to take more: watch it for writable
  bool wantsWrite() const { return _wantsWrite; }
  /// The handshake is done
  bool established() const;
  /// Why the last call failed, with the result of the verification of the peer's certificate
  const std::string &error() const { return _error; }
  /// After the handshake: "TLSv1.3 TLS_AES_256_GCM_SHA384", and the peer's certificate if any ", client O=..,CN=ann"
  std::string describe() const;
  /// Sends close_notify if it can, without waiting
  void shutdown();

private:
  Tls(std::shared_ptr<tls::Context> context, int fd, bool isClient);
  /// After a call that did nothing: 0 to wait, -1 on an error
  int failure(int result, const char *what);

  std::shared_ptr<tls::Context> _context;
  SSL *_ssl;
  bool _wantsWrite = false;
  std::string _error;
};

} // namespace native::engine::netio
