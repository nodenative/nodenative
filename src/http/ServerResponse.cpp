#include "native/http/ServerResponse.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerConnection.hpp"
#include "native/http/ServerRequest.hpp"

namespace native {
namespace http {

ServerResponse::ServerResponse(std::shared_ptr<ServerConnection> connection)
    : OutgoingMessage(connection->getRequest()), _statusCode(200), _connection(connection) {
  const ServerRequest &request = connection->getRequest();
  _headers["Content-Type"] = "text/html";
  _shouldKeepAlive = request.shouldKeepAlive();
  const bool secure = connection->_stream ? request.getHttpMajor() == 2 : connection->_socket->isSecure();
  if (secure && !connection->_server->getAltSvc().empty()) {
    _headers["Alt-Svc"] = connection->_server->getAltSvc();
  }
}

ServerResponse::~ServerResponse() {}

void ServerResponse::setHeaderFirstLine(std::string &ioMessageRaw) const {
  ioMessageRaw += getHttpVersionString() + " " + std::to_string(_statusCode) + " " + GetStatusText(_statusCode) + "\r\n";
}

void ServerResponse::setStatus(int status_code) { _statusCode = status_code; }

Future<void> ServerResponse::sendData(const std::string &str) {
  std::shared_ptr<ServerConnection> connection = _connection.lock();
  NNATIVE_ASSERT(connection);
  if (connection->_closed) {
    return Promise<void>::Reject(connection->_server->getLoop(), FutureError(UV_ECANCELED, "Connection is closed"));
  }
  return connection->_socket->write(str);
}

Future<void> ServerResponse::writeData(const std::string &data) {
  std::shared_ptr<ServerConnection> connection = _connection.lock();
  NNATIVE_ASSERT(connection);
  const ServerRequest &request = connection->getRequest();

  _skipLength = _statusCode / 100 == 1 || _statusCode == 204 || _statusCode == 304;
  _skipBody = _skipLength || (request.isHeaderComplete() && request.isMethodHEAD());
  if (!connection->_stream) {
    return OutgoingMessage::writeData(data);
  }

  NNATIVE_ASSERT(!_sent);
  if (connection->_closed) {
    return Promise<void>::Reject(connection->_server->getLoop(), FutureError(UV_ECANCELED, "Stream is closed"));
  }
  const bool first = !_headerSent;
  if (first) {
    prepareHeaders(data);
    _headerSent = true;
  }
  return connection->_stream->send(_statusCode, first ? &_headers : nullptr, _skipBody ? std::string() : data, _last);
}

Future<void> ServerResponse::endData(const std::string &data) {
  std::shared_ptr<ServerConnection> connection = _connection.lock();
  NNATIVE_ASSERT(connection);

  Future<void> sent = OutgoingMessage::endData(data);
  const std::shared_ptr<FutureShared<void>> shared = sent.getFutureShared();
  if (shared->isReady() && shared->getError() == nullptr) {
    connection->responseSent();
    return sent;
  }
  return sent
      .then([connection]() { connection->responseSent(); })
      .error([connection](const FutureError &err) {
        NNATIVE_DEBUG("Response was not sent: " << err.message());
        connection->close();
      });
}

} /* namespace http */
} /* namespace native */
