#include "gtest/gtest.h"
#include <native/native.hpp>

// The same handlers must work with all the HTTP versions. The certificate is only for tests.

using namespace native;
using namespace native::http;

namespace {

const std::string Cert("test/fixtures/cert.pem");
const std::string Key("test/fixtures/key.pem");

struct Param {
  const char *name;
  const char *schema;
  HttpVersion version;
  int major;
};

typedef std::shared_ptr<ClientResponse> Response;

} /* namespace */

class HttpVersions : public ::testing::TestWithParam<Param> {
protected:
  void SetUp() override {
    loop = Loop::Create();
    server = Server::Create(loop);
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
    server->onError([this](const Error &e) { serverError = e.str(); });

    const bool secure = std::string(GetParam().schema) == "https";
    for (port = 20000; port < 20100; ++port) {
      if (!secure ? server->listen("127.0.0.1", port)
                  : GetParam().version == HttpVersion::Http3 ? server->listenQuic("127.0.0.1", port, Cert, Key)
                                                             : server->listenTls("127.0.0.1", port, Cert, Key)) {
        return;
      }
    }
    FAIL() << "no free port";
  }

  std::shared_ptr<ClientRequest> request(const std::string &method, const std::string &path) {
    std::shared_ptr<ClientRequest> result = ClientRequest::Create(
        loop, method, std::string(GetParam().schema) + "://127.0.0.1:" + std::to_string(port) + path);
    result->setHttpVersion(GetParam().version);
    result->setCaFile(Cert);
    result->setTimeout(10);
    return result;
  }

  /// Run a test coroutine, then close the server
  void runTest(std::function<Future<void>()> test) {
    bool finished = false;
    std::shared_ptr<Server> currentServer = server;
    test()
        .error([](const FutureError &e) { ADD_FAILURE() << e.message(); })
        .finally([&finished, currentServer]() {
          finished = true;
          currentServer->close();
        });
    loop->run();
    EXPECT_TRUE(finished);
  }

  std::shared_ptr<Loop> loop;
  std::shared_ptr<Server> server;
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

INSTANTIATE_TEST_SUITE_P(All,
                         HttpVersions,
                         ::testing::Values(Param{"Http1", "http", HttpVersion::Http1, 1},
                                           Param{"Http1Tls", "https", HttpVersion::Http1, 1},
                                           Param{"Http2", "http", HttpVersion::Http2, 2},
                                           Param{"Http2Tls", "https", HttpVersion::Auto, 2}
#if NNATIVE_HTTP3
                                           ,
                                           Param{"Http3", "https", HttpVersion::Http3, 3}
#endif
                                           ),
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
