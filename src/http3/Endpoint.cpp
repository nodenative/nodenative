#include "Endpoint.hpp"
#include "Client.hpp"
#include "Connection.hpp"
#include "Server.hpp"
#include "native/net/net_utils.hpp"

#include <openssl/rand.h>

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

Error Endpoint::bind(const std::string &iIp, const int iPort) {
  Error error = _udp->bind(iIp, iPort);
  if (error) {
    return error;
  }
  if (!_udp->getLocalAddress(_local)) {
    return Error(UV_EINVAL);
  }
  std::weak_ptr<Endpoint> instanceWeak = shared_from_this();
  return _udp->receiveStart([instanceWeak](const uint8_t *data, size_t size, const sockaddr *from) {
    if (std::shared_ptr<Endpoint> instance = instanceWeak.lock()) {
      instance->onPacket(data, size, from);
    }
  });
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
  } else if (!_server.expired()) {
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
    if (RAND_bytes(scid.data, CidSize) != 1) {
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

std::shared_ptr<http::ServerSession> listen(std::shared_ptr<http::Server> iServer,
                                            const std::string &iIp,
                                            const int iPort,
                                            const std::string &iCertFile,
                                            const std::string &iKeyFile) {
  std::shared_ptr<Endpoint> endpoint = Endpoint::Create(
      iServer->getLoop(), tls::Context::CreateServer(iCertFile, iKeyFile, {"h3"}), iServer);
  if (endpoint->bind(iIp, iPort)) {
    endpoint->close();
    return {};
  }
  return endpoint;
}

std::shared_ptr<Client> Client::Create(std::shared_ptr<Loop> iLoop,
                                       const net::Address &iAddress,
                                       const int iPort,
                                       const std::string &iHost,
                                       std::shared_ptr<tls::Context> iContext) {
  std::shared_ptr<Client> client = std::make_shared<Client>();
  client->_endpoint = Endpoint::Create(iLoop, iContext, {});
  try {
    const Error error = client->_endpoint->bind(iAddress.version == 4 ? "0.0.0.0" : "::", 0);
    if (error) {
      throw FutureError(error.code(), "QUIC socket");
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
