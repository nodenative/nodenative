#include "native/http/WebSocket.hpp"
#include "ClientTransport.hpp"
#include "StreamExchange.hpp"
#include "native/crypto/utils.hpp"
#include "native/http/ClientResponse.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerConnection.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"
#include "native/http/UrlObject.hpp"
#include "native/text.hpp"

#include <openssl/evp.h>
#include <openssl/rand.h>

#include <cstring>

namespace native {
namespace http {

/// What carries the frames: the connection of a server, the socket of a client, or a stream of HTTP/2 or HTTP/3
class WebSocket::Transport {
public:
  virtual ~Transport() = default;
  virtual Future<void> write(std::string iData) = 0;
  /// The end of what this side sends, after the writes before it
  virtual void end() = 0;
  /// Closes at once
  virtual void abort() = 0;
  /// abort() after iSeconds, unless called again; 0 for never
  virtual void setDeadline(uint64_t iSeconds) = 0;
};

namespace {

const std::string_view Guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string acceptKey(std::string_view iKey) {
  const std::string text = std::string(iKey) + std::string(Guid);
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int size = 0;
  EVP_Digest(text.data(), text.size(), digest, &size, EVP_sha1(), nullptr);
  return crypto::base64Encode(std::string_view(reinterpret_cast<const char *>(digest), size));
}

/// A list of tokens (Connection, Upgrade, Sec-WebSocket-Protocol) has the token, case ignored
bool hasToken(std::string_view iList, std::string_view iToken) {
  while (!iList.empty()) {
    const size_t comma = std::min(iList.find(','), iList.size());
    std::string_view item = iList.substr(0, comma);
    while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) {
      item.remove_prefix(1);
    }
    while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) {
      item.remove_suffix(1);
    }
    if (item.size() == iToken.size() && std::equal(item.begin(), item.end(), iToken.begin(), [](char a, char b) {
          return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b));
        })) {
      return true;
    }
    iList.remove_prefix(std::min(comma + 1, iList.size()));
  }
  return false;
}

/// The first protocol the client offers that the server accepts
std::string chooseProtocol(std::string_view iOffered, const std::vector<std::string> &iAccepted) {
  while (!iOffered.empty()) {
    const size_t comma = std::min(iOffered.find(','), iOffered.size());
    std::string_view item = iOffered.substr(0, comma);
    while (!item.empty() && item.front() == ' ') {
      item.remove_prefix(1);
    }
    while (!item.empty() && item.back() == ' ') {
      item.remove_suffix(1);
    }
    for (const std::string &accepted : iAccepted) {
      if (accepted == item) {
        return accepted;
      }
    }
    iOffered.remove_prefix(std::min(comma + 1, iOffered.size()));
  }
  return {};
}

/// A code that a close frame may have (RFC 6455 7.4)
bool isValidCloseCode(uint16_t iCode) {
  return (iCode >= 1000 && iCode <= 1003) || (iCode >= 1007 && iCode <= 1014) || (iCode >= 3000 && iCode <= 4999);
}

void unmask(char *ioData, size_t iSize, const uint8_t *iMask, const char *iFrom) {
  uint64_t mask8 = 0;
  for (int i = 0; i < 8; ++i) {
    mask8 |= uint64_t(iMask[i % 4]) << (8 * i);
  }
  size_t i = 0;
  for (; i + 8 <= iSize; i += 8) {
    uint64_t word;
    std::memcpy(&word, iFrom + i, 8);
    word ^= mask8; // little or big endian: byte k of the word is byte k of memory
    std::memcpy(ioData + i, &word, 8);
  }
  for (; i < iSize; ++i) {
    ioData[i] = static_cast<char>(iFrom[i] ^ static_cast<char>(iMask[i % 4]));
  }
}

/// Closes a timer of a deadline while the loop runs: a handle closed after the loop ended keeps the loop forever
void closeTimer(std::shared_ptr<Timer> &ioTimer) {
  if (ioTimer) {
    ioTimer->close();
    ioTimer.reset();
  }
}

class ServerTransport : public WebSocket::Transport {
public:
  explicit ServerTransport(std::shared_ptr<ServerConnection> iConnection)
      : _connection(iConnection), _last(Promise<void>::Resolve(iConnection->getServer()->getLoop())) {}
  Future<void> write(std::string iData) override {
    _last = _connection->writeUpgraded(std::move(iData));
    return _last;
  }
  void end() override {
    // HTTP/1.1 closes the socket: after the last frame
    std::shared_ptr<ServerConnection> connection = _connection;
    _last.then([connection]() { connection->endUpgraded(); }).error([connection](const FutureError &) {
      connection->close();
    });
  }
  void abort() override { _connection->close(); }
  void setDeadline(uint64_t iSeconds) override { _connection->setUpgradedTimeout(iSeconds); }

private:
  std::shared_ptr<ServerConnection> _connection;
  Future<void> _last;
};

/// HTTP/1.1 of a client: the socket
class SocketTransport : public WebSocket::Transport {
public:
  SocketTransport(std::shared_ptr<Loop> iLoop, std::shared_ptr<ClientTransport> iTransport)
      : _loop(iLoop), _transport(iTransport) {}
  ~SocketTransport() override { closeTimer(_timer); }
  Future<void> write(std::string iData) override {
    if (_ended) {
      return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "WebSocket is closed"));
    }
    _last = _transport->getSocket()->write(std::move(iData));
    return _last;
  }
  void end() override {
    if (!_ended) {
      _ended = true;
      std::shared_ptr<ClientTransport> transport = _transport;
      _last.then([transport]() { transport->close(); }).error([transport](const FutureError &) { transport->close(); });
    }
  }
  void abort() override {
    _ended = true;
    _transport->close();
  }
  void setDeadline(uint64_t iSeconds) override {
    if (iSeconds == 0) {
      closeTimer(_timer);
      return;
    }
    if (!_timer) {
      std::weak_ptr<ClientTransport> weak = _transport;
      _timer = Timer::Create(_loop, [weak]() {
        if (std::shared_ptr<ClientTransport> transport = weak.lock()) {
          transport->close();
        }
      });
    }
    // Repeat only because Timer closes itself without it
    _timer->start(iSeconds * 1000, iSeconds * 1000);
  }

private:
  std::shared_ptr<Loop> _loop;
  std::shared_ptr<ClientTransport> _transport;
  std::shared_ptr<Timer> _timer;
  Future<void> _last = Promise<void>::Resolve(_loop);
  bool _ended = false;
};

/// HTTP/2 or HTTP/3 of a client: a stream of the connection
class StreamTransport : public WebSocket::Transport {
public:
  StreamTransport(std::shared_ptr<Loop> iLoop,
                  std::shared_ptr<ClientTransport> iTransport,
                  std::shared_ptr<StreamExchange> iExchange)
      : _loop(iLoop), _ends(std::make_shared<Ends>(iTransport)), _exchange(iExchange) {}
  ~StreamTransport() override {
    _ends->release();
    closeTimer(_ends->timer);
  }
  /// To call when the server ended its side of the stream
  std::function<void()> serverEnded() const {
    return [ends = _ends]() {
      ends->server = true;
      ends->check();
    };
  }
  Future<void> write(std::string iData) override { return _exchange->write(std::move(iData), false); }
  void end() override {
    _exchange->write("", true);
    _ends->client = true;
    _ends->check();
    if (_ends->held) {
      setDeadline(5); // a server that doesn't end the stream
    }
  }
  void abort() override { _exchange->cancel(FutureError(UV_ECANCELED, "WebSocket")); }
  void setDeadline(uint64_t iSeconds) override {
    std::shared_ptr<Timer> &timer = _ends->timer;
    if (iSeconds == 0 || !_ends->held) {
      closeTimer(timer);
      return;
    }
    if (!timer) {
      std::weak_ptr<StreamExchange> weak = _exchange;
      timer = Timer::Create(_loop, [weak]() {
        if (std::shared_ptr<StreamExchange> exchange = weak.lock()) {
          exchange->cancel(FutureError(UV_ETIMEDOUT, "WebSocket"));
        }
      });
    }
    timer->start(iSeconds * 1000, iSeconds * 1000);
  }

private:
  /// The connection is the WebSocket's own: closed once both sides ended the stream, even if the WebSocket is kept
  struct Ends {
    explicit Ends(std::shared_ptr<ClientTransport> iTransport) : transport(iTransport) {}
    std::shared_ptr<ClientTransport> transport;
    std::shared_ptr<Timer> timer; // the deadline
    bool held = true;
    bool client = false;
    bool server = false;
    void check() {
      if (client && server) {
        release();
      }
    }
    void release() {
      if (held) {
        held = false;
        closeTimer(timer);
        if (--transport->active == 0) {
          transport->close();
        }
      }
    }
  };

  std::shared_ptr<Loop> _loop;
  std::shared_ptr<Ends> _ends;
  std::shared_ptr<StreamExchange> _exchange;
};

/// The answer of a server to the handshake of HTTP/1.1: its status and headers, after "\r\n\r\n"
struct Http1Answer {
  int status = 0;
  Headers headers;
};

bool parseAnswer(std::string_view iHead, Http1Answer &oAnswer) {
  size_t end = iHead.find("\r\n");
  const std::string_view line = iHead.substr(0, end);
  if (!line.starts_with("HTTP/1.1 ") || line.size() < 12) {
    return false;
  }
  oAnswer.status = std::atoi(std::string(line.substr(9, 3)).c_str());
  while (end != std::string_view::npos && end + 2 < iHead.size()) {
    const size_t start = end + 2;
    end = iHead.find("\r\n", start);
    const std::string_view header = iHead.substr(start, end == std::string_view::npos ? end : end - start);
    const size_t colon = header.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    std::string_view value = header.substr(colon + 1);
    while (!value.empty() && value.front() == ' ') {
      value.remove_prefix(1);
    }
    oAnswer.headers[std::string(header.substr(0, colon))] = std::string(value);
  }
  return true;
}

std::string headerOf(const Headers &iHeaders, const std::string &iName) {
  const auto found = iHeaders.find(iName);
  return found == iHeaders.end() ? std::string() : found->second;
}

} /* namespace */

bool isValidUtf8(std::string_view iText) {
  const auto *p = reinterpret_cast<const unsigned char *>(iText.data());
  const auto *end = p + iText.size();
  while (p < end) {
    // ASCII, 8 bytes at a time
    while (end - p >= 8) {
      uint64_t word;
      std::memcpy(&word, p, 8);
      if ((word & 0x8080808080808080ULL) != 0) {
        break;
      }
      p += 8;
    }
    if (p == end) {
      break;
    }
    const unsigned char c = *p;
    if (c < 0x80) {
      ++p;
      continue;
    }
    size_t size;
    uint32_t point;
    if (c >= 0xc2 && c <= 0xdf) {
      size = 2;
      point = c & 0x1f;
    } else if (c >= 0xe0 && c <= 0xef) {
      size = 3;
      point = c & 0x0f;
    } else if (c >= 0xf0 && c <= 0xf4) {
      size = 4;
      point = c & 0x07;
    } else {
      return false;
    }
    if (static_cast<size_t>(end - p) < size) {
      return false;
    }
    for (size_t i = 1; i < size; ++i) {
      if ((p[i] & 0xc0) != 0x80) {
        return false;
      }
      point = (point << 6) | (p[i] & 0x3f);
    }
    if ((size == 3 && (point < 0x800 || (point >= 0xd800 && point <= 0xdfff))) ||
        (size == 4 && (point < 0x10000 || point > 0x10ffff))) {
      return false;
    }
    p += size;
  }
  return true;
}

WebSocket::WebSocket(std::shared_ptr<Loop> iLoop, bool iClient, const WebSocketOptions &iOptions)
    : _loop(iLoop), _client(iClient), _options(iOptions), _closed(iLoop) {}

WebSocket::~WebSocket() = default;

bool WebSocket::IsRequest(const ServerRequest &iRequest) {
  return iRequest.getMethod() == HTTP_GET && hasToken(iRequest.getHeader("Upgrade"), "websocket");
}

std::shared_ptr<WebSocket> WebSocket::Accept(std::shared_ptr<ServerConnection> iConnection,
                                             const WebSocketOptions &iOptions) {
  ServerRequest &request = iConnection->getRequest();
  ServerResponse &response = iConnection->getResponse();
  if (iConnection->isClosed() || iConnection->isUpgraded() || response.isHeaderSent()) {
    return nullptr;
  }
  const bool stream = request.getHttpMajor() >= 2;
  const auto refuse = [&](int iStatus) -> std::shared_ptr<WebSocket> {
    response.setStatus(iStatus);
    if (iStatus == 426) {
      response.setHeader("Sec-WebSocket-Version", "13");
    }
    response.end();
    return nullptr;
  };
  if (!IsRequest(request) ||
      (stream ? !request.isExtendedConnect()
              : request.getHttpMinor() < 1 || !hasToken(request.getHeader("Connection"), "upgrade"))) {
    return refuse(400);
  }
  if (request.getHeader("Sec-WebSocket-Version") != "13") {
    return refuse(426);
  }
  Headers headers;
  if (!stream) {
    // HTTP/2 and HTTP/3 don't have the key: their streams can't be confused with another protocol
    const std::string key = request.getHeader("Sec-WebSocket-Key");
    std::string decoded;
    if (!crypto::base64Decode(key, decoded) || decoded.size() != 16) {
      return refuse(400);
    }
    headers["Upgrade"] = "websocket";
    headers["Sec-WebSocket-Accept"] = acceptKey(key);
  }
  std::shared_ptr<WebSocket> socket(new WebSocket(iConnection->getServer()->getLoop(), false, iOptions));
  socket->_connection = iConnection;
  socket->_protocol = chooseProtocol(request.getHeader("Sec-WebSocket-Protocol"), iOptions.protocols);
  if (!socket->_protocol.empty()) {
    headers["Sec-WebSocket-Protocol"] = socket->_protocol;
  }
  // The connection keeps the WebSocket until it is closed: its callbacks are cleared then
  iConnection->upgrade(
      headers, [socket](const char *iData, size_t iSize) { socket->onData(iData, iSize); },
      [socket]() { socket->onEnd(); });
  std::weak_ptr<WebSocket> weak = socket;
  iConnection->onClose([weak]() {
    if (std::shared_ptr<WebSocket> socket = weak.lock()) {
      socket->onEnd();
    }
  });
  socket->start(std::make_unique<ServerTransport>(iConnection));
  return socket;
}

Future<std::shared_ptr<WebSocket>>
WebSocket::Connect(std::shared_ptr<Loop> iLoop, const std::string &iUrl, WebSocketClientOptions iOptions) {
  UrlObject url;
  url.parse(iUrl);
  const std::string schema = url.schema();
  const bool secure = schema == "wss" || schema == "https";
  if (!secure && schema != "ws" && schema != "http") {
    return Promise<std::shared_ptr<WebSocket>>::Reject(iLoop, FutureError("WebSocket: unsupported schema " + schema));
  }
  if (!secure && iOptions.version == HttpVersion::Http3) {
    return Promise<std::shared_ptr<WebSocket>>::Reject(iLoop, FutureError("WebSocket: HTTP/3 needs wss"));
  }
  const int port = url.hasPort() ? url.port() : (secure ? 443 : 80);
  const std::string path = url.path() + (url.hasQuery() ? "?" + url.query() : "");
  std::string authority = url.host().find(':') == std::string::npos ? url.host() : "[" + url.host() + "]";
  if (port != (secure ? 443 : 80)) {
    authority += ":" + std::to_string(port);
  }
  ConnectOptions options = {
      url.host(),      port, secure, iOptions.version, iOptions.verifyPeer, iOptions.caFile, iOptions.certFile,
      iOptions.keyFile};
  std::shared_ptr<CancelToken> token = std::make_shared<CancelToken>();
  std::shared_ptr<Timer> timer = Timer::Create(iLoop, [token]() { token->cancel(); });
  timer->start(iOptions.timeout * 1000, iOptions.timeout * 1000);
  Promise<std::shared_ptr<WebSocket>> promise(iLoop);

  ClientTransport::Open(iLoop, options, options.createContext(), token)
      .then([iLoop, iOptions, path, authority, secure, token, promise,
             timer](std::shared_ptr<ClientTransport> transport) mutable {
        std::string protocols;
        for (const std::string &protocol : iOptions.protocols) {
          protocols += (protocols.empty() ? "" : ", ") + protocol;
        }
        std::shared_ptr<bool> settled = std::make_shared<bool>(false);
        auto fail = [promise, timer, transport, settled](const std::string &iWhy) mutable {
          if (*settled) {
            return;
          }
          *settled = true;
          timer->close();
          transport->close();
          promise.reject(FutureError("WebSocket: " + iWhy));
        };
        std::shared_ptr<WebSocket> socket(new WebSocket(iLoop, true, iOptions));

        if (transport->isMultiplexed()) {
          // Extended CONNECT (RFC 8441, RFC 9220)
          StreamRequest request;
          request.open = true;
          request.response = std::shared_ptr<ClientResponse>(new ClientResponse());
          request.headers = {{":method", "CONNECT"},
                             {":protocol", "websocket"},
                             {":scheme", secure ? "https" : "http"},
                             {":authority", authority},
                             {":path", path},
                             {"sec-websocket-version", "13"}};
          if (!protocols.empty()) {
            request.headers.emplace_back("sec-websocket-protocol", protocols);
          }
          for (const auto &[name, value] : iOptions.headers) {
            std::string lower = name;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
            request.headers.emplace_back(std::move(lower), value);
          }
          std::shared_ptr<StreamExchange> exchange = transport->request(request);
          transport->active += 1;
          token->abort = [exchange]() { exchange->cancel(FutureError(UV_ECANCELED, "WebSocket handshake")); };
          exchange->getResponse()
              .then([socket, transport, exchange, iLoop, promise, timer, fail,
                     token](std::shared_ptr<ClientResponse> response) mutable {
                token->abort = nullptr;
                if (response->getStatusCode() != 200) {
                  transport->active -= 1;
                  exchange->cancel(FutureError(UV_ECANCELED, "WebSocket handshake"));
                  fail("the server answered " + std::to_string(response->getStatusCode()));
                  return;
                }
                timer->close();
                socket->_protocol = response->getHeader("Sec-WebSocket-Protocol");
                std::weak_ptr<WebSocket> weak = socket;
                auto streamTransport = std::make_unique<StreamTransport>(iLoop, transport, exchange);
                std::function<void()> ended = streamTransport->serverEnded();
                socket->start(std::move(streamTransport)); // before the data that came already: it may answer
                exchange->setDataSink(
                    [weak](const char *iData, size_t iSize) {
                      if (std::shared_ptr<WebSocket> socket = weak.lock()) {
                        socket->onData(iData, iSize);
                      }
                    },
                    [weak, ended]() {
                      if (std::shared_ptr<WebSocket> socket = weak.lock()) {
                        socket->onEnd();
                      }
                      ended();
                    });
                promise.resolve(socket);
              })
              .error([fail](const FutureError &error) mutable { fail(error.message()); });
          return;
        }

        // HTTP/1.1 Upgrade
        std::string key(16, '\0');
        RAND_bytes(reinterpret_cast<unsigned char *>(key.data()), 16);
        key = crypto::base64Encode(key);
        std::string head = "GET " + path + " HTTP/1.1\r\nHost: " + authority +
                           "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                           "Sec-WebSocket-Key: " +
                           key + "\r\n";
        if (!protocols.empty()) {
          head += "Sec-WebSocket-Protocol: " + protocols + "\r\n";
        }
        for (const auto &[name, value] : iOptions.headers) {
          head += name + ": " + value + "\r\n";
        }
        std::shared_ptr<std::string> received = std::make_shared<std::string>();
        std::shared_ptr<bool> done = std::make_shared<bool>(false);
        token->abort = [fail]() mutable { fail("no answer to the handshake"); };
        transport->getSocket()->setDataCallback([socket, transport, received, done, key, iLoop, promise, timer, fail,
                                                 token, settled](const char *iData, ssize_t iSize) mutable {
          if (*done) {
            if (iSize < 0) {
              socket->onEnd();
            } else {
              socket->onData(iData, static_cast<size_t>(iSize));
            }
            return;
          }
          if (iSize < 0) {
            fail("the connection ended during the handshake");
            return;
          }
          received->append(iData, static_cast<size_t>(iSize));
          const size_t end = received->find("\r\n\r\n");
          if (end == std::string::npos) {
            if (received->size() > 65536) {
              fail("the answer is too large");
            }
            return;
          }
          Http1Answer answer;
          if (!parseAnswer(std::string_view(*received).substr(0, end), answer) || answer.status != 101) {
            fail("the server answered " + std::to_string(answer.status));
            return;
          }
          if (!hasToken(headerOf(answer.headers, "Upgrade"), "websocket") ||
              headerOf(answer.headers, "Sec-WebSocket-Accept") != acceptKey(key)) {
            fail("the server's answer is not a WebSocket handshake");
            return;
          }
          *done = true;
          *settled = true;
          token->abort = nullptr;
          timer->close();
          socket->_protocol = headerOf(answer.headers, "Sec-WebSocket-Protocol");
          socket->start(std::make_unique<SocketTransport>(iLoop, transport));
          promise.resolve(socket);
          if (received->size() > end + 4) {
            socket->onData(received->data() + end + 4, received->size() - end - 4);
          }
          received->clear();
        });
        transport->getSocket()->write(head + "\r\n");
      })
      .error([promise, timer](const FutureError &error) mutable {
        timer->close();
        promise.reject(FutureError("WebSocket: " + error.message()));
      });
  return promise.getFuture();
}

void WebSocket::start(std::unique_ptr<Transport> iTransport) { _transport = std::move(iTransport); }

void WebSocket::onMessage(std::function<void(std::string_view, bool)> iCallback) {
  _onMessage = std::move(iCallback);
  if (_waiting.empty() || !_onMessage) {
    return;
  }
  std::shared_ptr<WebSocket> instance = shared_from_this();
  std::vector<std::pair<std::string, bool>> waiting = std::move(_waiting);
  _waiting.clear();
  // Also after a close: they came before it
  const bool closed = _state == State::Closed;
  for (const auto &[data, binary] : waiting) {
    if (!_onMessage || (!closed && _state != State::Open)) {
      break;
    }
    try {
      _onMessage(data, binary);
    } catch (...) {
      fail(InternalError, "");
    }
  }
  if (_state == State::Closed) {
    _onMessage = nullptr;
  }
}

void WebSocket::onClose(std::function<void(uint16_t, std::string_view)> iCallback) {
  if (_state == State::Closed) {
    if (iCallback) {
      iCallback(_closeCode, _closeReason);
    }
    return;
  }
  _onClose = std::move(iCallback);
}

void WebSocket::onData(const char *iData, size_t iSize) {
  if (_state == State::Closed) {
    return;
  }
  std::shared_ptr<WebSocket> instance = shared_from_this(); // the callbacks may release it
  if (_input.empty()) {
    const size_t used = parse(iData, iSize);
    if (used < iSize && _state != State::Closed) {
      _input.assign(iData + used, iSize - used);
    }
    return;
  }
  _input.append(iData, iSize);
  const size_t used = parse(_input.data(), _input.size());
  _input.erase(0, used);
}

size_t WebSocket::parse(const char *iData, size_t iSize) {
  size_t offset = 0;
  while (_state != State::Closed) {
    const auto *p = reinterpret_cast<const uint8_t *>(iData + offset);
    const size_t available = iSize - offset;
    if (available < 2) {
      break;
    }
    const bool fin = (p[0] & 0x80) != 0;
    const uint8_t opcode = p[0] & 0x0f;
    const bool masked = (p[1] & 0x80) != 0;
    uint64_t size = p[1] & 0x7f;
    size_t header = 2;
    if (size == 126) {
      if (available < 4) {
        break;
      }
      size = (uint64_t(p[2]) << 8) | p[3];
      header = 4;
    } else if (size == 127) {
      if (available < 10) {
        break;
      }
      size = 0;
      for (int i = 0; i < 8; ++i) {
        size = (size << 8) | p[2 + i];
      }
      header = 10;
    }
    if ((p[0] & 0x70) != 0) {
      fail(ProtocolError, "reserved bits are set");
      break;
    }
    if (masked == _client) {
      fail(ProtocolError, _client ? "a frame of the server is masked" : "a frame of the client is not masked");
      break;
    }
    const bool control = (opcode & 0x08) != 0;
    if (control ? (!fin || size > 125 || (opcode != Close && opcode != Ping && opcode != Pong)) : opcode > Binary) {
      fail(ProtocolError, "invalid frame");
      break;
    }
    if (!control && size > _options.maxMessageSize - std::min(_options.maxMessageSize, _message.size())) {
      fail(TooBig, "the message is too large");
      break;
    }
    const size_t frame = header + (masked ? 4 : 0) + size;
    if (available < frame) {
      if (_input.empty() && _input.capacity() < frame) {
        _input.reserve(frame); // the rest of the frame comes
      }
      break;
    }
    const char *payload = iData + offset + header + (masked ? 4 : 0);
    std::string &target = control ? _control : _message;
    const size_t start = control ? 0 : _message.size();
    if (control) {
      _control.resize(size);
    } else {
      if (opcode != Continuation && _messageOpcode != 0) {
        fail(ProtocolError, "a new message before the end of the last one");
        break;
      }
      if (opcode == Continuation && _messageOpcode == 0) {
        fail(ProtocolError, "a continuation without a message");
        break;
      }
      _message.resize(start + size);
    }
    if (masked) {
      unmask(target.data() + start, size, p + header, payload);
    } else if (size > 0) {
      std::memcpy(target.data() + start, payload, size);
    }
    offset += frame;
    onFrame(opcode, fin, control ? std::string_view(_control) : std::string_view());
  }
  return std::min(offset, iSize);
}

void WebSocket::onFrame(uint8_t iOpcode, bool iFin, std::string_view iPayload) {
  switch (iOpcode) {
  case Ping:
    if (_state == State::Open) {
      sendFrame(Pong, iPayload);
    }
    return;
  case Pong:
    return;
  case Close:
    onCloseFrame(iPayload);
    return;
  default:
    break;
  }
  if (iOpcode != Continuation) {
    _messageOpcode = iOpcode;
  }
  if (!iFin) {
    return;
  }
  const bool binary = _messageOpcode == Binary;
  _messageOpcode = 0;
  if (!binary && !isValidUtf8(_message)) {
    fail(InvalidData, "a text is not UTF-8");
    return;
  }
  if (_state == State::Open) {
    if (!_onMessage) {
      _waiting.emplace_back(_message, binary);
    } else {
      try {
        _onMessage(_message, binary);
      } catch (...) {
        fail(InternalError, "");
      }
    }
  }
  _message.clear();
}

void WebSocket::onCloseFrame(std::string_view iPayload) {
  uint16_t code = NoStatus;
  std::string_view reason;
  if (iPayload.size() == 1) {
    fail(ProtocolError, "invalid close");
    return;
  }
  if (iPayload.size() >= 2) {
    code = static_cast<uint16_t>((uint8_t(iPayload[0]) << 8) | uint8_t(iPayload[1]));
    reason = iPayload.substr(2);
    if (!isValidCloseCode(code)) {
      fail(ProtocolError, "invalid close code");
      return;
    }
    if (!isValidUtf8(reason)) {
      fail(InvalidData, "the reason of the close is not UTF-8");
      return;
    }
  }
  if (!_closeSent) {
    // The answer has the same code
    std::string answer;
    if (code != NoStatus) {
      answer = {static_cast<char>(code >> 8), static_cast<char>(code & 0xff)};
    }
    _closeSent = true;
    sendFrame(Close, answer);
  }
  const std::string text(reason);
  finish(code, text);
}

void WebSocket::appendFrame(std::string &oOut, uint8_t iOpcode, std::string_view iPayload) const {
  const size_t size = iPayload.size();
  oOut += static_cast<char>(0x80 | iOpcode);
  const char mask = _client ? char(0x80) : char(0);
  if (size < 126) {
    oOut += static_cast<char>(mask | static_cast<char>(size));
  } else if (size <= 0xffff) {
    oOut += static_cast<char>(mask | 126);
    oOut += static_cast<char>(size >> 8);
    oOut += static_cast<char>(size & 0xff);
  } else {
    oOut += static_cast<char>(mask | 127);
    for (int i = 7; i >= 0; --i) {
      oOut += static_cast<char>((uint64_t(size) >> (8 * i)) & 0xff);
    }
  }
  if (_client) {
    // A new key for each frame: a proxy can't see the data
    uint8_t key[4];
    RAND_bytes(key, 4);
    oOut.append(reinterpret_cast<const char *>(key), 4);
    const size_t start = oOut.size();
    oOut.resize(start + size);
    unmask(oOut.data() + start, size, key, iPayload.data());
  } else {
    oOut.append(iPayload);
  }
}

Future<void> WebSocket::write(std::string iFrames) {
  if (!_transport || _state == State::Closed) {
    return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "WebSocket is closed"));
  }
  const size_t bytes = iFrames.size();
  _buffered += bytes;
  std::weak_ptr<WebSocket> weak = weak_from_this();
  Future<void> written = _transport->write(std::move(iFrames));
  written.then([weak, bytes]() {
    if (std::shared_ptr<WebSocket> socket = weak.lock()) {
      socket->_buffered -= bytes;
    }
  });
  return written;
}

Future<void> WebSocket::sendFrame(uint8_t iOpcode, std::string_view iPayload) {
  std::string frame;
  frame.reserve(14 + iPayload.size());
  appendFrame(frame, iOpcode, iPayload);
  return write(std::move(frame));
}

Future<void> WebSocket::send(std::string_view iData, bool iBinary) {
  if (_state != State::Open) {
    return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "WebSocket is closed"));
  }
  return sendFrame(iBinary ? Binary : Text, iData);
}

Future<void> WebSocket::send(std::span<const std::string_view> iMessages, bool iBinary) {
  if (_state != State::Open) {
    return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "WebSocket is closed"));
  }
  size_t size = 0;
  for (const std::string_view message : iMessages) {
    size += 14 + message.size();
  }
  std::string frames;
  frames.reserve(size);
  for (const std::string_view message : iMessages) {
    appendFrame(frames, iBinary ? Binary : Text, message);
  }
  return write(std::move(frames));
}

Future<void> WebSocket::ping(std::string_view iData) {
  if (_state != State::Open || iData.size() > 125) {
    return Promise<void>::Reject(_loop, FutureError(UV_ECANCELED, "WebSocket is closed"));
  }
  return sendFrame(Ping, iData);
}

void WebSocket::close(uint16_t iCode, std::string_view iReason) {
  if (_state != State::Open || !_transport) {
    return;
  }
  std::string payload;
  if (iCode != NoStatus) {
    payload = {static_cast<char>(iCode >> 8), static_cast<char>(iCode & 0xff)};
    payload.append(iReason.substr(0, 123));
  }
  _closeSent = true;
  _state = State::Closing;
  _closeCode = iCode;
  _closeReason = std::string(iReason);
  sendFrame(Close, payload);
  _transport->setDeadline(_options.closeTimeout);
}

void WebSocket::fail(uint16_t iCode, std::string_view iReason) {
  if (_state == State::Closed) {
    return;
  }
  if (!_closeSent) {
    _closeSent = true;
    std::string payload = {static_cast<char>(iCode >> 8), static_cast<char>(iCode & 0xff)};
    payload.append(iReason.substr(0, 123));
    sendFrame(Close, payload);
  }
  finish(iCode, std::string(iReason));
}

void WebSocket::finish(uint16_t iCode, std::string_view iReason) {
  if (_state == State::Closed) {
    return;
  }
  std::shared_ptr<WebSocket> instance = shared_from_this();
  _state = State::Closed;
  _closeCode = iCode;
  _closeReason = std::string(iReason);
  _input.clear();
  _message.clear(); // _waiting: given to onMessage() when it is set
  if (_transport) {
    _transport->setDeadline(0);
    _transport->end(); // after the close frame
  }
  if (std::function<void(uint16_t, std::string_view)> callback = std::move(_onClose)) {
    _onClose = nullptr;
    callback(iCode, iReason);
  }
  _onMessage = nullptr;
  _closed.resolve();
}

void WebSocket::onEnd() {
  if (_state == State::Closed) {
    return;
  }
  // Without the close of the peer; after ours, the peer may close the connection without answering
  const uint16_t code = _state == State::Closing ? _closeCode : uint16_t(Abnormal);
  const std::string reason = _state == State::Closing ? _closeReason : std::string();
  finish(code, reason);
}

} /* namespace http */
} /* namespace native */
