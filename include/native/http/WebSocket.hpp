#ifndef __NATIVE_HTTP_WEBSOCKET_HPP__
#define __NATIVE_HTTP_WEBSOCKET_HPP__

#include "../async/Future.hpp"
#include "../async/Promise.hpp"
#include "ClientRequest.hpp"

#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace native {

class Loop;

namespace http {

class ServerConnection;
class ServerRequest;

struct WebSocketOptions {
  /// Of a message, in all its frames: a larger one closes the WebSocket with 1009
  size_t maxMessageSize = 1 << 20;
  /// The subprotocols (Sec-WebSocket-Protocol): those a server accepts, the first one the client offers is chosen;
  /// those a client offers
  std::vector<std::string> protocols;
  /// Seconds the peer has to answer a close, then the connection is closed
  uint64_t closeTimeout = 5;
};

struct WebSocketClientOptions : WebSocketOptions {
  /// Auto: wss asks for HTTP/2 or HTTP/1.1 (ALPN), ws is HTTP/1.1. Http2 and Http3 need a server that supports
  /// WebSockets on them (RFC 8441, RFC 9220).
  HttpVersion version = HttpVersion::Auto;
  bool verifyPeer = true;
  std::string caFile;
  std::string certFile; // of the client, for a server that asks for it
  std::string keyFile;
  /// More headers of the handshake, e.g. Authorization
  std::vector<std::pair<std::string, std::string>> headers;
  /// Seconds for the connection and the handshake
  uint64_t timeout = 10;
};

/** A WebSocket (RFC 6455): messages both ways over one connection, on HTTP/1.1 (Upgrade), HTTP/2 (RFC 8441) and HTTP/3
 * (RFC 9220), as a server or a client.
 *
 * Server: in a handler, Accept() answers the handshake and takes the connection; the handler's Future should end with
 * the WebSocket, closed():
 *
 *   server->get("/ws", [](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
 *     std::shared_ptr<http::WebSocket> socket = http::WebSocket::Accept(connection);
 *     if (!socket) {
 *       return Promise<void>::Resolve(connection->getServer()->getLoop()); // it answered 400 or 426
 *     }
 *     socket->onMessage([weak = std::weak_ptr(socket)](std::string_view text, bool) {
 *       if (auto socket = weak.lock()) socket->send(text);   // echo
 *     });
 *     return socket->closed();
 *   });
 *
 * HTTP/2 and HTTP/3 show their extended CONNECT to handlers as the GET with `Upgrade: websocket` of HTTP/1.1.
 * The callbacks run on the loop of the connection; an exception in onMessage closes the WebSocket with 1011. Extensions
 * (permessage-deflate) are not negotiated: browsers then send without them.
 */
class WebSocket : public std::enable_shared_from_this<WebSocket> {
public:
  enum CloseCode : uint16_t {
    Normal = 1000,
    GoingAway = 1001,
    ProtocolError = 1002,
    Unsupported = 1003,
    NoStatus = 1005, ///< received a close without code; never sent
    Abnormal = 1006, ///< the connection ended without a close; never sent
    InvalidData = 1007,
    PolicyViolation = 1008,
    TooBig = 1009,
    InternalError = 1011
  };
  class Transport;

  /// The request asks for a WebSocket
  static bool IsRequest(const ServerRequest &iRequest);
  /** Server: answers the handshake of the request (101, or 200 on HTTP/2 and HTTP/3) and takes the connection. nullptr
   * if the request is not a valid handshake: it answered 400, or 426 for another version of the protocol.
   */
  static std::shared_ptr<WebSocket> Accept(std::shared_ptr<ServerConnection> iConnection,
                                           const WebSocketOptions &iOptions = {});
  /// Client: ws://host:port/path or wss://...; rejected if the server refuses
  static Future<std::shared_ptr<WebSocket>>
  Connect(std::shared_ptr<Loop> iLoop, const std::string &iUrl, WebSocketClientOptions iOptions = {});

  ~WebSocket();
  WebSocket(const WebSocket &) = delete;
  WebSocket &operator=(const WebSocket &) = delete;

  /// A whole message: text (valid UTF-8) or binary. The data is valid only during the call. The messages received
  /// before the callback is set wait for it, also when the WebSocket closed since: set it before onClose().
  void onMessage(std::function<void(std::string_view iData, bool iBinary)> iCallback);
  /// Once: the code and reason of the peer's close, of a close() or of an error; Abnormal if the connection ended. At
  /// once if it is closed already.
  void onClose(std::function<void(uint16_t iCode, std::string_view iReason)> iCallback);

  /// A message. The Future is resolved when the transport took it, rejected if the WebSocket is closed.
  Future<void> send(std::string_view iData, bool iBinary = false);
  /// Several messages in one write: one call into the kernel
  Future<void> send(std::span<const std::string_view> iMessages, bool iBinary = false);
  Future<void> ping(std::string_view iData = {});
  /// Starts the closing handshake; the peer has closeTimeout seconds to answer
  void close(uint16_t iCode = Normal, std::string_view iReason = {});
  /// Resolved when it is closed
  Future<void> closed() { return _closed.getFuture(); }

  bool isOpen() const { return _state == State::Open; }
  /// Bytes given to send() that the transport didn't take yet: a client that reads slowly makes it grow
  size_t bufferedAmount() const { return _buffered; }
  /// The subprotocol chosen, empty if none
  const std::string &protocol() const { return _protocol; }
  /// Server: the connection of the handshake, with its request (e.g. getPrincipal()); nullptr for a client
  const std::shared_ptr<ServerConnection> &connection() const { return _connection; }

private:
  enum class State { Open, Closing, Closed };
  enum Opcode : uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

  WebSocket(std::shared_ptr<Loop> iLoop, bool iClient, const WebSocketOptions &iOptions);
  void start(std::unique_ptr<Transport> iTransport);
  void onData(const char *iData, size_t iSize);
  /// Parses the frames of data; returns the bytes used
  size_t parse(const char *iData, size_t iSize);
  void onFrame(uint8_t iOpcode, bool iFin, std::string_view iPayload);
  void onCloseFrame(std::string_view iPayload);
  void appendFrame(std::string &oOut, uint8_t iOpcode, std::string_view iPayload) const;
  Future<void> sendFrame(uint8_t iOpcode, std::string_view iPayload);
  /// Frames to the transport
  Future<void> write(std::string iFrames);
  /// A protocol error: closes with the code
  void fail(uint16_t iCode, std::string_view iReason);
  /// The transport ended
  void onEnd();
  void finish(uint16_t iCode, std::string_view iReason);

  std::shared_ptr<Loop> _loop;
  bool _client;
  WebSocketOptions _options;
  std::unique_ptr<Transport> _transport;
  std::shared_ptr<ServerConnection> _connection;
  State _state = State::Open;
  std::string _protocol;
  std::string _input;   // a frame that is not complete yet
  std::string _message; // the frames of a fragmented message, or the payload of one
  uint8_t _messageOpcode = 0;
  std::string _control; // payload of a control frame
  size_t _buffered = 0;
  bool _closeSent = false;
  uint16_t _closeCode = Abnormal;
  std::string _closeReason;
  std::function<void(std::string_view, bool)> _onMessage;
  std::vector<std::pair<std::string, bool>> _waiting; // messages before onMessage()
  std::function<void(uint16_t, std::string_view)> _onClose;
  Promise<void> _closed;
};

/// Text in UTF-8 without overlong forms, surrogates or code points above U+10FFFF, as WebSocket text needs
bool isValidUtf8(std::string_view iText);

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_WEBSOCKET_HPP__ */
