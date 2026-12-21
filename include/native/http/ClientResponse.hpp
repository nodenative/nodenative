#ifndef __NATIVE_HTTP_CLIENTRESPONSE_HPP__
#define __NATIVE_HTTP_CLIENTRESPONSE_HPP__

#include "IncomingMessage.hpp"

#include <memory>

namespace native {
namespace http {

class ClientResponse : public IncomingMessage {
  friend class ClientRequest;
  friend class WebSocket;

protected:
  ClientResponse();
  void onMessageComplete() override;

public:
  ~ClientResponse();
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_CLIENTRESPONSE_HPP__ */
