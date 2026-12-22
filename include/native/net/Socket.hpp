#ifndef __NATIVE_NET_SOCKET_HPP__
#define __NATIVE_NET_SOCKET_HPP__

#include "Tcp.hpp"

#include <functional>
#include <memory>
#include <string>

namespace native {
namespace tls {
struct PeerCertificate;
} // namespace tls

namespace net {

/** Byte stream used by the HTTP layer, plain TCP or TLS.
 * All callbacks are called on the event loop thread.
 */
class Socket : public std::enable_shared_from_this<Socket> {
public:
  typedef std::function<void(const Error &)> ReadyCallback;
  /// buf is nullptr and len is negative in case of error or end of stream (UV_EOF)
  typedef std::function<void(const char *buf, ssize_t len)> DataCallback;

  virtual ~Socket() {}

  /** Start the connected socket. The ready callback is called once, when data can be exchanged.
   */
  virtual void start(ReadyCallback iReady, DataCallback iData) = 0;
  /// Replace the data callback, used when other protocol takes over the socket
  virtual void setDataCallback(DataCallback iData) = 0;
  virtual Future<void> write(std::string iData) = 0;
  virtual Future<void> close() = 0;
  /// false: the open socket doesn't keep the loop running
  virtual void setRef(const bool iRef) = 0;
  virtual bool isSecure() const = 0;
  /// Protocol negotiated with ALPN, empty if there is none
  virtual std::string getProtocol() const { return std::string(); }
  /// TLS: the certificate of the peer, verified during the handshake; nullptr without one, or before the handshake
  virtual std::shared_ptr<const tls::PeerCertificate> getPeerCertificate() const { return {}; }

  /** Plain TCP
   */
  static std::shared_ptr<Socket> Create(std::shared_ptr<Tcp> iTcp);
};

} /* namespace net */
} /* namespace native */

#endif /* __NATIVE_NET_SOCKET_HPP__ */
