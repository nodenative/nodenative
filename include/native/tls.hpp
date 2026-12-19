#ifndef __NATIVE_TLS_HPP__
#define __NATIVE_TLS_HPP__

#include "net/Socket.hpp"

#include <memory>
#include <string>
#include <vector>

// Avoid to expose the OpenSSL headers
typedef struct ssl_ctx_st SSL_CTX;

namespace native {
namespace tls {

/** TLS configuration shared by many connections.
 */
class Context {
public:
  /** Create a server context. Throws an Exception if the files cannot be used.
   * @param iCertFile PEM file with the certificate chain
   * @param iKeyFile  PEM file with the private key
   * @param iAlpn     supported protocols, in the order of preference
   */
  static std::shared_ptr<Context> CreateServer(const std::string &iCertFile,
                                               const std::string &iKeyFile,
                                               const std::vector<std::string> &iAlpn = {"h2", "http/1.1"});

  /** Create a client context.
   * @param iAlpn       protocols to offer
   * @param iVerifyPeer check the certificate and the host name of the server
   * @param iCaFile     PEM file with trusted certificates. The system ones are used if it is empty
   */
  static std::shared_ptr<Context> CreateClient(const std::vector<std::string> &iAlpn = {"h2", "http/1.1"},
                                               const bool iVerifyPeer = true,
                                               const std::string &iCaFile = "");

  Context(const Context &) = delete;
  Context &operator=(const Context &) = delete;
  ~Context();

  SSL_CTX *get() const { return _ctx; }
  const std::string &getAlpn() const { return _alpn; }

private:
  Context();
  SSL_CTX *_ctx;
  std::string _alpn; // wire format: length prefixed strings
};

/// Wrap a connected TCP socket on the server side
std::shared_ptr<net::Socket> CreateServerSocket(std::shared_ptr<net::Tcp> iTcp, std::shared_ptr<Context> iContext);

/// Wrap a connected TCP socket on the client side
std::shared_ptr<net::Socket>
CreateClientSocket(std::shared_ptr<net::Tcp> iTcp, std::shared_ptr<Context> iContext, const std::string &iHost);

} /* namespace tls */
} /* namespace native */

#endif /* __NATIVE_TLS_HPP__ */
