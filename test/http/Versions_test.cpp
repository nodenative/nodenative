#include "../TestCerts.hpp"
#include "gtest/gtest.h"
#include <native/native.hpp>

#include <deque>
#include <future>
#include <optional>
#include <thread>

// The same handlers must work with all the HTTP versions. The certificate is only for tests.

using namespace native;
using namespace native::http;

namespace {

const std::string Cert(testCert("cert.pem"));
const std::string Key(testCert("key.pem"));

struct Param {
  const char *name;
  const char *schema;
  HttpVersion version;
  int major;
};

typedef std::shared_ptr<ClientResponse> Response;

/// What a WebSocket receives, for a test coroutine
struct Inbox {
  explicit Inbox(std::shared_ptr<Loop> iLoop, std::shared_ptr<WebSocket> socket) : loop(iLoop) {
    socket->onMessage([this](std::string_view data, bool binary) {
      messages.emplace_back(std::string(data), binary);
      wake();
    });
    socket->onClose([this](uint16_t code, std::string_view reason) {
      closeCode = code;
      closeReason = reason;
      wake();
    });
  }
  void wake() {
    if (waiting) {
      Promise<void> promise = *waiting;
      waiting.reset();
      promise.resolve();
    }
  }
  Future<void> next() {
    if (!messages.empty() || closeCode != 0) {
      return Promise<void>::Resolve(loop);
    }
    waiting.emplace(loop);
    return waiting->getFuture();
  }

  std::shared_ptr<Loop> loop;
  std::deque<std::pair<std::string, bool>> messages;
  std::optional<Promise<void>> waiting;
  uint16_t closeCode = 0;
  std::string closeReason;
};

/// The next message, "<closed>" if it closes first
Future<std::pair<std::string, bool>> receive(std::shared_ptr<Inbox> inbox) {
  co_await inbox->next();
  if (inbox->messages.empty()) {
    co_return std::pair<std::string, bool>("<closed>", false);
  }
  std::pair<std::string, bool> message = std::move(inbox->messages.front());
  inbox->messages.pop_front();
  co_return message;
}

} /* namespace */

class HttpVersions : public ::testing::TestWithParam<Param> {
protected:
  std::shared_ptr<Server> createServer() {
    std::shared_ptr<Server> server = Server::Create(loop);
    server->getSync("/hello", [](std::shared_ptr<ServerConnection> c) {
      c->getResponse().setHeader("X-Version", std::to_string(c->getRequest().getHttpMajor()));
      c->getResponse().end("hello");
    });
    server->post("/echo", [](std::shared_ptr<ServerConnection> c) -> Future<void> {
      co_await c->getResponse().end(c->getRequest().getBody());
    });
    std::shared_ptr<Loop> loopCopy = loop;
    server->get("/stream", [loopCopy](std::shared_ptr<ServerConnection> c) -> Future<void> {
      for (int i = 0; i < 3; ++i) {
        co_await c->getResponse().write(std::string(100000, 'a' + i));
        co_await delay(loopCopy, 1);
      }
      co_await c->getResponse().end("end");
    });
    server->get("/error", [](std::shared_ptr<ServerConnection>) -> Future<void> {
      throw std::runtime_error("secret");
      co_return;
    });
    server->get("/never", [loopCopy](std::shared_ptr<ServerConnection>) -> Future<void> {
      return Promise<void>(loopCopy).getFuture();
    });
    server->get("/slow", [loopCopy](std::shared_ptr<ServerConnection> c) -> Future<void> {
      co_await delay(loopCopy, 1200);
      co_await c->getResponse().end("slow");
    });
    server->get("/ws", [loopCopy](std::shared_ptr<ServerConnection> c) -> Future<void> {
      WebSocketOptions options;
      options.protocols = {"chat", "echo"};
      options.maxMessageSize = 300000;
      std::shared_ptr<WebSocket> socket = WebSocket::Accept(c, options);
      if (!socket) {
        return Promise<void>::Resolve(loopCopy);
      }
      std::weak_ptr<WebSocket> weak = socket;
      socket->onMessage([weak](std::string_view data, bool binary) {
        std::shared_ptr<WebSocket> socket = weak.lock();
        if (data == "bye") {
          socket->close(4000, "bye");
        } else if (data == "who") {
          socket->send("http/" + std::to_string(socket->connection()->getRequest().getHttpMajor()));
        } else {
          socket->send(data, binary);
        }
      });
      return socket->closed();
    });
    server->onError([this](const Error &e) { serverError = e.str(); });
    return server;
  }

  Future<std::shared_ptr<WebSocket>> connect(const std::string &path, std::vector<std::string> protocols = {}) {
    WebSocketClientOptions options;
    options.version = GetParam().version;
    options.caFile = Cert;
    options.protocols = std::move(protocols);
    const std::string schema = std::string(GetParam().schema) == "https" ? "wss" : "ws";
    return WebSocket::Connect(loop, schema + "://127.0.0.1:" + std::to_string(port) + path, options);
  }

  bool listen(std::shared_ptr<Server> server) {
    if (std::string(GetParam().schema) != "https") {
      return server->listen("127.0.0.1", port);
    }
    return GetParam().version == HttpVersion::Http3 ? server->listenQuic("127.0.0.1", port, Cert, Key)
                                                    : server->listenTls("127.0.0.1", port, Cert, Key);
  }

  void SetUp() override {
    loop = Loop::Create();
    server = createServer();
    for (port = 20000; port < 20100; ++port) {
      if (listen(server)) {
        return;
      }
    }
    FAIL() << "no free port";
  }

  std::shared_ptr<ClientRequest> request(const std::string &method,
                                         const std::string &path,
                                         std::shared_ptr<Agent> agent = {}) {
    std::shared_ptr<ClientRequest> result = ClientRequest::Create(
        loop, method, std::string(GetParam().schema) + "://127.0.0.1:" + std::to_string(port) + path);
    result->setHttpVersion(GetParam().version);
    result->setCaFile(Cert);
    result->setTimeout(10);
    result->setAgent(agent);
    return result;
  }

  /// Run a test coroutine, then close the server
  void runTest(std::function<Future<void>()> test) {
    ran = true;
    bool finished = false;
    test()
        .error([](const FutureError &e) { ADD_FAILURE() << e.message(); })
        .finally([&finished, this]() {
          finished = true;
          server->close();
        });
    loop->run();
    EXPECT_TRUE(finished);
  }

  void TearDown() override {
    // Skipped, or stopped before runTest(): the listening server and the loop keep each other
    if (!ran && server) {
      server->close();
      loop->run();
    }
  }

  std::shared_ptr<Loop> loop;
  std::shared_ptr<Server> server;
  bool ran = false;
  int port = 0;
  std::string serverError;
};

TEST_P(HttpVersions, Get) {
  runTest([this]() -> Future<void> {
    Response response = co_await request("GET", "/hello?a=1")->end();
    EXPECT_EQ(response->getStatusCode(), 200u);
    EXPECT_EQ(response->getBody(), "hello");
    EXPECT_EQ(response->getHttpMajor(), GetParam().major);
    EXPECT_EQ(response->getHeader("x-version"), std::to_string(GetParam().major));
  });
}

TEST_P(HttpVersions, Head) {
  server->addMethodSync("HEAD", "/head", [](std::shared_ptr<ServerConnection> c) { c->getResponse().end("12345"); });
  runTest([this]() -> Future<void> {
    Response response = co_await request("HEAD", "/head")->end();
    EXPECT_EQ(response->getStatusCode(), 200u);
    EXPECT_EQ(response->getHeader("Content-Length"), "5");
    EXPECT_EQ(response->getBody(), "");
  });
}

TEST_P(HttpVersions, BigBody) {
  runTest([this]() -> Future<void> {
    std::string body;
    for (int i = 0; body.size() < 6 * 1024 * 1024; ++i) {
      body += std::to_string(i);
    }
    Response response = co_await request("POST", "/echo")->end(body);
    EXPECT_EQ(response->getStatusCode(), 200u);
    EXPECT_TRUE(response->getBody() == body);
  });
}

TEST_P(HttpVersions, Stream) {
  runTest([this]() -> Future<void> {
    Response response = co_await request("GET", "/stream")->end();
    const std::string expected = std::string(100000, 'a') + std::string(100000, 'b') + std::string(100000, 'c') + "end";
    EXPECT_TRUE(response->getBody() == expected);
  });
}

TEST_P(HttpVersions, NotFoundAndError) {
  runTest([this]() -> Future<void> {
    Response response = co_await request("GET", "/unknown")->end();
    EXPECT_EQ(response->getStatusCode(), 404u);
    response = co_await request("GET", "/error")->end();
    EXPECT_EQ(response->getStatusCode(), 500u);
    EXPECT_EQ(response->getBody().find("secret"), std::string::npos);
    EXPECT_EQ(serverError, "secret");
  });
}

TEST_P(HttpVersions, BodyLimit) {
  server->setMaxBodySize(1000);
  runTest([this]() -> Future<void> {
    Response response = co_await request("POST", "/echo")->end(std::string(1001, 'a'));
    EXPECT_EQ(response->getStatusCode(), 413u);
  });
}

TEST_P(HttpVersions, ResponseTimeout) {
  server->setResponseTimeout(1);
  runTest([this]() -> Future<void> {
    bool failed = false;
    try {
      co_await request("GET", "/never")->end();
    } catch (const FutureError &) {
      failed = true;
    }
    EXPECT_TRUE(failed);
  });
}

TEST_P(HttpVersions, ClientTimeout) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<ClientRequest> never = request("GET", "/never");
    never->setTimeout(1);
    int code = 0;
    try {
      co_await never->end();
    } catch (const FutureError &e) {
      code = e.error.code();
    }
    EXPECT_EQ(code, UV_ETIMEDOUT);
  });
}

TEST_P(HttpVersions, UntrustedCertificate) {
  if (std::string(GetParam().schema) != "https") {
    GTEST_SKIP();
  }
  runTest([this]() -> Future<void> {
    std::shared_ptr<ClientRequest> untrusted = request("GET", "/hello");
    untrusted->setCaFile("");
    bool failed = false;
    try {
      co_await untrusted->end();
    } catch (const FutureError &) {
      failed = true;
    }
    EXPECT_TRUE(failed);
  });
}

TEST_P(HttpVersions, ServerCloseDuringRequest) {
  runTest([this]() -> Future<void> {
    Future<Response> pending = request("GET", "/never")->end();
    co_await delay(loop, 200);
    server->close();
    bool failed = false;
    try {
      co_await pending;
    } catch (const FutureError &) {
      failed = true;
    }
    EXPECT_TRUE(failed);
  });
}

TEST_P(HttpVersions, ResponseSlowerThanIdleTimeout) {
  server->setIdleConnectionTimeout(1);
  runTest([this]() -> Future<void> {
    Response response = co_await request("GET", "/slow")->end();
    EXPECT_EQ(response->getBody(), "slow");
  });
}

TEST_P(HttpVersions, AgentReusesConnection) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    for (int i = 0; i < 20; ++i) {
      const std::string body = "body" + std::to_string(i);
      Response response = co_await request("POST", "/echo", agent)->end(body);
      EXPECT_EQ(response->getBody(), body);
      response = co_await request(i % 2 == 0 ? "GET" : "HEAD", "/hello", agent)->end();
      EXPECT_EQ(response->getStatusCode(), i % 2 == 0 ? 200u : 404u);
    }
    EXPECT_EQ(agent->getOpenedCount(), 1u);
    agent->close();
  });
}

TEST_P(HttpVersions, AgentSimultaneousRequests) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    const size_t expected = GetParam().major == 1 ? 150 : 1;
    for (int round = 0; round < 2; ++round) {
      // More than the server allows in the same time for a connection
      std::vector<Future<Response>> pending;
      for (int i = 0; i < 150; ++i) {
        pending.push_back(request("POST", "/echo", agent)->end(std::to_string(i)));
      }
      for (int i = 0; i < 150; ++i) {
        Response response = co_await pending[i];
        EXPECT_EQ(response->getBody(), std::to_string(i));
      }
      EXPECT_EQ(agent->getOpenedCount(), expected);
    }
    agent->close();
  });
}

TEST_P(HttpVersions, AgentTimeoutAffectsOnlyOneRequest) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    co_await request("GET", "/hello", agent)->end();
    std::shared_ptr<ClientRequest> never = request("GET", "/never", agent);
    never->setTimeout(1);
    Future<Response> neverResponse = never->end();
    Future<Response> slow = request("GET", "/slow", agent)->end();
    int code = 0;
    try {
      co_await neverResponse;
    } catch (const FutureError &e) {
      code = e.error.code();
    }
    EXPECT_EQ(code, UV_ETIMEDOUT);
    Response response = co_await slow;
    EXPECT_EQ(response->getBody(), "slow");
    response = co_await request("GET", "/hello", agent)->end();
    EXPECT_EQ(response->getBody(), "hello");
    agent->close();
  });
}

TEST_P(HttpVersions, AgentTimeoutInQueue) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    std::vector<Future<Response>> pending;
    for (int i = 0; i < 130; ++i) { // the last ones are never sent by HTTP/2 and HTTP/3
      std::shared_ptr<ClientRequest> never = request("GET", "/never", agent);
      never->setTimeout(1);
      pending.push_back(never->end());
    }
    int timeouts = 0;
    for (Future<Response> &response : pending) {
      try {
        co_await response;
      } catch (const FutureError &e) {
        timeouts += e.error.code() == UV_ETIMEDOUT;
      }
    }
    EXPECT_EQ(timeouts, 130);
    Response response = co_await request("GET", "/hello", agent)->end();
    EXPECT_EQ(response->getBody(), "hello");
    agent->close();
  });
}

TEST_P(HttpVersions, AgentAfterServerRestart) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    co_await request("GET", "/hello", agent)->end();
    co_await server->close();
    server = createServer();
    EXPECT_TRUE(listen(server));
    // The client doesn't know yet that the connection is closed
    Response response = co_await request("GET", "/hello", agent)->end();
    EXPECT_EQ(response->getBody(), "hello");
    EXPECT_EQ(agent->getOpenedCount(), 2u);

    co_await server->close();
    server = createServer();
    EXPECT_TRUE(listen(server));
    co_await delay(loop, 50);
    response = co_await request("POST", "/echo", agent)->end("again");
    EXPECT_EQ(response->getBody(), "again");
    EXPECT_EQ(agent->getOpenedCount(), 3u);
    agent->close();
  });
}

TEST_P(HttpVersions, AgentIdleTimeout) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    agent->setIdleTimeout(1);
    co_await request("GET", "/hello", agent)->end();
    co_await delay(loop, 1500);
    co_await request("GET", "/hello", agent)->end();
    EXPECT_EQ(agent->getOpenedCount(), 2u);
    agent->close();
  });
}

TEST_P(HttpVersions, AgentSeparatesTlsSettings) {
  if (std::string(GetParam().schema) != "https") {
    GTEST_SKIP();
  }
  runTest([this]() -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    std::shared_ptr<ClientRequest> unverified = request("GET", "/hello", agent);
    unverified->setCaFile("");
    unverified->setVerifyPeer(false);
    co_await unverified->end();
    // The connection that was not verified must not be used here
    std::shared_ptr<ClientRequest> untrusted = request("GET", "/hello", agent);
    untrusted->setCaFile("");
    bool failed = false;
    try {
      co_await untrusted->end();
    } catch (const FutureError &) {
      failed = true;
    }
    EXPECT_TRUE(failed);
    agent->close();
  });
}

TEST_P(HttpVersions, AgentConnectionRefused) {
  runTest([this]() -> Future<void> {
    co_await server->close();
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    std::vector<Future<Response>> pending;
#ifdef _WIN32
    // libuv drops the error of a refused UDP packet (WSAECONNRESET), so the QUIC handshake times out
    const bool timesOut = GetParam().version == HttpVersion::Http3;
#else
    const bool timesOut = false;
#endif
    for (int i = 0; i < 3; ++i) {
      std::shared_ptr<ClientRequest> pendingRequest = request("GET", "/hello", agent);
      if (timesOut) {
        pendingRequest->setTimeout(1);
      }
      pending.push_back(pendingRequest->end());
    }
    int refused = 0;
    int failed = 0;
    for (Future<Response> &response : pending) {
      try {
        co_await response;
      } catch (const FutureError &e) {
        refused += e.error.code() == UV_ECONNREFUSED;
        ++failed;
      }
    }
    EXPECT_EQ(failed, 3);
    EXPECT_EQ(refused, timesOut ? 0 : 3);
    EXPECT_EQ(agent->getOpenedCount(), 0u);
    agent->close();
  });
}

TEST_P(HttpVersions, AgentDoesNotKeepLoopRunning) {
  std::shared_ptr<Agent> agent = Agent::Create(loop);
  bool done = false;
  // The server runs on other loop, because it keeps its loop running
  server->close();
  loop->run();
  server.reset(); // closed, and TearDown() must not close it again on the next loop
  std::promise<void> started;
  std::shared_ptr<Loop> serverLoop;
  std::shared_ptr<Server> otherServer;
  std::thread thread([&]() {
    serverLoop = loop = Loop::Create();
    otherServer = createServer();
    EXPECT_TRUE(listen(otherServer));
    started.set_value();
    serverLoop->run();
    otherServer.reset();
    serverLoop.reset();
  });
  started.get_future().wait();
  std::shared_ptr<Loop> clientLoop = Loop::Create();
  agent = Agent::Create(clientLoop);
  loop = clientLoop;
  request("GET", "/hello", agent)->end().then([&done](Response) { done = true; });
  const uint64_t start = uv_hrtime();
  clientLoop->run();
  EXPECT_TRUE(done);
  EXPECT_LT((uv_hrtime() - start) / 1000000, 5000u);
  agent->close();
  clientLoop->run();
  otherServer->getLoop()->post([&otherServer]() { otherServer->close(); });
  thread.join();
}

TEST_P(HttpVersions, WebSocket) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<WebSocket> socket = co_await connect("/ws", {"echo", "chat"});
    EXPECT_EQ(socket->protocol(), "echo");
    auto inbox = std::make_shared<Inbox>(loop, socket);
    socket->send("who");
    EXPECT_EQ((co_await receive(inbox)).first, "http/" + std::to_string(GetParam().major));
    co_await socket->send("h\xc3\xa9llo \xe2\x9c\x93");
    EXPECT_EQ(co_await receive(inbox), std::make_pair(std::string("h\xc3\xa9llo \xe2\x9c\x93"), false));
    // Larger than 65535: the 64-bit length
    std::string big(200000, 0);
    for (size_t i = 0; i < big.size(); ++i) {
      big[i] = static_cast<char>(i * 7);
    }
    socket->send(big, true);
    socket->send("");
    const std::pair<std::string, bool> echoed = co_await receive(inbox);
    EXPECT_TRUE(echoed.first == big);
    EXPECT_TRUE(echoed.second);
    EXPECT_EQ((co_await receive(inbox)).first, "");
    co_await socket->ping("p");

    // The server closes
    socket->send("bye");
    co_await socket->closed();
    EXPECT_EQ(inbox->closeCode, 4000);
    EXPECT_EQ(inbox->closeReason, "bye");
    EXPECT_FALSE(socket->isOpen());
    EXPECT_TRUE(inbox->messages.empty());
  });
}

TEST_P(HttpVersions, WebSocketClientCloses) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<WebSocket> socket = co_await connect("/ws");
    EXPECT_EQ(socket->protocol(), "");
    auto inbox = std::make_shared<Inbox>(loop, socket);
    socket->send("one");
    EXPECT_EQ((co_await receive(inbox)).first, "one");
    socket->close(1000, "done");
    co_await socket->closed();
    EXPECT_EQ(inbox->closeCode, 1000);
    EXPECT_EQ(inbox->closeReason, ""); // the close of the server: the same code, as browsers report it

    // Too large for the server
    socket = co_await connect("/ws");
    inbox = std::make_shared<Inbox>(loop, socket);
    socket->send(std::string(300001, 'x'));
    co_await socket->closed();
    EXPECT_EQ(inbox->closeCode, WebSocket::TooBig);

    // Not a handshake
    Response response = co_await request("GET", "/ws")->end();
    EXPECT_EQ(response->getStatusCode(), 400u);
  });
}

TEST_P(HttpVersions, WebSocketEndsWithServer) {
  runTest([this]() -> Future<void> {
    std::shared_ptr<WebSocket> socket = co_await connect("/ws");
    auto inbox = std::make_shared<Inbox>(loop, socket);
    socket->send("one");
    EXPECT_EQ((co_await receive(inbox)).first, "one");
    server->close();
    co_await socket->closed();
    EXPECT_EQ(inbox->closeCode, WebSocket::Abnormal);
    co_await socket->send("late")
        .then([]() { ADD_FAILURE() << "sent after the close"; })
        .error([](const FutureError &) {});
  });
}

// Not an #if in the arguments of a macro: the standard leaves it undefined, and MSVC refuses it
const Param AllVersions[] = {
    Param{"Http1", "http", HttpVersion::Http1, 1},  Param{"Http1Tls", "https", HttpVersion::Http1, 1},
    Param{"Http2", "http", HttpVersion::Http2, 2},  Param{"Http2Tls", "https", HttpVersion::Auto, 2},
#if NNATIVE_HTTP3
    Param{"Http3", "https", HttpVersion::Http3, 3},
#endif
};

INSTANTIATE_TEST_SUITE_P(All,
                         HttpVersions,
                         ::testing::ValuesIn(AllVersions),
                         [](const ::testing::TestParamInfo<Param> &info) { return info.param.name; });

namespace {

/// Send raw data to a server and return everything that is received
std::string exchange(const std::vector<std::string> &parts) {
  std::shared_ptr<Loop> loop = Loop::Create();
  std::shared_ptr<Server> server = Server::Create(loop);
  server->getSync("/a", [](std::shared_ptr<ServerConnection> c) { c->getResponse().end("A"); });
  server->get("/b", [loop](std::shared_ptr<ServerConnection> c) -> Future<void> {
    co_await delay(loop, 10);
    co_await c->getResponse().end("B");
  });
  server->postSync("/echo", [](std::shared_ptr<ServerConnection> c) {
    c->getResponse().end(c->getRequest().getBody());
  });
  server->setIdleConnectionTimeout(1);
  int port = 20100;
  while (port < 20200 && !server->listen("127.0.0.1", port)) {
    ++port;
  }
  std::string received;
  std::shared_ptr<net::Tcp> tcp = net::Tcp::Create(loop);
  [](std::shared_ptr<Loop> loop, std::shared_ptr<net::Tcp> tcp, std::shared_ptr<Server> server, int port,
     std::vector<std::string> parts, std::string &received) -> Future<void> {
    co_await tcp->connect("127.0.0.1", port);
    tcp->nodelay(true);
    tcp->readStart([tcp, server, &received](const char *buf, ssize_t len) {
      if (len > 0) {
        received.append(buf, len);
      } else {
        tcp->readStop();
        tcp->close();
        server->close();
      }
    });
    for (const std::string &part : parts) {
      co_await tcp->write(part);
      co_await delay(loop, 5);
    }
  }(loop, tcp, server, port, parts, received);
  loop->run();
  return received;
}

size_t count(const std::string &text, const std::string &what) {
  size_t result = 0;
  for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + what.size())) {
    ++result;
  }
  return result;
}

} /* namespace */

// exchange() ends only when the server closes the connection, so all these tests check also the idle timeout

TEST(Http1Server, PipelineKeepsOrder) {
  const std::string result = exchange({"GET /b HTTP/1.1\r\nHost: x\r\n\r\nGET /a HTTP/1.1\r\nHost: x\r\n\r\n"});
  EXPECT_EQ(count(result, "200 OK"), 2u);
  EXPECT_LT(result.find("\r\n\r\nB"), result.find("\r\n\r\nA"));
}

TEST(Http1Server, SplitRequest) {
  const std::string result = exchange(
      {"PO", "ST /ec", "ho HTTP/1.1\r\nHo", "st: x\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nab", "c\r\n2\r\nde\r\n0\r\n\r\n"});
  EXPECT_NE(result.find("\r\n\r\nabcde"), std::string::npos) << result;
}

TEST(Http1Server, InvalidRequest) { EXPECT_EQ(count(exchange({"NOT HTTP\r\n\r\n"}), "HTTP/1.1 400"), 1u); }

TEST(Http1Server, HeaderLimit) {
  EXPECT_EQ(count(exchange({"GET /a HTTP/1.1\r\nX: " + std::string(100 * 1024, 'x')}), "HTTP/1.1 431"), 1u);
}

TEST(Http1Server, ConnectionClose) {
  const std::string result = exchange({"GET /a HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"});
  EXPECT_NE(result.find("Connection: close"), std::string::npos);
}

TEST(Http1Server, IncompleteHttp2Preface) { EXPECT_EQ(exchange({"PRI * HT"}), ""); }

// Two timeouts at once: the idle connection is closed after 1 second, the one waiting for its response after 2
TEST(Http1Server, TwoTimeouts) {
  std::shared_ptr<Loop> loop = Loop::Create();
  std::shared_ptr<Server> server = Server::Create(loop);
  server->get("/never",
              [loop](std::shared_ptr<ServerConnection>) -> Future<void> { return Promise<void>(loop).getFuture(); });
  server->setIdleConnectionTimeout(1);
  server->setResponseTimeout(2);
  int port = 20200;
  while (port < 20300 && !server->listen("127.0.0.1", port)) {
    ++port;
  }
  const uint64_t start = uv_now(loop->get());
  uint64_t idleClosed = 0;
  uint64_t waitingClosed = 0;
  auto open = [&](const std::string &request, uint64_t &closedAt) {
    std::shared_ptr<net::Tcp> tcp = net::Tcp::Create(loop);
    tcp->connect("127.0.0.1", port).then([&, tcp, request]() {
      tcp->readStart([&, tcp](const char *, ssize_t len) {
        if (len < 0) {
          closedAt = uv_now(loop->get());
          tcp->readStop(); // releases this callback, which keeps the socket
          tcp->close();
          if (idleClosed != 0 && waitingClosed != 0) {
            server->close();
          }
        }
      });
      if (!request.empty()) {
        tcp->write(request);
      }
    });
  };
  open("", idleClosed);
  open("GET /never HTTP/1.1\r\nHost: a\r\n\r\n", waitingClosed);
  loop->run();
  EXPECT_GE(idleClosed - start, 1000u);
  EXPECT_LT(idleClosed - start, 1900u);
  EXPECT_GE(waitingClosed - start, 2000u);
  EXPECT_LT(waitingClosed - start, 2900u);
}

namespace {

/// HTTP/1.1 server with predefined answers, to test what the real one doesn't do
struct RawServer {
  typedef std::function<void(std::shared_ptr<net::Socket>, int connection, int request)> Handler;

  RawServer(std::shared_ptr<Loop> loop, Handler handler, std::shared_ptr<tls::Context> context = {})
      : listener(net::Tcp::Create(loop)) {
    for (port = 20200; port < 20300; ++port) {
      if (listener->bind("127.0.0.1", port) && listener->listen([this, loop, handler, context](Error) {
            std::shared_ptr<net::Tcp> tcp = net::Tcp::Create(loop);
            listener->accept(tcp);
            std::shared_ptr<net::Socket> socket =
                context ? tls::CreateServerSocket(tcp, context) : net::Socket::Create(tcp);
            const int connection = ++connections;
            std::shared_ptr<int> requests = std::make_shared<int>(0);
            socket->start([](const Error &) {},
                          [socket, handler, connection, requests](const char *, ssize_t len) {
                            if (len < 0) {
                              socket->close();
                            } else {
                              handler(socket, connection, ++*requests);
                            }
                          });
          })) {
        return;
      }
      listener->close();
      listener = net::Tcp::Create(loop);
    }
  }

  std::string url() const { return "127.0.0.1:" + std::to_string(port) + "/"; }

  std::shared_ptr<net::Tcp> listener;
  int port;
  int connections = 0;
};

std::string answer(const std::string &body, const std::string &headers = "") {
  return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + headers + "\r\n" + body;
}

/// Send requests one after other, return the bodies or "error"
std::vector<std::string> sendAll(const std::vector<std::string> &methods, RawServer::Handler handler, int &connections) {
  std::shared_ptr<Loop> loop = Loop::Create();
  RawServer server(loop, handler);
  std::vector<std::string> results;
  [](std::shared_ptr<Loop> loop, RawServer &server, std::vector<std::string> methods,
     std::vector<std::string> &results) -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    for (const std::string &method : methods) {
      try {
        Response response = co_await agent->request(method, "http://" + server.url())->end();
        results.push_back(response->getBody());
      } catch (const FutureError &) {
        results.push_back("error");
      }
      co_await delay(loop, 5);
    }
    agent->close();
    server.listener->close();
  }(loop, server, methods, results);
  loop->run();
  connections = server.connections;
  return results;
}

typedef std::vector<std::string> Strings;

} /* namespace */

TEST(Http1Agent, RepeatsOnlySafeRequests) {
  // The server closes a used connection when it receives a new request, like it would happen in a race
  auto handler = [](std::shared_ptr<net::Socket> socket, int connection, int request) {
    if (request == 1) {
      socket->write(answer(std::to_string(connection)));
    } else {
      socket->close();
    }
  };
  int connections = 0;
  EXPECT_EQ(sendAll({"GET", "GET", "GET"}, handler, connections), Strings({"1", "2", "3"}));
  EXPECT_EQ(connections, 3);
  EXPECT_EQ(sendAll({"GET", "POST", "POST"}, handler, connections), Strings({"1", "error", "2"}));
}

TEST(Http1Agent, DoesNotRepeatAfterPartialResponse) {
  int connections = 0;
  EXPECT_EQ(sendAll({"GET", "GET"},
                    [](std::shared_ptr<net::Socket> socket, int, int request) {
                      socket->write(request == 1 ? answer("ok") : "HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\npart");
                      if (request == 2) {
                        socket->close();
                      }
                    },
                    connections),
            Strings({"ok", "error"}));
  EXPECT_EQ(connections, 1);
}

TEST(Http1Agent, DoesNotReuseUncleanConnection) {
  int connections = 0;
  // Data after the response must not be taken as the next response
  EXPECT_EQ(sendAll({"GET", "GET"},
                    [](std::shared_ptr<net::Socket> socket, int, int) { socket->write(answer("ok") + answer("bad")); },
                    connections),
            Strings({"ok", "ok"}));
  EXPECT_EQ(connections, 2);
  EXPECT_EQ(sendAll({"GET", "GET"},
                    [](std::shared_ptr<net::Socket> socket, int, int) {
                      socket->write(answer("ok", "Connection: close\r\n"));
                    },
                    connections),
            Strings({"ok", "ok"}));
  EXPECT_EQ(connections, 2);
  EXPECT_EQ(sendAll({"GET", "GET"},
                    [](std::shared_ptr<net::Socket> socket, int, int) {
                      socket->write(answer("ok", "Keep-Alive: timeout=1\r\n"));
                    },
                    connections),
            Strings({"ok", "ok"}));
  EXPECT_EQ(connections, 2);
}

TEST(Http1Agent, AutoVersionWithoutHttp2) {
  // All requests wait for the first handshake, then they find out that the connection cannot be shared
  std::shared_ptr<Loop> loop = Loop::Create();
  RawServer server(loop, [](std::shared_ptr<net::Socket> socket, int, int) { socket->write(answer("ok")); },
                   tls::Context::CreateServer(Cert, Key, {"http/1.1"}));
  int received = 0;
  [](std::shared_ptr<Loop> loop, RawServer &server, int &received) -> Future<void> {
    std::shared_ptr<Agent> agent = Agent::Create(loop);
    for (int round = 0; round < 2; ++round) {
      std::vector<Future<Response>> pending;
      for (int i = 0; i < 5; ++i) {
        std::shared_ptr<ClientRequest> request = agent->request("GET", "https://" + server.url());
        request->setCaFile(Cert);
        pending.push_back(request->end());
      }
      for (Future<Response> &future : pending) {
        Response response = co_await future;
        received += response->getBody() == "ok" && response->getHttpMajor() == 1;
      }
    }
    EXPECT_EQ(agent->getOpenedCount(), 5u);
    agent->close();
    server.listener->close();
  }(loop, server, received);
  loop->run();
  EXPECT_EQ(received, 10);
}

TEST(OutgoingMessage, RefusesHeaderInjection) {
  std::shared_ptr<ClientRequest> request = ClientRequest::Create(Loop::Create(), "GET", "http://localhost/");
  EXPECT_THROW(request->setHeader("X", "a\r\nInjected: b"), Exception);
  EXPECT_THROW(request->setHeader("X\r\nInjected", "a"), Exception);
}

TEST(UrlObject, Parse) {
  UrlObject url;
  url.parse("https://user@[::1]:8443/a/b?x=1#f");
  EXPECT_EQ(url.schema(), "https");
  EXPECT_EQ(url.host(), "::1");
  EXPECT_EQ(url.port(), 8443);
  EXPECT_EQ(url.path(), "/a/b");
  EXPECT_EQ(url.query(), "x=1");
  EXPECT_EQ(url.fragment(), "f");
  url.parse("/only/path");
  EXPECT_FALSE(url.hasHost());
  EXPECT_EQ(url.path(), "/only/path");
  for (const char *invalid : {"", "a b", "http://", "http://a:99999/", "http://a:b/", "relative"}) {
    EXPECT_THROW(url.parse(std::string(invalid)), UrlParseException) << invalid;
  }
}
