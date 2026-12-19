#ifndef __NATIVE_SRC_TLS_UTILS_HPP__
#define __NATIVE_SRC_TLS_UTILS_HPP__

#include <openssl/ssl.h>
#include <string>

namespace native {
namespace tls {

/// Last OpenSSL error as text, the error queue is cleared
std::string lastError(const std::string &iContext);

/// Configure SNI and the host name that must match the certificate
void setPeerName(SSL *iSsl, const std::string &iHost);

} /* namespace tls */
} /* namespace native */

#endif /* __NATIVE_SRC_TLS_UTILS_HPP__ */
