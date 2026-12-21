#include "native/http/ClientRequest.hpp"
#include "ClientTransport.hpp"
#include "native/async/coroutine.hpp"
#include "native/http/ClientResponse.hpp"
#include "native/http/UrlObject.hpp"

namespace native {
namespace http {

namespace {

/// Call a function at the end of the scope
struct ScopeExit {
  std::function<void()> callback;
  ~ScopeExit() { callback(); }
};

} /* namespace */

ClientRequest::ClientRequest(std::shared_ptr<Loop> iLoop,
                             const std::string &method,
                             const std::string &schema,
                             const std::string &host,
                             const int port,
                             const std::string &path)
    : _method(method), _schema(schema), _host(host), _port(port), _path(path.empty() ? "/" : path),
      _version(HttpVersion::Auto), _verifyPeer(true), _timeoutSeconds(60), _loop(iLoop),
      _token(std::make_shared<CancelToken>()), _started(false), _received(false) {
  if (_schema != "http" && _schema != "https") {
    throw Exception("Unsupported schema " + _schema);
  }
  // The parts come from user and they are sent as text
  for (const std::string &part : {_method, _host, _path}) {
    for (const unsigned char c : part) {
      if (c <= ' ' || c == 0x7f) {
        throw Exception("Invalid character in request");
      }
    }
  }
}

ClientRequest::~ClientRequest() {}

std::shared_ptr<ClientRequest>
ClientRequest::Create(std::shared_ptr<Loop> iLoop, const std::string &method, const std::string &uri) {
  UrlObject url;
  url.parse(uri);
  const std::string path = url.path() + (url.hasQuery() ? "?" + url.query() : "");
  return std::shared_ptr<ClientRequest>(
      new ClientRequest(iLoop, method, url.schema(), url.host(), url.port(), path));
}

std::shared_ptr<ClientRequest> ClientRequest::Create(std::shared_ptr<Loop> iLoop,
                                                     const std::string &method,
                                                     const std::string &host,
                                                     const int &port,
                                                     const std::string &path) {
  return std::shared_ptr<ClientRequest>(new ClientRequest(iLoop, method, "http", host, port, path));
}

void ClientRequest::setHeaderFirstLine(std::string &ioMessageRaw) const {
  ioMessageRaw += _method + " " + _path + " " + getHttpVersionString() + "\r\n";
}

std::string ClientRequest::getAuthority() const {
  std::string result = _host.find(':') == std::string::npos ? _host : "[" + _host + "]";
  if (_port != (_schema == "https" ? 443 : 80)) {
    result += ":" + std::to_string(_port);
  }
  return result;
}

Future<void> ClientRequest::sendData(const std::string &str) { return _socket->write(str); }

Future<std::shared_ptr<ClientResponse>> ClientRequest::end(const std::string &data) {
  NNATIVE_ASSERT(!_started);
  _started = true;
  return Run(_loop, getInstance(), data);
}

bool ClientRequest::canRepeat() const {
  if (_stream && _stream->isRefused()) {
    return true;
  }
  for (const char *method : {"GET", "HEAD", "PUT", "DELETE", "OPTIONS", "TRACE"}) {
    if (_method == method) {
      return !_received;
    }
  }
  return false;
}

Future<std::shared_ptr<ClientResponse>> ClientRequest::sendHttp1(std::shared_ptr<ClientTransport> iTransport,
                                                                 const std::string &iBody) {
  Promise<std::shared_ptr<ClientResponse>> promise(_loop);
  std::shared_ptr<ClientRequest> instance = getInstance();
  std::shared_ptr<bool> finished = std::make_shared<bool>(false);
  _socket = iTransport->getSocket();
  // The connection can be used again only after everything is sent and received
  iTransport->reusable = false;

  auto reject = [promise, finished](const FutureError &error) mutable {
    if (!*finished) {
      *finished = true;
      promise.reject(error);
    }
  };
  _token->abort = [iTransport, reject]() mutable {
    // There are no more callbacks after the socket is closed
    reject(FutureError(UV_ECANCELED, "HTTP request"));
    iTransport->close();
  };

  _headerSent = _sent = _last = _chunkedEncoding = false; // it may be sent again
  _shouldKeepAlive = _agent != nullptr;
  _skipLength = _skipBody = iBody.empty() && _method != "POST" && _method != "PUT" && _method != "PATCH";
  _headers.emplace("Host", getAuthority());
  _response->_ignoreBody = _method == "HEAD";

  std::shared_ptr<bool> sent = std::make_shared<bool>(false);
  _socket->setDataCallback([instance, iTransport, promise, finished, sent, reject](const char *buf, ssize_t len) mutable {
    if (*finished) {
      iTransport->reusable = false;
      return;
    }
    ClientResponse &response = *instance->_response;
    size_t used = 0;
    if (len < 0) {
      if (len != UV_EOF || !response.finish()) {
        reject(FutureError(static_cast<int>(len), "No response"));
        return;
      }
    } else {
      instance->_received = true;
      used = response.parse(buf, static_cast<size_t>(len));
      if (response.hasParserError()) {
        reject(FutureError("Invalid response: " + response.getErrorName()));
        return;
      }
    }
    if (response.isMessageComplete()) {
      *finished = true;
      iTransport->reusable = instance->_shouldKeepAlive && response.shouldKeepAlive() && !response.isUpgrade() && *sent &&
                             len > 0 && used == static_cast<size_t>(len);
      if (iTransport->reusable) {
        // Node.js and Apache tell when they close the connection
        const std::string &keepAlive = response.getHeader("Keep-Alive");
        const size_t pos = keepAlive.find("timeout=");
        if (pos != std::string::npos) {
          const unsigned long seconds = std::strtoul(keepAlive.c_str() + pos + 8, nullptr, 10);
          iTransport->idleLimit = seconds > 1 ? std::min(seconds - 1, 86400ul) * 1000 : 0;
        }
      }
      promise.resolve(instance->_response);
    }
  });

  Future<void> written = endData(iBody);
  const std::shared_ptr<FutureShared<void>> ready = written.getFutureShared();
  if (ready->isReady() && ready->getError() == nullptr) {
    *sent = true;
  } else {
    written.then([sent]() { *sent = true; }).error(reject);
  }
  return promise.getFuture();
}

Future<std::shared_ptr<ClientResponse>> ClientRequest::sendStream(std::shared_ptr<ClientTransport> iTransport,
                                                                  const std::string &iBody) {
  StreamRequest request;
  request.response = _response;
  request.body = iBody;
  request.headers = {{":method", _method}, {":scheme", _schema}, {":authority", getAuthority()}, {":path", _path}};
  bool hasLength = false;
  for (const auto &header : _headers) {
    std::string name = header.first;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
    if (name != "host" && name != "connection" && name != "transfer-encoding") {
      hasLength = hasLength || name == "content-length";
      request.headers.emplace_back(std::move(name), header.second);
    }
  }
  if (!iBody.empty() && !hasLength) {
    request.headers.emplace_back("content-length", std::to_string(iBody.size()));
  }

  std::shared_ptr<StreamExchange> exchange = iTransport->request(request);
  _token->abort = [iTransport, exchange]() {
    // The server may be unreachable, so don't send there other requests
    iTransport->reusable = false;
    exchange->cancel(FutureError(UV_ECANCELED, "HTTP request"));
  };
  _stream = exchange;
  return exchange->getResponse();
}

Future<std::shared_ptr<ClientResponse>> ClientRequest::send(std::shared_ptr<ClientTransport> iTransport,
                                                            const std::string &iBody) {
  return iTransport->isMultiplexed() ? sendStream(iTransport, iBody) : sendHttp1(iTransport, iBody);
}

void ClientRequest::abort() {
  _token->aborted = true;
  _token->cancel();
}

Future<std::shared_ptr<ClientResponse>>
ClientRequest::Run(std::shared_ptr<Loop> iLoop, std::shared_ptr<ClientRequest> iRequest, std::string iBody) {
  ClientRequest &self = *iRequest;
  const std::shared_ptr<Agent> agent = self._agent;
  const std::shared_ptr<CancelToken> token = self._token;
  const ConnectOptions options = {self._host,       self._port,   self._schema == "https", self._version,
                                  self._verifyPeer, self._caFile, self._certFile,          self._keyFile};

  std::shared_ptr<Timer> timer = agent ? agent->takeTimer() : Timer::Create(iLoop);
  timer->onTimeout([token]() { token->cancel(); });
  // Repeat is set only because Timer closes itself otherwise
  timer->start(self._timeoutSeconds * 1000, self._timeoutSeconds * 1000);
  ScopeExit cleanup{[&]() {
    token->abort = nullptr;
    self._socket.reset();
    self._stream.reset();
    agent ? agent->giveTimer(timer) : static_cast<void>(timer->close());
  }};

  try {
    while (true) {
      std::shared_ptr<ClientTransport> transport = agent ? agent->find(options) : nullptr;
      const bool reused = transport != nullptr;
      if (!transport) {
        transport = co_await (agent ? agent->connect(options, token)
                                    : ClientTransport::Open(iLoop, options, options.createContext(), token));
      }
      ScopeExit release{[&]() { agent ? agent->release(transport) : transport->close(); }};
      if (token->cancelled) {
        throw FutureError(UV_ECANCELED, "HTTP request");
      }

      self._received = false;
      self._stream.reset();
      self._response.reset(new ClientResponse());
      try {
        co_return co_await self.send(transport, iBody);
      } catch (const FutureError &) {
        self._received = self._received || self._response->getStatusCode() != 0;
        // The server may close an unused connection at any time, even when the request is on the way
        if (token->cancelled || !reused || transport->isOpen() || !self.canRepeat()) {
          throw;
        }
      }
    }
  } catch (...) {
    if (token->cancelled) {
      throw FutureError(token->aborted ? UV_ECANCELED : UV_ETIMEDOUT, "HTTP request");
    }
    throw;
  }
}

} /* namespace http */
} /* namespace native */
