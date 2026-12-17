#ifndef __NATIVE_SRC_HTTP3_CLIENT_HPP__
#define __NATIVE_SRC_HTTP3_CLIENT_HPP__

#include "../http/StreamExchange.hpp"
#include "native/net/dns.hpp"
#include "native/tls.hpp"

namespace native {
namespace http3 {

class Endpoint;
class Connection;

/** Client side of one QUIC connection
 */
class Client {
public:
  static std::shared_ptr<Client> Create(std::shared_ptr<Loop> iLoop,
                                        const net::Address &iAddress,
                                        const int iPort,
                                        const std::string &iHost,
                                        std::shared_ptr<tls::Context> iContext);

  /// The handshake is done
  Future<void> ready();
  std::shared_ptr<http::StreamExchange> request(const http::StreamRequest &iRequest);
  bool isOpen() const;
  void setRef(const bool iRef);
  void close();

private:
  std::shared_ptr<Endpoint> _endpoint;
  std::shared_ptr<Connection> _connection;
};

} /* namespace http3 */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP3_CLIENT_HPP__ */
