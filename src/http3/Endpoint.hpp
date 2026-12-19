#ifndef __NATIVE_SRC_HTTP3_ENDPOINT_HPP__
#define __NATIVE_SRC_HTTP3_ENDPOINT_HPP__

#include "native/http/Server.hpp"
#include "native/net/Udp.hpp"
#include "native/tls.hpp"

#include <ngtcp2/ngtcp2.h>

#include <array>
#include <set>
#include <unordered_map>

namespace native {
namespace http3 {

class Connection;
struct EndpointGroup;

/// Size of the connection ids created here
const size_t CidSize = 16;

/** UDP socket shared by QUIC connections. The packets are dispatched by connection id.
 */
class Endpoint : public http::ServerSession, public std::enable_shared_from_this<Endpoint> {
public:
  /// @param iServer empty for client
  static std::shared_ptr<Endpoint>
  Create(std::shared_ptr<Loop> iLoop, std::shared_ptr<tls::Context> iContext, std::shared_ptr<http::Server> iServer);

  Error bind(const std::string &iIp, net::SharedPort &ioPort);
  /// Any free port, for client
  Error bind(const std::string &iIp);
  Error receiveStart();
  /// Share the port with other threads
  void setGroup(std::shared_ptr<EndpointGroup> iGroup, const size_t iIndex);
  /// Create a connection id, the packets with it arrive at this endpoint
  bool createCid(uint8_t *oData, const size_t iSize) const;
  void close() override;
  void setRef(const bool iRef) { iRef ? _udp->ref() : _udp->unref(); }
  /// Only for client
  Error connect(const sockaddr *iRemote);

  void send(const sockaddr *iTo, const uint8_t *iData, const size_t iSize) { _udp->send(iTo, iData, iSize); }
  void addCid(const std::string &iCid, std::shared_ptr<Connection> iConnection) { _connections[iCid] = iConnection; }
  void removeCid(const std::string &iCid) { _connections.erase(iCid); }
  void addConnection(std::shared_ptr<Connection> iConnection) { _active.insert(iConnection); }
  void removeConnection(std::shared_ptr<Connection> iConnection) { _active.erase(iConnection); }

  std::shared_ptr<Loop> getLoop() const { return _loop; }
  std::shared_ptr<http::Server> getServer() const { return _server.lock(); }
  std::shared_ptr<tls::Context> getContext() const { return _context; }
  const sockaddr_storage &getLocalAddress() const { return _local; }
  const std::array<uint8_t, 32> &getSecret() const { return _secret; }

private:
  Endpoint(std::shared_ptr<Loop> iLoop, std::shared_ptr<tls::Context> iContext, std::shared_ptr<http::Server> iServer);
  void onPacket(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom);
  /// Pass the packet to the thread that has its connection
  bool forward(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom, const ngtcp2_version_cid &iHeader);
  void accept(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom);

  std::shared_ptr<Loop> _loop;
  std::shared_ptr<tls::Context> _context;
  std::weak_ptr<http::Server> _server;
  std::shared_ptr<net::Udp> _udp;
  sockaddr_storage _local;
  std::array<uint8_t, 32> _secret;
  std::unordered_map<std::string, std::shared_ptr<Connection>> _connections;
  std::set<std::shared_ptr<Connection>> _active;
  std::shared_ptr<EndpointGroup> _group;
  size_t _index = 0;
  bool _closed;
};

} /* namespace http3 */
} /* namespace native */

#endif /* __NATIVE_SRC_HTTP3_ENDPOINT_HPP__ */
