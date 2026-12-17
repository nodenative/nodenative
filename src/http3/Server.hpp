#ifndef __NATIVE_SRC_HTTP3_SERVER_HPP__
#define __NATIVE_SRC_HTTP3_SERVER_HPP__

#include "native/http/Server.hpp"

namespace native {
namespace http3 {

/// Returns nullptr if the address cannot be used
std::shared_ptr<http::ServerSession> listen(std::shared_ptr<http::Server> iServer,
                                            const std::string &iIp,
                                            const int iPort,
                                            const std::string &iCertFile,
                                            const std::string &iKeyFile);

} /* namespace http3 */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP3_SERVER_HPP__ */
