#ifndef __NATIVE_TLS_HPP__
#define __NATIVE_TLS_HPP__

#include "net/Socket.hpp"

#include <memory>
#include <string>
#include <vector>

// Avoid to expose the OpenSSL headers
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_st SSL;

namespace native {
namespace tls {

/// The certificates a server asks its clients for (mutual TLS)
struct ClientAuth {
  std::string caFile;    ///< PEM file with the authorities that sign the clients' certificates; empty: none asked
  bool required = false; ///< false: a client may have no certificate; true: the handshake fails without one
};

/// The certificate a peer presented, verified against the trusted authorities
struct PeerCertificate {
  std::string subject;               ///< RFC 2253: CN=ann,O=Example
  std::string commonName;            ///< CN of the subject, empty if none
  std::vector<std::string> emails;   ///< subjectAltName rfc822Name
  std::vector<std::string> dnsNames; ///< subjectAltName dNSName
  std::string issuer;                ///< RFC 2253
  std::string serialNumber;          ///< hexadecimal
  std::string fingerprint;           ///< SHA-256 of the certificate (DER), lowercase hexadecimal
};

/// The verified certificate of the peer of a connection, nullptr if it has none or it was not verified
std::shared_ptr<const PeerCertificate> peerCertificateOf(SSL *iSsl);

/** TLS configuration shared by many connections.
 */
class Context {
public:
  /** Create a server context. Throws an Exception if the files cannot be used.
   * @param iCertFile PEM file with the certificate chain
   * @param iKeyFile  PEM file with the private key
   * @param iAlpn     supported protocols, in the order of preference
   * @param iClientAuth the certificates of the clients to ask for
   */
  static std::shared_ptr<Context> CreateServer(const std::string &iCertFile,
                                               const std::string &iKeyFile,
                                               const std::vector<std::string> &iAlpn = {"h2", "http/1.1"},
                                               const ClientAuth &iClientAuth = {});

  /** Create a client context.
   * @param iAlpn       protocols to offer
   * @param iVerifyPeer check the certificate and the host name of the server
   * @param iCaFile     PEM file with trusted certificates. The system ones are used if it is empty
   * @param iCertFile   PEM file with the certificate chain of the client, for a server that asks for one
   * @param iKeyFile    PEM file with the private key of the client's certificate
   */
  static std::shared_ptr<Context> CreateClient(const std::vector<std::string> &iAlpn = {"h2", "http/1.1"},
                                               const bool iVerifyPeer = true,
                                               const std::string &iCaFile = "",
                                               const std::string &iCertFile = "",
                                               const std::string &iKeyFile = "");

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
