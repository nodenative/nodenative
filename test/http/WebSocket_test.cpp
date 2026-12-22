#include "gtest/gtest.h"
#include <native/native.hpp>

#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <thread>

// The protocol of WebSocket (RFC 6455) with frames written by hand, on HTTP/1.1. Versions_test.cpp runs the client
// and the server of nodenative on every HTTP version.

using namespace native;
using namespace native::http;

namespace {

/// An echo server on a thread of its own
class EchoServer {
public:
  EchoServer() {
    loop = Loop::Create();
    server = Server::Create(loop);
    std::shared_ptr<Loop> loopCopy = loop;
    server->get("/ws", [loopCopy](std::shared_ptr<ServerConnection> c) -> Future<void> {
      WebSocketOptions options;
      options.maxMessageSize = 1000;
      options.closeTimeout = 1;
      std::shared_ptr<WebSocket> socket = WebSocket::Accept(c, options);
      if (!socket) {
        return Promise<void>::Resolve(loopCopy);
      }
      std::weak_ptr<WebSocket> weak = socket;
      socket->onMessage([weak](std::string_view data, bool binary) {
        std::shared_ptr<WebSocket> socket = weak.lock();
        if (data == "close") {
          socket->close(1000, "asked");
        } else {
          socket->send(data, binary);
        }
      });
      return socket->closed();
    });
    for (port = 21000; port < 21100 && !server->listen("127.0.0.1", port); ++port) {
    }
    thread = std::thread([this]() { loop->run(); });
  }
  ~EchoServer() {
    std::shared_ptr<Server> copy = server;
    loop->post([copy]() { copy->close(); });
    thread.join();
  }

  std::shared_ptr<Loop> loop;
  std::shared_ptr<Server> server;
  std::thread thread;
  int port = 0;
};

struct Frame {
  uint8_t opcode = 0xff; // 0xff: the connection ended
  bool fin = false;
  std::string payload;
  uint16_t code() const { return payload.size() >= 2 ? uint16_t((uint8_t(payload[0]) << 8) | uint8_t(payload[1])) : 0; }
};

/// A client of HTTP/1.1 that writes its frames by hand
class RawClient {
public:
  explicit RawClient(int port) {
    _fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(uint16_t(port));
    if (::connect(_fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
      throw std::runtime_error("connect failed");
    }
  }
  ~RawClient() { ::close(_fd); }

  void write(const std::string &data) { ::send(_fd, data.data(), data.size(), 0); }

  /// The handshake of RFC 6455 1.3; returns the answer's head
  std::string handshake(const std::string &extraHeaders = {}, const std::string &after = {}) {
    write("GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
          "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n" +
          extraHeaders + "\r\n" + after);
    while (_received.find("\r\n\r\n") == std::string::npos && fill()) {
    }
    const size_t end = _received.find("\r\n\r\n");
    if (end == std::string::npos) {
      return _received;
    }
    std::string head = _received.substr(0, end + 4);
    _received.erase(0, end + 4);
    return head;
  }

  static std::string frame(uint8_t first, const std::string &payload, bool mask = true) {
    std::string out(1, static_cast<char>(first));
    const char flag = mask ? char(0x80) : char(0);
    if (payload.size() < 126) {
      out += static_cast<char>(flag | static_cast<char>(payload.size()));
    } else {
      out += static_cast<char>(flag | 126);
      out += static_cast<char>(payload.size() >> 8);
      out += static_cast<char>(payload.size() & 0xff);
    }
    const uint8_t key[4] = {0x12, 0x34, 0x56, 0x78};
    if (mask) {
      out.append(reinterpret_cast<const char *>(key), 4);
    }
    for (size_t i = 0; i < payload.size(); ++i) {
      out += mask ? static_cast<char>(payload[i] ^ key[i % 4]) : payload[i];
    }
    return out;
  }
  void send(uint8_t first, const std::string &payload, bool mask = true) { write(frame(first, payload, mask)); }

  /// The next frame of the server, opcode 0xff if the connection ends first
  Frame read() {
    while (true) {
      if (_received.size() >= 2) {
        size_t size = uint8_t(_received[1]) & 0x7f;
        size_t header = 2;
        if (size == 126 && _received.size() >= 4) {
          size = (size_t(uint8_t(_received[2])) << 8) | uint8_t(_received[3]);
          header = 4;
        }
        if ((uint8_t(_received[1]) & 0x80) != 0) {
          ADD_FAILURE() << "the server masks its frames";
        }
        if (size != 126 && _received.size() >= header + size) {
          Frame result{uint8_t(_received[0] & 0x0f), (_received[0] & 0x80) != 0, _received.substr(header, size)};
          _received.erase(0, header + size);
          return result;
        }
      }
      if (!fill()) {
        return {};
      }
    }
  }

  /// The server closes the connection, within 3 s
  bool ended() {
    while (fill()) {
    }
    return _eof;
  }

private:
  bool fill() {
    pollfd poll{_fd, POLLIN, 0};
    if (::poll(&poll, 1, 3000) <= 0) {
      return false;
    }
    char buffer[65536];
    const ssize_t size = ::recv(_fd, buffer, sizeof(buffer), 0);
    if (size <= 0) {
      _eof = true;
      return false;
    }
    _received.append(buffer, size_t(size));
    return true;
  }

  int _fd;
  std::string _received;
  bool _eof = false;
};

std::string code(uint16_t value) { return {static_cast<char>(value >> 8), static_cast<char>(value & 0xff)}; }

} // namespace

TEST(WebSocket, Handshake) {
  EchoServer server;
  RawClient client(server.port);
  const std::string head = client.handshake();
  EXPECT_TRUE(head.starts_with("HTTP/1.1 101 Switching Protocols\r\n")) << head;
  EXPECT_NE(head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"), std::string::npos) << head;
  EXPECT_NE(head.find("Upgrade: websocket\r\n"), std::string::npos) << head;
  client.send(0x81, "hi");
  const Frame frame = client.read();
  EXPECT_EQ(frame.opcode, 1);
  EXPECT_TRUE(frame.fin);
  EXPECT_EQ(frame.payload, "hi");

  // Asks for another version of the protocol, or has no key
  RawClient old(server.port);
  old.write("GET /ws HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 8\r\n\r\n");
  const std::string refused = old.handshake();
  EXPECT_TRUE(refused.starts_with("HTTP/1.1 426")) << refused;
  EXPECT_NE(refused.find("Sec-WebSocket-Version: 13"), std::string::npos) << refused;
  RawClient keyless(server.port);
  keyless.write("GET /ws HTTP/1.1\r\nHost: a\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n");
  EXPECT_TRUE(keyless.handshake().starts_with("HTTP/1.1 400")); // the answer of the second request
}

TEST(WebSocket, FramesAfterTheHandshake) {
  // In the packet of the handshake: given to the WebSocket after the handler set its callbacks
  EchoServer server;
  RawClient client(server.port);
  client.handshake({}, RawClient::frame(0x81, "early"));
  EXPECT_EQ(client.read().payload, "early");
}

TEST(WebSocket, Fragments) {
  EchoServer server;
  RawClient client(server.port);
  client.handshake();
  // A ping between the fragments of a message
  client.send(0x01, "Hel");
  client.send(0x89, "p");
  client.send(0x80, "lo");
  Frame frame = client.read();
  EXPECT_EQ(frame.opcode, 10);
  EXPECT_EQ(frame.payload, "p");
  frame = client.read();
  EXPECT_EQ(frame.opcode, 1);
  EXPECT_EQ(frame.payload, "Hello");
  // A UTF-8 character across two fragments, and binary data
  client.send(0x01, "\xe2\x9c");
  client.send(0x80, "\x93");
  EXPECT_EQ(client.read().payload, "\xe2\x9c\x93");
  client.send(0x82, std::string("\x00\xff", 2));
  frame = client.read();
  EXPECT_EQ(frame.opcode, 2);
  EXPECT_EQ(frame.payload, std::string("\x00\xff", 2));
  // 126 to 65535 bytes: a 16-bit length
  client.send(0x81, std::string(500, 'z'));
  EXPECT_EQ(client.read().payload, std::string(500, 'z'));
}

TEST(WebSocket, Closes) {
  EchoServer server;
  {
    RawClient client(server.port);
    client.handshake();
    client.send(0x88, code(1000) + "bye");
    const Frame frame = client.read();
    EXPECT_EQ(frame.opcode, 8);
    EXPECT_EQ(frame.code(), 1000);
    EXPECT_TRUE(client.ended());
  }
  {
    // The server closes, the client answers
    RawClient client(server.port);
    client.handshake();
    client.send(0x81, "close");
    const Frame frame = client.read();
    EXPECT_EQ(frame.opcode, 8);
    EXPECT_EQ(frame.code(), 1000);
    EXPECT_EQ(frame.payload.substr(2), "asked");
    client.send(0x88, code(1000));
    EXPECT_TRUE(client.ended());
  }
  {
    // The client doesn't answer: closed after closeTimeout
    RawClient client(server.port);
    client.handshake();
    client.send(0x81, "close");
    EXPECT_EQ(client.read().opcode, 8);
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(client.ended());
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(3));
  }
}

TEST(WebSocket, ProtocolErrors) {
  EchoServer server;
  const auto closedWith = [&](const std::string &frames) -> uint16_t {
    RawClient client(server.port);
    client.handshake();
    client.write(frames);
    Frame frame = client.read();
    while (frame.opcode == 1 || frame.opcode == 2) {
      frame = client.read(); // echoes before the error
    }
    EXPECT_TRUE(client.ended());
    return frame.opcode == 8 ? frame.code() : 0;
  };
  EXPECT_EQ(closedWith(RawClient::frame(0x81, "not masked", false)), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x81, "\xc3\x28")), 1007);
  EXPECT_EQ(closedWith(RawClient::frame(0x83, "reserved opcode")), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0xc1, "reserved bit")), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x80, "continuation without a message")), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x01, "a") + RawClient::frame(0x81, "new message")), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x09, "fragmented ping")), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x89, std::string(126, 'p'))), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x88, "x")), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x88, code(1005))), 1002);
  EXPECT_EQ(closedWith(RawClient::frame(0x88, code(1000) + "\xff")), 1007);
  EXPECT_EQ(closedWith(RawClient::frame(0x81, std::string(1001, 'x'))), 1009);
  EXPECT_EQ(closedWith(RawClient::frame(0x01, std::string(600, 'x')) + RawClient::frame(0x80, std::string(600, 'x'))),
            1009);
}

TEST(WebSocket, Utf8) {
  EXPECT_TRUE(isValidUtf8(""));
  EXPECT_TRUE(isValidUtf8("plain ascii text, longer than eight bytes"));
  EXPECT_TRUE(isValidUtf8("\xc3\xa9\xe2\x9c\x93\xf0\x9f\x98\x80\xf4\x8f\xbf\xbf"));
  EXPECT_FALSE(isValidUtf8("\xc0\xaf"));         // overlong
  EXPECT_FALSE(isValidUtf8("\xe0\x80\xaf"));     // overlong
  EXPECT_FALSE(isValidUtf8("\xed\xa0\x80"));     // surrogate
  EXPECT_FALSE(isValidUtf8("\xf4\x90\x80\x80")); // above U+10FFFF
  EXPECT_FALSE(isValidUtf8("abcdefgh\xe2\x9c")); // cut
  EXPECT_FALSE(isValidUtf8("\x80"));             // continuation alone
  EXPECT_FALSE(isValidUtf8("abc\xff"));
}
