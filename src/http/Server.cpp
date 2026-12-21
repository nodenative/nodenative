#include "native/http/Server.hpp"
#include "native/Loop.hpp"
#include "native/http.hpp"
#include "ConnectionTimeouts.hpp"
#if NNATIVE_HTTP3
#include "../http3/Server.hpp"
#endif

#include <utility>

namespace native {
namespace http {

std::shared_ptr<Server> Server::Create() {
  std::shared_ptr<Loop> loop = Loop::GetInstanceSafe();
  std::shared_ptr<Server> instance(new Server(loop));
  instance->_instance = instance;
  return instance;
}

std::shared_ptr<Server> Server::Create(std::shared_ptr<Loop> iLoop) {
  std::shared_ptr<Server> instance(new Server(iLoop));
  instance->_instance = instance;
  return instance;
}

Server::Server(std::shared_ptr<Loop> iLoop)
    : ServerPlugin::ServerPlugin(iLoop), _loop(iLoop), _maxBodySize(64 * 1024 * 1024),
      _timeouts(std::make_unique<ConnectionTimeouts>(iLoop)) {
  NNATIVE_FCALL();
  setIdleConnectionTimeout();
  setResponseTimeout();
}

Server::~Server() {
  NNATIVE_FCALL();
  for (std::shared_ptr<net::Tcp> &socket : _sockets) {
    socket->close();
  }
}

std::shared_ptr<Server> Server::getInstance() { return std::static_pointer_cast<Server>(ServerPlugin::getInstance()); }

void Server::onError(std::function<void(const native::Error &)> errorCb) { _errorCb = errorCb; }

void Server::error(const native::Error &e) {
  if (_errorCb) {
    _errorCb(e);
  } else {
    // unhandled error?
    throw e;
  }
}

void Server::onCreateConnection(
    std::function<std::shared_ptr<ServerConnection>(std::shared_ptr<Server>)> createConnectionCb) {
  _createConnectionCb = createConnectionCb;
}

std::shared_ptr<ServerConnection> Server::createConnection() {
  std::shared_ptr<ServerConnection> connection;
  if (_createConnectionCb) {
    connection = _createConnectionCb(getInstance());
  }

  // If callback refuze to create connection, then create a default connection
  if (!connection) {
    connection = ServerConnection::Create(getInstance());
  }

  std::weak_ptr<ServerConnection> connectionWeak = connection;
  std::weak_ptr<Server> instanceWeak = getInstance();

  _connections.push_back(connection);
  NNATIVE_DEBUG("++connections: " << _connections.size());
  connection->onClose([connectionWeak, instanceWeak]() {
    std::shared_ptr<Server> instance = instanceWeak.lock();
    std::shared_ptr<ServerConnection> connection = connectionWeak.lock();
    if (instance && connection) {
      instance->_connections.remove(connection);
      NNATIVE_DEBUG("--connections: " << instance->_connections.size());
    }
  });

  return connection;
}

std::shared_ptr<net::Socket> Server::takePendingSocket() { return std::move(_pendingSocket); }

void Server::handlerError(const FutureError &e) {
  if (_errorCb) {
    _errorCb(Error(e.message()));
  }
}

std::shared_ptr<net::Tcp> Server::listenTcp(const std::string &ip,
                                            int port,
                                            std::shared_ptr<tls::Context> iContext,
                                            net::SharedPort *ioPort,
                                            std::function<bool(std::shared_ptr<net::Tcp>)> iGiveAway) {
  NNATIVE_FCALL();
  std::shared_ptr<net::Tcp> socket = net::Tcp::Create(_loop);
  const int version = ip.find(':') == std::string::npos ? 4 : 6;
  std::weak_ptr<Server> instanceWeak = getInstance();
  std::weak_ptr<net::Tcp> socketWeak = socket;

  const bool bound = ioPort != nullptr ? !socket->bind(ip, *ioPort) : socket->bind(ip, port, version);
  if (!bound || !socket->listen([instanceWeak, socketWeak, iContext, iGiveAway](native::Error e) {
        std::shared_ptr<Server> instance = instanceWeak.lock();
        std::shared_ptr<net::Tcp> socket = socketWeak.lock();
        if (!instance || !socket) {
          return;
        }
        if (e) {
          NNATIVE_DEBUG("error: " << e.name() << ", str:" << e.str());
          instance->error(e);
          return;
        }

        std::shared_ptr<net::Tcp> client = net::Tcp::Create(instance->_loop);
        if (!socket->accept(client)) {
          client->close();
          return;
        }
        if (!iGiveAway || !iGiveAway(client)) {
          instance->addClient(client, iContext);
        }
      })) {
    NNATIVE_DEBUG("failed to listen on " << ip << " port " << port);
    socket->close();
    return {};
  }

  _sockets.push_back(socket);
  return socket;
}

void Server::addClient(std::shared_ptr<net::Tcp> iClient, std::shared_ptr<tls::Context> iContext) {
  iClient->nodelay(true);
  try {
    _pendingSocket = iContext ? tls::CreateServerSocket(iClient, iContext) : net::Socket::Create(iClient);
    createConnection()->startRead();
  } catch (const Exception &err) {
    // Only this connection is affected
    NNATIVE_DEBUG("cannot create connection: " << err.message());
    _pendingSocket.reset();
    iClient->close();
  }
}

void Server::closeListener(std::shared_ptr<net::Tcp> iSocket) {
  _sockets.remove(iSocket);
  iSocket->close();
}

void Server::setAltSvc(const int iPort) { _altSvc = "h3=\":" + std::to_string(iPort) + "\"; ma=86400"; }

bool Server::listen(const std::string &ip, int port) { return listenTcp(ip, port, {}) != nullptr; }

bool Server::listenTls(const std::string &ip,
                       int port,
                       const std::string &iCertFile,
                       const std::string &iKeyFile,
                       const tls::ClientAuth &iClientAuth) {
  return listenTcp(ip, port, tls::Context::CreateServer(iCertFile, iKeyFile, {"h2", "http/1.1"}, iClientAuth)) !=
         nullptr;
}

bool Server::listenQuic(const std::string &ip,
                        int port,
                        const std::string &iCertFile,
                        const std::string &iKeyFile,
                        const tls::ClientAuth &iClientAuth) {
#if NNATIVE_HTTP3
  std::shared_ptr<http3::EndpointGroup> group = http3::createGroup(1, port);
  if (!http3::bindMember(group, 0, getInstance(), ip, iCertFile, iKeyFile, iClientAuth)) {
    return false;
  }
  if (!http3::startMember(group, 0)) {
    http3::closeMember(group, 0);
    return false;
  }
  setAltSvc(http3::getPort(group));
  return true;
#else
  throw Exception("HTTP/3 support is not compiled, see NNATIVE_HTTP3");
#endif
}

Future<std::shared_ptr<Server>> Server::close() {
  NNATIVE_DEBUG("Close server...");
  std::shared_ptr<Server> instance = getInstance();
  for (const std::function<void()> &callback : std::exchange(_closeCbs, {})) {
    callback();
  }

  // The containers are changed when the connections are closed
  std::list<std::shared_ptr<ServerConnection>> connections = _connections;
  for (std::shared_ptr<ServerConnection> &connection : connections) {
    connection->close();
  }
  std::set<std::shared_ptr<ServerSession>> sessions;
  sessions.swap(_sessions);
  for (const std::shared_ptr<ServerSession> &session : sessions) {
    session->close();
  }

  Future<void> result = Promise<void>::Resolve(_loop);
  for (std::shared_ptr<net::Tcp> &socket : _sockets) {
    Future<std::shared_ptr<base::Handle>> closed = socket->close();
    result = result.then([closed]() { return closed; }).then([](std::shared_ptr<base::Handle>) {});
  }
  _sockets.clear();

  _timeouts->close();

  return result.then([instance]() -> std::shared_ptr<Server> {
    instance->_instance.reset();
    return instance;
  });
}

} /* namespace http */
} /* namespace native */
