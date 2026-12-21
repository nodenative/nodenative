#include "Endpoint.hpp"
#include "Client.hpp"
#include "Connection.hpp"
#include "Server.hpp"
#include "native/net/net_utils.hpp"

#include <openssl/rand.h>

#include <cstring>

namespace native {
namespace http3 {

namespace {

/// Above this number the clients must prove first their address
const size_t RetryThreshold = 256;
const size_t MaxConnections = 10000;
const ngtcp2_duration RetryTimeout = 10 * NGTCP2_SECONDS;

ngtcp2_socklen addressSize(const sockaddr *iAddress) {
  return iAddress->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
}

} /* namespace */

struct EndpointGroup {
  struct Member {
    std::shared_ptr<Loop> loop;
    std::weak_ptr<Endpoint> endpoint;
  };

  explicit EndpointGroup(const size_t iSize, const int iPort) : members(iSize), port(iPort) {}

  // They are not changed after the first packet is received, so the threads don't need a lock
  std::vector<Member> members;
  net::SharedPort port;
};

std::shared_ptr<Endpoint> Endpoint::Create(std::shared_ptr<Loop> iLoop,
                                           std::shared_ptr<tls::Context> iContext,
                                           std::shared_ptr<http::Server> iServer) {
  static const int initialized = ngtcp2_crypto_ossl_init();
  if (initialized != 0) {
    throw Exception("ngtcp2_crypto_ossl_init failed");
  }
  return std::shared_ptr<Endpoint>(new Endpoint(iLoop, iContext, iServer));
}

Endpoint::Endpoint(std::shared_ptr<Loop> iLoop,
                   std::shared_ptr<tls::Context> iContext,
                   std::shared_ptr<http::Server> iServer)
    : _loop(iLoop), _context(iContext), _server(iServer), _udp(net::Udp::Create(iLoop)), _local(), _closed(false) {
  if (RAND_bytes(_secret.data(), _secret.size()) != 1) {
    _udp->close();
    throw Exception("RAND_bytes failed");
  }
}

Error Endpoint::bind(const std::string &iIp, net::SharedPort &ioPort) {
  Error error = _udp->bind(iIp, ioPort);
  if (error) {
    return error;
  }
  return _udp->getLocalAddress(_local) ? Error() : Error(UV_EINVAL);
}

Error Endpoint::bind(const std::string &iIp) {
  const Error error = _udp->bind(iIp, 0);
  if (error) {
    return error;
  }
  return _udp->getLocalAddress(_local) ? Error() : Error(UV_EINVAL);
}

Error Endpoint::receiveStart() {
  std::weak_ptr<Endpoint> instanceWeak = shared_from_this();
  return _udp->receiveStart([instanceWeak](const uint8_t *data, size_t size, const sockaddr *from) {
    if (std::shared_ptr<Endpoint> instance = instanceWeak.lock()) {
      instance->onPacket(data, size, from);
    }
  });
}

void Endpoint::setGroup(std::shared_ptr<EndpointGroup> iGroup, const size_t iIndex) {
  _group = iGroup;
  _index = iIndex;
}

bool Endpoint::createCid(uint8_t *oData, const size_t iSize) const {
  if (iSize == 0 || RAND_bytes(oData, static_cast<int>(iSize)) != 1) {
    return false;
  }
  const size_t count = _group ? _group->members.size() : 1;
  if (count > 1) {
    // The largest range of random values that gives this index, see forward()
    const size_t value = (static_cast<size_t>(oData[0]) << 8 | oData[1]) % (0x10000 / count) * count + _index;
    oData[0] = static_cast<uint8_t>(value >> 8);
    oData[1] = static_cast<uint8_t>(value);
  }
  return true;
}

bool Endpoint::forward(const uint8_t *iData,
                       const size_t iSize,
                       const sockaddr *iFrom,
                       const ngtcp2_version_cid &iHeader) {
  if (!_group || _group->members.size() < 2 || iHeader.dcidlen < 2) {
    return false;
  }
  const bool isLong = iHeader.version != 0;
  if (_group->port.isBalanced() && isLong) {
    // A handshake. All its packets arrive here, because the kernel selects the socket by the address of the client
    return false;
  }
  // If only one thread receives, this distributes also the new connections, their first id is random
  const size_t owner = (static_cast<size_t>(iHeader.dcid[0]) << 8 | iHeader.dcid[1]) % _group->members.size();
  if (owner == _index) {
    return false;
  }
  const EndpointGroup::Member &member = _group->members[owner];
  std::weak_ptr<Endpoint> endpointWeak = member.endpoint;
  sockaddr_storage from = {};
  std::memcpy(&from, iFrom, addressSize(iFrom));
  member.loop->post([endpointWeak, from, data = std::string(reinterpret_cast<const char *>(iData), iSize)]() {
    if (std::shared_ptr<Endpoint> endpoint = endpointWeak.lock()) {
      endpoint->onPacket(reinterpret_cast<const uint8_t *>(data.data()), data.size(),
                         reinterpret_cast<const sockaddr *>(&from));
    }
  });
  return true;
}

Error Endpoint::connect(const sockaddr *iRemote) {
  std::weak_ptr<Endpoint> instanceWeak = shared_from_this();
  return _udp->connect(iRemote, [instanceWeak](const Error &error) {
    std::shared_ptr<Endpoint> instance = instanceWeak.lock();
    if (!instance) {
      return;
    }
    std::set<std::shared_ptr<Connection>> active = instance->_active;
    for (const std::shared_ptr<Connection> &connection : active) {
      connection->onSocketError(error);
    }
  });
}

void Endpoint::close() {
  if (_closed) {
    return;
  }
  _closed = true;
  std::set<std::shared_ptr<Connection>> active = _active;
  for (const std::shared_ptr<Connection> &connection : active) {
    connection->close();
  }
  _udp->receiveStop();
  _udp->close();
}

void Endpoint::onPacket(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom) {
  if (_closed) {
    return;
  }
  ngtcp2_version_cid version;
  const int result = ngtcp2_pkt_decode_version_cid(&version, iData, iSize, CidSize);
  if (result == NGTCP2_ERR_VERSION_NEGOTIATION) {
    if (!_server.expired() && iSize >= NGTCP2_MAX_UDP_PAYLOAD_SIZE) {
      uint8_t out[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
      const uint32_t versions[] = {NGTCP2_PROTO_VER_V1};
      uint8_t random;
      RAND_bytes(&random, 1);
      const ngtcp2_ssize size =
          ngtcp2_pkt_write_version_negotiation(out, sizeof(out), random, version.scid, version.scidlen, version.dcid,
                                               version.dcidlen, versions, 1);
      if (size > 0) {
        send(iFrom, out, static_cast<size_t>(size));
      }
    }
    return;
  }
  if (result != 0) {
    return; // not a QUIC packet
  }

  auto it = _connections.find(std::string(reinterpret_cast<const char *>(version.dcid), version.dcidlen));
  if (it != _connections.end()) {
    std::shared_ptr<Connection> connection = it->second;
    connection->onPacket(iData, iSize, iFrom);
  } else if (!_server.expired() && !forward(iData, iSize, iFrom, version)) {
    accept(iData, iSize, iFrom);
  }
}

void Endpoint::accept(const uint8_t *iData, const size_t iSize, const sockaddr *iFrom) {
  ngtcp2_pkt_hd header;
  if (_active.size() >= MaxConnections || ngtcp2_accept(&header, iData, iSize) != 0) {
    return;
  }

  ngtcp2_cid originalDcid;
  const ngtcp2_cid *original = nullptr;
  const ngtcp2_tstamp now = uv_hrtime();
  if (header.tokenlen > 0 && header.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2 &&
      ngtcp2_crypto_verify_retry_token2(&originalDcid, header.token, header.tokenlen, _secret.data(), _secret.size(),
                                        header.version, iFrom, addressSize(iFrom), &header.dcid, RetryTimeout,
                                        now) == 0) {
    original = &originalDcid;
  } else if (_active.size() >= RetryThreshold) {
    ngtcp2_cid scid;
    scid.datalen = CidSize;
    uint8_t token[NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2];
    uint8_t out[NGTCP2_MAX_UDP_PAYLOAD_SIZE];
    if (!createCid(scid.data, CidSize)) {
      return;
    }
    const ngtcp2_ssize tokenSize =
        ngtcp2_crypto_generate_retry_token2(token, _secret.data(), _secret.size(), header.version, iFrom,
                                            addressSize(iFrom), &scid, &header.dcid, now);
    if (tokenSize < 0) {
      return;
    }
    const ngtcp2_ssize size = ngtcp2_crypto_write_retry(out, sizeof(out), header.version, &header.scid, &scid,
                                                        &header.dcid, token, static_cast<size_t>(tokenSize));
    if (size > 0) {
      send(iFrom, out, static_cast<size_t>(size));
    }
    return;
  }

  try {
    Connection::CreateServer(shared_from_this(), header, original, iFrom)->onPacket(iData, iSize, iFrom);
  } catch (const Exception &e) {
    NNATIVE_DEBUG("cannot accept QUIC connection: " << e.message());
  }
}

std::shared_ptr<EndpointGroup> createGroup(const size_t iSize, const int iPort) {
  return std::make_shared<EndpointGroup>(iSize, iPort);
}

bool bindMember(std::shared_ptr<EndpointGroup> iGroup,
                const size_t iIndex,
                std::shared_ptr<http::Server> iServer,
                const std::string &iIp,
                const std::string &iCertFile,
                const std::string &iKeyFile,
                const tls::ClientAuth &iClientAuth) {
  std::shared_ptr<Endpoint> endpoint = Endpoint::Create(
      iServer->getLoop(), tls::Context::CreateServer(iCertFile, iKeyFile, {"h3"}, iClientAuth), iServer);
  if (endpoint->bind(iIp, iGroup->port)) {
    endpoint->close();
    return false;
  }
  endpoint->setGroup(iGroup, iIndex);
  iGroup->members[iIndex] = {iServer->getLoop(), endpoint};
  iServer->addSession(endpoint);
  return true;
}

bool startMember(std::shared_ptr<EndpointGroup> iGroup, const size_t iIndex) {
  if (iIndex > 0 && !iGroup->port.isBalanced()) {
    return true; // the first one receives for all
  }
  std::shared_ptr<Endpoint> endpoint = iGroup->members[iIndex].endpoint.lock();
  return endpoint && !endpoint->receiveStart();
}

void closeMember(std::shared_ptr<EndpointGroup> iGroup, const size_t iIndex) {
  if (std::shared_ptr<Endpoint> endpoint = iGroup->members[iIndex].endpoint.lock()) {
    if (std::shared_ptr<http::Server> server = endpoint->getServer()) {
      server->removeSession(endpoint);
    }
    endpoint->close();
  }
}

int getPort(std::shared_ptr<EndpointGroup> iGroup) { return iGroup->port.getPort(); }

std::shared_ptr<Client> Client::Create(std::shared_ptr<Loop> iLoop,
                                       const net::Address &iAddress,
                                       const int iPort,
                                       const std::string &iHost,
                                       std::shared_ptr<tls::Context> iContext) {
  std::shared_ptr<Client> client = std::make_shared<Client>();
  client->_endpoint = Endpoint::Create(iLoop, iContext, {});
  try {
    const Error error = client->_endpoint->bind(iAddress.version == 4 ? "0.0.0.0" : "::");
    const Error startError = error ? error : client->_endpoint->receiveStart();
    if (startError) {
      throw FutureError(startError.code(), "QUIC socket");
    }
    sockaddr_storage remote = {};
    if (iAddress.version == 4) {
      net::to_ip4_addr(iAddress.ip, iPort, reinterpret_cast<net::ip4_addr &>(remote));
    } else {
      net::to_ip6_addr(iAddress.ip, iPort, reinterpret_cast<net::ip6_addr &>(remote));
    }
    const Error connectError = client->_endpoint->connect(reinterpret_cast<sockaddr *>(&remote));
    if (connectError) {
      throw FutureError(connectError.code(), "QUIC socket");
    }
    client->_connection = Connection::CreateClient(client->_endpoint, reinterpret_cast<sockaddr *>(&remote), iHost);
  } catch (...) {
    client->_endpoint->close();
    throw;
  }
  return client;
}

Future<void> Client::ready() { return _connection->ready(); }

bool Client::isOpen() const { return _connection->isOpen(); }

void Client::setRef(const bool iRef) {
  _endpoint->setRef(iRef);
  _connection->setRef(iRef);
}

std::shared_ptr<http::StreamExchange> Client::request(const http::StreamRequest &iRequest) {
  return _connection->request(iRequest);
}

void Client::close() { _endpoint->close(); }

} /* namespace http3 */
} /* namespace native */
