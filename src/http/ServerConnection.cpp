#include "native/http/ServerConnection.hpp"
#include "../http2/Session.hpp"
#include "ConnectionTimeouts.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"

namespace native {
namespace http {

namespace {

/// Every HTTP/2 connection starts with this text
const std::string Http2Preface("PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
/// Limit for the data received while a request is processed
const size_t MaxPendingInput = 1024 * 1024;

} /* namespace */

std::shared_ptr<ServerConnection> ServerConnection::Create(std::shared_ptr<Server> iServer) {
  return std::shared_ptr<ServerConnection>(new ServerConnection(iServer));
}

std::shared_ptr<ServerConnection> ServerConnection::Create(std::shared_ptr<Server> iServer,
                                                           std::shared_ptr<ServerStream> iStream) {
  return std::shared_ptr<ServerConnection>(new ServerConnection(iServer, iStream));
}

ServerConnection::ServerConnection(std::shared_ptr<Server> iServer)
    : ServerConnection(iServer, std::shared_ptr<ServerStream>()) {
  _socket = _server->takePendingSocket();
  NNATIVE_ASSERT(_socket);
}

ServerConnection::ServerConnection(std::shared_ptr<Server> iServer, std::shared_ptr<ServerStream> iStream)
    : _server(iServer), _stream(iStream), _detecting(true), _continueSent(false), _parsing(false), _processing(false),
      _handlerDone(false), _responseDone(false), _closed(false) {
  NNATIVE_FCALL();
  NNATIVE_ASSERT(_server);
}

ServerConnection::~ServerConnection() {
  NNATIVE_FCALL();
  _server->_timeouts->remove(*this);
  if (_socket && !_closed) {
    _socket->close();
  }
}

std::unique_ptr<ServerRequest> ServerConnection::createRequest() {
  return std::unique_ptr<ServerRequest>(new ServerRequest(getInstance()));
}

std::unique_ptr<ServerResponse> ServerConnection::createResponse() {
  return std::unique_ptr<ServerResponse>(new ServerResponse(getInstance()));
}

std::shared_ptr<const tls::PeerCertificate> ServerConnection::getPeerCertificate() const {
  if (_stream) {
    return _stream->getPeerCertificate();
  }
  return _socket ? _socket->getPeerCertificate() : nullptr;
}

ServerRequest &ServerConnection::getRequest() {
  if (!_request) {
    _request = createRequest();
    _request->setMaxBodySize(_server->getMaxBodySize());
  }

  return *_request;
}

ServerResponse &ServerConnection::getResponse() {
  if (!_response) {
    _response = createResponse();
  }

  return *_response;
}

void ServerConnection::notifyClosed() {
  if (_closed) {
    return;
  }
  _closed = true;
  _server->_timeouts->remove(*this);
  std::shared_ptr<ServerConnection> instance = getInstance(); // the callbacks may release it
  std::list<std::function<void()>> closeCbs;
  closeCbs.swap(_closeCbs);
  for (std::function<void()> &cb : closeCbs) {
    cb();
  }
  // They may keep the other protocol, which keeps this connection
  _upgradedData = nullptr;
  _upgradedEnd = nullptr;
}

Future<void> ServerConnection::close() {
  if (_stream) {
    if (!_closed && (!_responseDone || _upgraded)) {
      _stream->reset();
    }
    notifyClosed();
    return Promise<void>::Resolve(_server->getLoop());
  }

  if (!_socket) {
    // The socket is used now by HTTP/2 session
    return Promise<void>::Resolve(_server->getLoop());
  }
  Future<void> result = _socket->close();
  notifyClosed();
  return result;
}

void ServerConnection::setTimeout(const uint64_t iSeconds) {
  if (!_closed) {
    _server->_timeouts->set(*this, iSeconds);
  }
}

void ServerConnection::setResponseTimeout(const uint64_t iSeconds) {
  if (_closed || _responseDone) {
    return;
  }
  if (iSeconds == 0) {
    _server->_timeouts->remove(*this);
  } else {
    setTimeout(iSeconds);
  }
}

void ServerConnection::startRead() {
  NNATIVE_FCALL();
  setTimeout(_server->getIdleConnectionTimeoutSeconds());
  std::weak_ptr<ServerConnection> connectionWeak = getInstance();

  _socket->start(
      [connectionWeak](const Error &error) {
        std::shared_ptr<ServerConnection> connection = connectionWeak.lock();
        if (!connection) {
          return;
        }
        if (error) {
          NNATIVE_DEBUG("connection is not ready: " << error.str());
          connection->close();
        } else if (connection->_socket->isSecure()) {
          connection->_detecting = false;
          if (connection->_socket->getProtocol() == "h2") {
            connection->detectHttp2();
          }
        }
      },
      [connectionWeak](const char *buf, ssize_t len) {
        if (std::shared_ptr<ServerConnection> connection = connectionWeak.lock()) {
          connection->onData(buf, len);
        }
      });
}

bool ServerConnection::detectHttp2() {
  const bool negotiated = _socket->getProtocol() == "h2";
  if (!negotiated) {
    const size_t size = std::min(_input.size(), Http2Preface.size());
    if (Http2Preface.compare(0, size, _input, 0, size) != 0) {
      _detecting = false;
      return false;
    }
    if (size < Http2Preface.size()) {
      return true; // need more data
    }
  }

  // Pass the socket to a HTTP/2 session, this instance isn't needed anymore
  std::shared_ptr<http2::Session> session = http2::Session::CreateServer(_socket, _server);
  _socket.reset();
  notifyClosed();
  session->start(_input);
  _input.clear();
  return true;
}

void ServerConnection::onData(const char *buf, ssize_t len) {
  if (_closed) {
    // The socket callback is still connected here after the session was created
    return;
  }

  if (_upgraded) {
    if (len < 0) {
      onUpgradedEnd();
    } else {
      onUpgradedData(buf, static_cast<size_t>(len));
    }
    return;
  }

  if (len < 0) {
    NNATIVE_DEBUG("connection closed by peer: " << len);
    // The client may close only its side after the last request. Wait for the response in this case.
    if (len != UV_EOF || !_processing) {
      close();
    } else {
      _inputEnd = true;
    }
    return;
  }

  _input.append(buf, len);
  if (_detecting && detectHttp2()) {
    return;
  }
  if (_processing) {
    if (_input.size() > MaxPendingInput) {
      close();
    }
    return;
  }
  parse();
}

void ServerConnection::parse() {
  if (_parsing) {
    return;
  }
  std::shared_ptr<ServerConnection> instance = getInstance();
  _parsing = true;
  while (!_input.empty() && !_processing && !_closed) {
    ServerRequest &request = getRequest();
    _input.erase(0, request.parse(_input));

    if (request.hasParserError()) {
      NNATIVE_DEBUG("HTTP parser error: " << request.getErrorName());
      sendError(request.getStatusOnError());
      break;
    }
    if (request.isMessageComplete()) {
      processRequest();
    } else if (request.isHeaderComplete() && !_continueSent && request.getHttpMinor() >= 1 &&
               !request.getHeader("Expect").empty()) {
      _continueSent = true;
      _socket->write("HTTP/1.1 100 Continue\r\n\r\n");
    }
  }
  _parsing = false;
}

void ServerConnection::sendError(const int iStatus) {
  ServerResponse &response = getResponse();
  if (response.isHeaderSent()) {
    close();
    return;
  }
  response.setStatus(iStatus);
  response._shouldKeepAlive = false;
  response.end();
}

void ServerConnection::processRequest() {
  _processing = true;
  _handlerDone = false;
  _responseDone = false;

  for (std::function<void()> &cb : _requestReceivedCbs) {
    cb();
  }

  std::shared_ptr<ServerConnection> connection = getInstance();
  const std::string urlPath = getRequest().url().path();
  NNATIVE_DEBUG("execute path: " << urlPath);

  Future<void> result = [&]() {
    try {
      return _server->execute(urlPath, connection);
    } catch (...) {
      return Promise<void>::Reject(_server->getLoop(), FutureError::FromCurrentException());
    }
  }();

  std::shared_ptr<FutureShared<void>> ready = result.getFutureShared();
  if (ready->isReady()) {
    handlerFinished(ready->getError());
  } else {
    result.then([connection]() { connection->handlerFinished(nullptr); }).error([connection](const FutureError &err) {
      connection->handlerFinished(&err);
    });
  }

  if (_processing && !_closed) {
    // The response needs more time
    setTimeout(_server->getResponseTimeoutSeconds());
  }
}

void ServerConnection::handlerFinished(const FutureError *iError) {
  if (_handlerDone) {
    return;
  }
  if (_upgraded) {
    // The other protocol has the connection: its handler ends when it is done
    if (iError != nullptr) {
      _server->handlerError(*iError);
    }
    _handlerDone = true;
    return;
  }
  if (iError != nullptr) {
    NNATIVE_DEBUG("ServerConnection error: " << iError->message());
    // The details may be confidential, so only the server knows them
    _server->handlerError(*iError);
  }
  if (!_closed && !getResponse().isSent()) {
    ServerResponse &response = getResponse();
    if (iError != nullptr) {
      sendError(500);
    } else {
      if (!response.isHeaderSent()) {
        NNATIVE_DEBUG("send 404");
        response.setStatus(404);
      }
      response.end();
    }
  }
  _handlerDone = true;
  finishExchange();
}

void ServerConnection::responseSent() {
  _responseDone = true;
  for (std::function<void()> &cb : _responseSentCbs) {
    cb();
  }
  if (!_processing) {
    // The request was not valid
    close();
    return;
  }
  finishExchange();
}

void ServerConnection::finishExchange() {
  // The handler may use the request and response until it finishes, so wait for both
  if (_closed || !_handlerDone || !_responseDone) {
    return;
  }

  if (_stream || !getResponse()._shouldKeepAlive) {
    close();
    return;
  }

  _request.reset();
  _response.reset();
  _processing = false;
  _continueSent = false;
  setTimeout(_server->getIdleConnectionTimeoutSeconds());
  parse(); // next pipelined request
  if (_inputEnd && !_processing) {
    close();
  }
}

void ServerConnection::upgrade(const Headers &iHeaders,
                               std::function<void(const char *, size_t)> iData,
                               std::function<void()> iEnd) {
  if (_closed || _upgraded) {
    return;
  }
  _upgraded = true;
  _responseDone = true;
  _upgradedData = std::move(iData);
  _upgradedEnd = std::move(iEnd);
  _server->_timeouts->remove(*this);
  std::string pending;
  if (_stream) {
    _stream->send(200, &iHeaders, "", false);
    pending = getRequest().getBody(); // DATA received before the handler upgraded
  } else {
    std::string head = "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n";
    for (const auto &[name, value] : iHeaders) {
      head += name + ": " + value + "\r\n";
    }
    _socket->write(head + "\r\n");
    pending.swap(_input); // sent after the request
  }
  if (!pending.empty()) {
    // After the caller set its callbacks
    std::weak_ptr<ServerConnection> weak = getInstance();
    _server->getLoop()->post([weak, pending = std::move(pending)]() {
      if (std::shared_ptr<ServerConnection> connection = weak.lock()) {
        connection->onUpgradedData(pending.data(), pending.size());
      }
    });
  }
}

void ServerConnection::onUpgradedData(const char *buf, size_t len) {
  if (!_closed && _upgradedData) {
    std::shared_ptr<ServerConnection> instance = getInstance(); // the callback may close it
    _upgradedData(buf, len);
  }
}

void ServerConnection::onUpgradedEnd() {
  if (_closed) {
    return;
  }
  std::shared_ptr<ServerConnection> instance = getInstance();
  if (std::function<void()> end = std::move(_upgradedEnd)) {
    _upgradedEnd = nullptr;
    end();
  }
}

Future<void> ServerConnection::writeUpgraded(std::string iData) {
  if (_closed || !_upgraded) {
    return Promise<void>::Reject(_server->getLoop(), FutureError(UV_ECANCELED, "connection is closed"));
  }
  if (_stream) {
    return _stream->send(0, nullptr, iData, false);
  }
  return _socket->write(std::move(iData));
}

void ServerConnection::endUpgraded() {
  if (_closed || !_upgraded) {
    return;
  }
  if (_stream) {
    _stream->send(0, nullptr, "", true); // the stream closes when the client ends its side too
  } else {
    close();
  }
}

void ServerConnection::setUpgradedTimeout(const uint64_t iSeconds) {
  if (_closed || !_upgraded) {
    return;
  }
  if (iSeconds == 0) {
    _server->_timeouts->remove(*this);
  } else {
    setTimeout(iSeconds);
  }
}

} /* namespace http */
} /* namespace native */
