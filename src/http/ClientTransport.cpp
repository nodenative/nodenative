#include "ClientTransport.hpp"
#include "../http2/Session.hpp"
#include "native/async/coroutine.hpp"
#if NNATIVE_HTTP3
#include "../http3/Client.hpp"
#endif

namespace native {
namespace http {

namespace {

Future<void> handshake(std::shared_ptr<Loop> iLoop, std::shared_ptr<net::Socket> iSocket) {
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

void check(const std::shared_ptr<CancelToken> &iToken) {
  if (iToken->cancelled) {
    throw FutureError(UV_ECANCELED, "HTTP connection");
  }
}

} /* namespace */

std::string ConnectOptions::getKey() const {
  std::string key;
  key.reserve(host.size() + caFile.size() + 16);
  key += secure ? 's' : 'p';
  key += static_cast<char>('0' + static_cast<int>(version));
  key += verifyPeer ? 'v' : 'n';
  key += std::to_string(port);
  key += ' ';
  key += host; // without spaces, it was checked by ClientRequest
  key += ' ';
  key += caFile;
  key += ' ';
  key += certFile;
  key += ' ';
  key += keyFile;
  return key;
}

std::shared_ptr<tls::Context> ConnectOptions::createContext() const {
  if (!secure) {
    return {};
  }
  std::vector<std::string> alpn;
  if (version == HttpVersion::Http3) {
    alpn.push_back("h3");
  } else {
    if (version != HttpVersion::Http1) {
      alpn.push_back("h2");
    }
    if (version != HttpVersion::Http2) {
      alpn.push_back("http/1.1");
    }
  }
  return tls::Context::CreateClient(alpn, verifyPeer, caFile, certFile, keyFile);
}

Future<std::shared_ptr<net::Tcp>> ClientTransport::OpenTcp(std::shared_ptr<Loop> iLoop,
                                                           std::vector<net::Address> iAddresses,
                                                           int iPort,
                                                           std::shared_ptr<CancelToken> iToken) {
  FutureError lastError("No address");
  for (const net::Address &address : iAddresses) {
    std::shared_ptr<net::Tcp> tcp = net::Tcp::Create(iLoop);
    iToken->abort = [tcp]() { tcp->close(); };
    try {
      co_await tcp->connect(address.ip, iPort, address.version);
      check(iToken);
      tcp->nodelay(true);
      co_return tcp;
    } catch (const FutureError &e) {
      lastError = e;
      tcp->close();
    }
    check(iToken);
  }
  throw lastError;
}

Future<std::shared_ptr<ClientTransport>> ClientTransport::Open(std::shared_ptr<Loop> iLoop,
                                                               ConnectOptions iOptions,
                                                               std::shared_ptr<tls::Context> iContext,
                                                               std::shared_ptr<CancelToken> iToken) {
  std::shared_ptr<ClientTransport> transport = std::make_shared<ClientTransport>();
  const std::vector<net::Address> addresses = co_await net::resolve(iLoop, iOptions.host);
  check(iToken);

  if (iOptions.version == HttpVersion::Http3) {
#if NNATIVE_HTTP3
    if (!iOptions.secure) {
      throw FutureError("HTTP/3 requires https");
    }
    for (size_t i = 0;; ++i) {
      std::shared_ptr<http3::Client> client =
          http3::Client::Create(iLoop, addresses[i], iOptions.port, iOptions.host, iContext);
      iToken->abort = [client]() { client->close(); };
      try {
        co_await client->ready();
        check(iToken);
        iToken->abort = nullptr;
        transport->_http3 = client;
        co_return transport;
      } catch (const FutureError &e) {
        client->close();
        // Try other address only if the port is not open
        if (iToken->cancelled || e.error.code() != UV_ECONNREFUSED || i + 1 == addresses.size()) {
          throw;
        }
      }
    }
#else
    throw FutureError("HTTP/3 support is not compiled, see NNATIVE_HTTP3");
#endif
  }

  std::shared_ptr<net::Tcp> tcp = co_await OpenTcp(iLoop, addresses, iOptions.port, iToken);
  std::shared_ptr<net::Socket> socket =
      iOptions.secure ? tls::CreateClientSocket(tcp, iContext, iOptions.host) : net::Socket::Create(tcp);
  iToken->abort = [socket]() { socket->close(); };
  try {
    co_await handshake(iLoop, socket);
    check(iToken);
    bool useHttp2 = iOptions.version == HttpVersion::Http2;
    if (iOptions.secure) {
      const bool negotiated = socket->getProtocol() == "h2";
      if (useHttp2 && !negotiated) {
        throw FutureError("The server doesn't support HTTP/2");
      }
      useHttp2 = negotiated;
    }
    iToken->abort = nullptr;
    if (useHttp2) {
      transport->_http2 = http2::Session::CreateClient(socket, iLoop);
      transport->_http2->start();
    } else {
      transport->_socket = socket;
      transport->waitForRequest();
    }
  } catch (...) {
    socket->close();
    throw;
  }
  co_return transport;
}

bool ClientTransport::isOpen() const {
  if (_closed || !reusable) {
    return false;
  }
  if (_http2) {
    return _http2->isOpen();
  }
#if NNATIVE_HTTP3
  if (_http3) {
    return _http3->isOpen();
  }
#endif
  return true;
}

void ClientTransport::close() {
  if (_closed) {
    return;
  }
  _closed = true;
  if (_socket) {
    _socket->close();
  } else if (_http2) {
    _http2->close();
  }
#if NNATIVE_HTTP3
  else if (_http3) {
    _http3->close();
  }
#endif
}

void ClientTransport::setRef(const bool iRef) {
  if (_socket) {
    _socket->setRef(iRef);
  } else if (_http2) {
    _http2->setRef(iRef);
  }
#if NNATIVE_HTTP3
  else if (_http3) {
    _http3->setRef(iRef);
  }
#endif
}

std::shared_ptr<StreamExchange> ClientTransport::request(const StreamRequest &iRequest) {
#if NNATIVE_HTTP3
  if (_http3) {
    return _http3->request(iRequest);
  }
#endif
  return _http2->request(iRequest);
}

void ClientTransport::waitForRequest() {
  std::weak_ptr<ClientTransport> instanceWeak = shared_from_this();
  _socket->setDataCallback([instanceWeak](const char *, ssize_t) {
    if (std::shared_ptr<ClientTransport> instance = instanceWeak.lock()) {
      instance->close();
    }
  });
}

} /* namespace http */
} /* namespace native */
