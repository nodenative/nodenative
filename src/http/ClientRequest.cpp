#include "native/http/ClientRequest.hpp"
#include "../http2/Session.hpp"
#include "native/async/coroutine.hpp"
#include "native/http/ClientResponse.hpp"
#include "native/http/UrlObject.hpp"
#include "native/tls.hpp"
#if NNATIVE_HTTP3
#include "../http3/Client.hpp"
#endif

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
      _version(HttpVersion::Auto), _verifyPeer(true), _timeoutSeconds(60), _loop(iLoop), _started(false),
      _timedOut(false) {
  _shouldKeepAlive = false; // there is one connection for each request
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

Future<std::shared_ptr<net::Tcp>> ClientRequest::Connect(std::shared_ptr<Loop> iLoop,
                                                         std::shared_ptr<ClientRequest> iRequest,
                                                         std::vector<net::Address> iAddresses) {
  FutureError lastError("No address");
  for (const net::Address &address : iAddresses) {
    std::shared_ptr<net::Tcp> tcp = net::Tcp::Create(iLoop);
    iRequest->_abort = [tcp]() { tcp->close(); };
    try {
      co_await tcp->connect(address.ip, iRequest->_port, address.version);
      tcp->nodelay(true);
      co_return tcp;
    } catch (const FutureError &e) {
      lastError = e;
      tcp->close();
    }
    if (iRequest->_timedOut) {
      break;
    }
  }
  throw lastError;
}

Future<void> ClientRequest::Handshake(std::shared_ptr<Loop> iLoop, std::shared_ptr<net::Socket> iSocket) {
  Promise<void> ready(iLoop);
  // close() reports an error to the callback if it is still waiting
  iSocket->start(
      [ready](const Error &error) mutable {
        if (error) {
          ready.reject(std::string(error.str()));
        } else {
          ready.resolve();
        }
      },
      nullptr);
  return ready.getFuture();
}

Future<std::shared_ptr<ClientResponse>> ClientRequest::sendHttp1(const std::string &iBody) {
  Promise<std::shared_ptr<ClientResponse>> promise(_loop);
  std::shared_ptr<ClientRequest> instance = getInstance();
  std::shared_ptr<bool> finished = std::make_shared<bool>(false);

  auto reject = [promise, finished](const FutureError &error) mutable {
    if (!*finished) {
      *finished = true;
      promise.reject(error);
    }
  };
  std::function<void()> closeSocket = _abort;
  _abort = [closeSocket, reject]() mutable {
    // There are no more callbacks after the socket is closed
    reject(FutureError(UV_ECANCELED, "HTTP request"));
    closeSocket();
  };
  _response->_ignoreBody = _method == "HEAD";
  _socket->setDataCallback([instance, promise, finished, reject](const char *buf, ssize_t len) mutable {
    if (*finished) {
      return;
    }
    ClientResponse &response = *instance->_response;
    if (len < 0) {
      if (len != UV_EOF || !response.finish()) {
        reject(FutureError(static_cast<int>(len), "No response"));
        return;
      }
    } else {
      response.parse(buf, static_cast<size_t>(len));
      if (response.hasParserError()) {
        reject(FutureError("Invalid response: " + response.getErrorName()));
        return;
      }
    }
    if (response.isMessageComplete()) {
      *finished = true;
      promise.resolve(instance->_response);
    }
  });

  _skipLength = _skipBody = iBody.empty() && _method != "POST" && _method != "PUT" && _method != "PATCH";
  _headers.emplace("Host", getAuthority());
  endData(iBody).error(reject);
  return promise.getFuture();
}

Future<std::shared_ptr<ClientResponse>>
ClientRequest::Run(std::shared_ptr<Loop> iLoop, std::shared_ptr<ClientRequest> iRequest, std::string iBody) {
  ClientRequest &self = *iRequest;
  const bool secure = self._schema == "https";
  self._response.reset(new ClientResponse());

  std::weak_ptr<ClientRequest> requestWeak = iRequest;
  std::shared_ptr<Timer> timer = Timer::Create(iLoop, [requestWeak]() {
    if (std::shared_ptr<ClientRequest> request = requestWeak.lock()) {
      request->_timedOut = true;
      if (request->_abort) {
        request->_abort();
      }
    }
  });
  timer->start(self._timeoutSeconds * 1000);
  ScopeExit cleanup{[timer, iRequest]() {
    timer->close();
    if (iRequest->_abort) {
      iRequest->_abort();
      iRequest->_abort = nullptr;
    }
    iRequest->_socket.reset();
  }};

  try {
    const std::vector<net::Address> addresses = co_await net::resolve(iLoop, self._host);

    StreamRequest request;
    request.response = self._response;
    request.body = iBody;
    request.headers = {
        {":method", self._method}, {":scheme", self._schema}, {":authority", self.getAuthority()}, {":path", self._path}};
    for (const auto &header : self._headers) {
      std::string name = header.first;
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
      if (name != "host" && name != "connection" && name != "transfer-encoding") {
        request.headers.emplace_back(name, header.second);
      }
    }
    if (!iBody.empty()) {
      request.headers.emplace_back("content-length", std::to_string(iBody.size()));
    }

    if (self._version == HttpVersion::Http3) {
#if NNATIVE_HTTP3
      if (!secure) {
        throw FutureError("HTTP/3 requires https");
      }
      std::shared_ptr<tls::Context> context = tls::Context::CreateClient({"h3"}, self._verifyPeer, self._caFile);
      for (size_t i = 0;; ++i) {
        try {
          std::shared_ptr<http3::Client> client =
              http3::Client::Create(iLoop, addresses[i], self._port, self._host, context);
          self._abort = [client]() { client->close(); };
          co_return co_await client->request(request);
        } catch (const FutureError &e) {
          // Nothing was sent if the port is not open, so it is safe to try other address
          if (e.error.code() != UV_ECONNREFUSED || i + 1 == addresses.size()) {
            throw;
          }
        }
        self._abort();
      }
#else
      throw FutureError("HTTP/3 support is not compiled, see NNATIVE_HTTP3");
#endif
    }

    std::shared_ptr<net::Tcp> tcp = co_await Connect(iLoop, iRequest, addresses);
    bool useHttp2 = self._version == HttpVersion::Http2;
    if (secure) {
      std::vector<std::string> alpn;
      if (self._version != HttpVersion::Http1) {
        alpn.push_back("h2");
      }
      if (!useHttp2) {
        alpn.push_back("http/1.1");
      }
      self._socket =
          tls::CreateClientSocket(tcp, tls::Context::CreateClient(alpn, self._verifyPeer, self._caFile), self._host);
    } else {
      self._socket = net::Socket::Create(tcp);
    }
    std::shared_ptr<net::Socket> socket = self._socket;
    self._abort = [socket]() { socket->close(); };
    co_await Handshake(iLoop, socket);

    if (secure) {
      const bool negotiated = socket->getProtocol() == "h2";
      if (useHttp2 && !negotiated) {
        throw FutureError("The server doesn't support HTTP/2");
      }
      useHttp2 = negotiated;
    }
    if (useHttp2) {
      std::shared_ptr<http2::Session> session = http2::Session::CreateClient(socket, iLoop);
      self._abort = [session]() { session->close(); };
      session->start();
      co_return co_await session->request(request);
    }
    co_return co_await self.sendHttp1(iBody);
  } catch (...) {
    if (self._timedOut) {
      throw FutureError(UV_ETIMEDOUT, "HTTP request");
    }
    throw;
  }
}

} /* namespace http */
} /* namespace native */
