#include "StreamExchange.hpp"

#include <cstring>

namespace native {
namespace http {

StreamExchange::StreamExchange(std::shared_ptr<Loop> iLoop, std::weak_ptr<StreamSession> iSession, const int64_t iId)
    : _loop(iLoop), _session(iSession), _id(iId), _failed(false), _complete(false), _outOffset(0), _last(false),
      _retainedAcknowledged(0) {}

std::shared_ptr<StreamExchange> StreamExchange::CreateServer(std::shared_ptr<Server> iServer,
                                                             std::weak_ptr<StreamSession> iSession,
                                                             const int64_t iId,
                                                             const unsigned short iHttpMajor) {
  std::shared_ptr<StreamExchange> instance(new StreamExchange(iServer->getLoop(), iSession, iId));
  instance->_connection = ServerConnection::Create(iServer, instance);
  instance->_connection->getRequest().setHttpVersion(iHttpMajor, 0);
  return instance;
}

std::shared_ptr<StreamExchange> StreamExchange::CreateClient(std::shared_ptr<Loop> iLoop,
                                                             std::weak_ptr<StreamSession> iSession,
                                                             const StreamRequest &iRequest,
                                                             const unsigned short iHttpMajor) {
  std::shared_ptr<StreamExchange> instance(new StreamExchange(iLoop, iSession, -1));
  instance->_response = iRequest.response;
  static_cast<IncomingMessage &>(*instance->_response).setHttpVersion(iHttpMajor, 0);
  instance->_responsePromise.emplace(iLoop);
  instance->_out = iRequest.body;
  instance->_last = !iRequest.open;
  instance->_open = iRequest.open;
  return instance;
}

void StreamExchange::startTimeout() {
  if (_connection && !_complete && !_failed) {
    _connection->setTimeout(_connection->getServer()->getIdleConnectionTimeoutSeconds());
  }
}

IncomingMessage *StreamExchange::getMessage() {
  if (_connection) {
    return &_connection->getRequest();
  }
  return _response.get();
}

void StreamExchange::onHeader(const std::string &iName, const std::string &iValue) {
  IncomingMessage *message = getMessage();
  // The headers received after the complete ones are trailers, which are ignored
  if (message != nullptr && !_failed && !message->isHeaderComplete()) {
    _failed = !message->addHeader(iName, iValue);
  }
}

void StreamExchange::onHeadersComplete() {
  IncomingMessage *message = getMessage();
  if (message == nullptr || message->isHeaderComplete()) {
    return;
  }
  if (_response && message->getStatusCode() / 100 == 1) {
    return; // informational, the final headers come after
  }
  message->completeHeaders();
  if (_failed) {
    if (_connection) {
      _connection->sendError(message->getStatusOnError() != 0 ? message->getStatusOnError() : 400);
    } else {
      reset();
    }
    return;
  }
  if (_open && _response) {
    // The response of an open request: what follows is the other protocol
    _answered = true;
    _responsePromise->resolve(_response);
    return;
  }
  if (_connection && message->isExtendedConnect()) {
    // The stream stays open for the other protocol: the handler runs now
    _extended = true;
    message->completeMessage();
    std::shared_ptr<ServerConnection> connection = _connection;
    connection->processRequest();
  }
}

void StreamExchange::onBody(const char *buf, size_t len) {
  if (_answered) {
    if (_sinkData) {
      _sinkData(buf, len);
    } else {
      _early.append(buf, len);
    }
    return;
  }
  if (_connection && _connection->isUpgraded()) {
    std::shared_ptr<ServerConnection> connection = _connection;
    connection->onUpgradedData(buf, len);
    return;
  }
  IncomingMessage *message = getMessage();
  if (message == nullptr || _failed) {
    return;
  }
  if (!message->appendBody(buf, len)) {
    _failed = true;
    if (_connection) {
      _connection->sendError(message->getStatusOnError());
    } else {
      reset();
    }
  }
}

void StreamExchange::onComplete() {
  if (_answered) {
    _ended = true;
    if (std::function<void()> end = std::move(_sinkEnd)) {
      _sinkEnd = nullptr;
      end();
    }
    return;
  }
  if (_extended) {
    // The client ended its side of the other protocol
    if (_connection && _connection->isUpgraded()) {
      std::shared_ptr<ServerConnection> connection = _connection;
      connection->onUpgradedEnd();
    }
    return;
  }
  IncomingMessage *message = getMessage();
  if (message == nullptr || _failed || _complete) {
    return;
  }
  _complete = true;
  message->completeMessage();
  if (_connection) {
    std::shared_ptr<ServerConnection> connection = _connection;
    connection->processRequest();
  } else {
    _responsePromise->resolve(_response);
  }
}

void StreamExchange::onClosed(const FutureError &iError) {
  std::vector<Promise<void>> promises;
  promises.swap(_sentPromises);
  for (Promise<void> &promise : promises) {
    promise.reject(iError);
  }
  if (_connection) {
    std::shared_ptr<ServerConnection> connection = std::move(_connection);
    _connection.reset();
    connection->notifyClosed();
  }
  if (_answered) {
    _ended = true;
    _sinkData = nullptr;
    if (std::function<void()> end = std::move(_sinkEnd)) {
      _sinkEnd = nullptr;
      end();
    }
  } else if (_responsePromise && !_complete) {
    _complete = true;
    _responsePromise->reject(iError);
  }
}

void StreamExchange::setDataSink(std::function<void(const char *, size_t)> iData, std::function<void()> iEnd) {
  if (!_early.empty()) {
    std::string early = std::move(_early);
    _early.clear();
    iData(early.data(), early.size());
  }
  if (_ended) {
    iEnd(); // before the sink was set
    return;
  }
  _sinkData = std::move(iData);
  _sinkEnd = std::move(iEnd);
}

Future<void> StreamExchange::write(std::string iData, bool iLast) {
  std::shared_ptr<StreamSession> session = _session.lock();
  if (!session || !_open || _last) {
    return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "Stream is closed"));
  }
  _out += iData;
  _last = iLast;
  Promise<void> promise(_loop);
  if (_out.empty()) {
    promise.resolve();
  } else {
    _sentPromises.push_back(promise);
  }
  session->resume(*this);
  return promise.getFuture();
}

void StreamExchange::cancel(const FutureError &iError) {
  if (_complete) {
    return;
  }
  _failed = true; // ignore what is still received
  onClosed(iError);
  reset();
}

void StreamExchange::resolveSent() {
  std::vector<Promise<void>> promises;
  promises.swap(_sentPromises);
  for (Promise<void> &promise : promises) {
    promise.resolve();
  }
}

size_t StreamExchange::read(uint8_t *buf, const size_t len) {
  const size_t size = std::min(len, _out.size() - _outOffset);
  std::memcpy(buf, _out.data() + _outOffset, size);
  _outOffset += size;
  if (_outOffset == _out.size()) {
    _out.clear();
    _outOffset = 0;
    resolveSent();
  }
  return size;
}

const std::string &StreamExchange::retain() {
  _retained.push_back(std::move(_out));
  _out.clear();
  return _retained.back();
}

void StreamExchange::acknowledge(size_t iSize) {
  _retainedAcknowledged += iSize;
  while (!_retained.empty() && _retainedAcknowledged >= _retained.front().size()) {
    _retainedAcknowledged -= _retained.front().size();
    _retained.pop_front();
  }
  if (_retained.empty() && _out.empty()) {
    resolveSent();
  }
}

Future<void>
StreamExchange::send(const int iStatus, const Headers *iHeaders, const std::string &iBody, const bool iLast) {
  std::shared_ptr<StreamSession> session = _session.lock();
  if (!session || !_connection) {
    return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "Stream is closed"));
  }

  _out += iBody;
  _last = iLast;
  Promise<void> promise(_loop);
  if (_out.empty()) {
    promise.resolve();
  } else {
    _sentPromises.push_back(promise);
  }

  if (iHeaders != nullptr) {
    HeaderList headers;
    headers.emplace_back(":status", std::to_string(iStatus));
    for (const auto &header : *iHeaders) {
      std::string name = header.first;
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
      // These headers are only for HTTP/1.x
      if (name != "connection" && name != "keep-alive" && name != "transfer-encoding" && name != "upgrade" &&
          name != "proxy-connection") {
        headers.emplace_back(std::move(name), header.second);
      }
    }
    session->submitResponse(*this, headers, !_out.empty() || !_last);
  } else {
    session->resume(*this);
  }
  return promise.getFuture();
}

void StreamExchange::reset() {
  if (std::shared_ptr<StreamSession> session = _session.lock()) {
    session->resetStream(*this);
  }
}

} /* namespace http */
} /* namespace native */
