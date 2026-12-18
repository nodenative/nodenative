#include "native/http/ClientResponse.hpp"

namespace native {
namespace http {

ClientResponse::ClientResponse() : IncomingMessage(false /*iIsRequest*/) {}

ClientResponse::~ClientResponse() {}

void ClientResponse::onMessageComplete() {}

} /* namespace http */
} /* namespace native */
