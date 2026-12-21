#ifndef __NATIVE_SRC_HTTP3_SERVER_HPP__
#define __NATIVE_SRC_HTTP3_SERVER_HPP__

#include "native/http/Server.hpp"

namespace native {
namespace http3 {

/** Endpoints with the same port on many threads.
 * A connection belongs to one thread. The index of the thread is a part of the connection ids, so a packet that is
 * received by other thread is forwarded, e.g. after the address of the client was changed.
 */
struct EndpointGroup;

// Each function is called on the thread of the member, without other calls in the same time
std::shared_ptr<EndpointGroup> createGroup(const size_t iSize, const int iPort);
/// Returns false if the address cannot be used
bool bindMember(std::shared_ptr<EndpointGroup> iGroup,
                const size_t iIndex,
                std::shared_ptr<http::Server> iServer,
                const std::string &iIp,
                const std::string &iCertFile,
                const std::string &iKeyFile,
                const tls::ClientAuth &iClientAuth = {});
/// Start to receive, after all members are bound
bool startMember(std::shared_ptr<EndpointGroup> iGroup, const size_t iIndex);
void closeMember(std::shared_ptr<EndpointGroup> iGroup, const size_t iIndex);
int getPort(std::shared_ptr<EndpointGroup> iGroup);

} /* namespace http3 */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP3_SERVER_HPP__ */
