#include <gmock/gmock.h>
#include <native/native.hpp>

using namespace native;

bool cbCallGet(const std::string &uriTemplate, const std::string &uri, const bool iFullMatch) {
  auto loop = Loop::Create();
  std::weak_ptr<Loop> loopWeak = loop;
  std::shared_ptr<http::Server> server = http::Server::Create();
  std::weak_ptr<http::Server> serverWeak = server;
  bool called = false;
  std::string bodyText("TestData body");

  server->getSync(uriTemplate, [&called, loopWeak, bodyText](std::shared_ptr<http::ServerConnection> connection) {
    called = true;
    http::ServerResponse &res = connection->getResponse();
    res.setStatus(200);
    res.setHeader("Content-Type", "text/plain");
    res.end(bodyText);
  });

  bool retVal = server->listen("0.0.0.0", 8080);
  EXPECT_EQ(true, retVal);

  // Send request
  http::get(loopWeak.lock(), "http://127.0.0.1:8080" + uri)
      .then([](std::shared_ptr<http::ClientResponse> res) { NNATIVE_INFO("response status:" << res->getStatusCode()); })
      .error([](const FutureError &err) {
        NNATIVE_INFO("error:" << err.message());
        // an error is not expected
        EXPECT_EQ(true, false);
      })
      .finally([serverWeak]() { serverWeak.lock()->close(); });

  loop->run();
  return called;
};

TEST(ServerPlugin, get) {

  const bool expectTrue = true;
  const bool expectFalse = false;

  EXPECT_EQ(expectTrue, cbCallGet("/", "", true));
  EXPECT_EQ(expectTrue, cbCallGet("", "/", true));
  EXPECT_EQ(expectTrue, cbCallGet("/", "/", true));
  EXPECT_EQ(expectTrue, cbCallGet("/test", "/test", true));
  EXPECT_EQ(expectTrue, cbCallGet("/test", "/test?a=true", true));
  EXPECT_EQ(expectFalse, cbCallGet("/test", "/tests", true));
  EXPECT_EQ(expectFalse, cbCallGet("/test", "/tes", true));
  EXPECT_EQ(expectFalse, cbCallGet("/test", "/test/a", true));
  // Not a literal: the text is a regular expression
  EXPECT_EQ(expectTrue, cbCallGet("/a.c", "/abc", true));
  EXPECT_EQ(expectTrue, cbCallGet("/a.c", "/a.c", true));
  EXPECT_EQ(expectFalse, cbCallGet("/a.c", "/ac", true));
}

TEST(ServerPlugin, uriTemplateValues) {
  auto loop = Loop::Create();
  std::weak_ptr<Loop> loopWeak = loop;
  std::shared_ptr<http::Server> server = http::Server::Create();
  std::weak_ptr<http::Server> serverWeak = server;
  bool calledCallback1 = false;
  bool calledCallback2 = false;
  std::string bodyText("TestData body");

  server->getSync("/:key1", [&calledCallback1, loopWeak, bodyText](std::shared_ptr<http::ServerConnection> connection) {
    calledCallback1 = true;
    http::ServerResponse &res = connection->getResponse();
    res.setStatus(200);
    res.setHeader("Content-Type", "text/plain");
    // Do not send the response to call the second callback
    std::string expectedValue("value1");
    EXPECT_EQ(connection->getRequest().getUriTemplateValues()["key1"].getString(), expectedValue);
  });

  server->getSync("/:key2", [&calledCallback2, loopWeak, bodyText](std::shared_ptr<http::ServerConnection> connection) {
    calledCallback2 = true;
    http::ServerResponse &res = connection->getResponse();
    res.end(bodyText);
    std::string expectedValue("value1");
    EXPECT_EQ(connection->getRequest().getUriTemplateValues()["key2"].getString(), expectedValue);
    EXPECT_EQ(connection->getRequest().getUriTemplateValues()["key1"].getString(), expectedValue);
  });

  bool retVal = server->listen("0.0.0.0", 8080);
  EXPECT_EQ(true, retVal);

  // Send request
  http::get(loop, "http://127.0.0.1:8080/value1")
      .then([](std::shared_ptr<http::ClientResponse> res) { NNATIVE_INFO("response status:" << res->getStatusCode()); })
      .error([](const FutureError &err) {
        NNATIVE_INFO("error:" << err.message());
        // an error is not expected
        EXPECT_EQ(true, false);
      })
      .finally([serverWeak]() { serverWeak.lock()->close(); });

  EXPECT_FALSE(calledCallback1);
  EXPECT_FALSE(calledCallback2);
  loop->run();
  EXPECT_TRUE(calledCallback1);
  EXPECT_TRUE(calledCallback2);
}

// Plugins and use callbacks match whole segments at the start of the path, run before the methods, and stop the chain
// once one sends the response
TEST(ServerPlugin, Mounting) {
  auto loop = Loop::Create();
  std::shared_ptr<http::Server> server = http::Server::Create(loop);
  std::vector<std::string> calls;

  server->useSync("/", [&calls](std::shared_ptr<http::ServerConnection> c) {
    calls.push_back("use /");
    c->getResponse().setHeader("X-Use", "1");
  });
  auto api = std::make_shared<http::ServerPlugin>(loop);
  api->getSync("/users/:id", [&calls](std::shared_ptr<http::ServerConnection> c) {
    calls.push_back("api users " + c->getRequest().getUriTemplateValues()["id"].getString() + " v" +
                    c->getRequest().getUriTemplateValues()["version"].getString());
    c->getResponse().end("user");
  });
  server->use("/api/:version", api);
  server->useSync("/admin", [&calls](std::shared_ptr<http::ServerConnection> c) {
    calls.push_back("use /admin");
    c->getResponse().setStatus(401);
    c->getResponse().end();
  });
  server->getSync("/admin/x", [&calls](std::shared_ptr<http::ServerConnection>) { calls.push_back("admin x"); });
  // A use callback that finishes later: the method runs after it
  server->use("/slow", [&calls, loop](std::shared_ptr<http::ServerConnection>) -> Future<void> {
    co_await delay(loop, 1);
    calls.push_back("use /slow");
  });
  server->getSync("/slow/x", [&calls](std::shared_ptr<http::ServerConnection> c) {
    calls.push_back("slow x");
    c->getResponse().end("slow");
  });
  EXPECT_THROW(server->addMethod("NOPE", "/", nullptr), std::invalid_argument);
  ASSERT_TRUE(server->listen("127.0.0.1", 8080));

  std::vector<std::string> results;
  const auto get = [&](const std::string &path) -> Future<void> {
    std::shared_ptr<http::ClientResponse> response = co_await http::get(loop, "http://127.0.0.1:8080" + path);
    results.push_back(path + " " + std::to_string(response->getStatusCode()) + " " + response->getBody() + " " +
                      response->getHeader("X-Use"));
  };
  // Kept until the loop ends: the coroutine uses its captures
  const auto test = [&]() -> Future<void> {
    co_await get("/api/v2/users/42");
    co_await get("/apix/v2/users/42");
    co_await get("/admin/x");
    co_await get("/slow/x");
  };
  test()
      .error([](const FutureError &e) { ADD_FAILURE() << e.message(); })
      .finally([server]() { server->close(); });
  loop->run();

  EXPECT_EQ(results, (std::vector<std::string>{"/api/v2/users/42 200 user 1", "/apix/v2/users/42 404  1",
                                               "/admin/x 401  1", "/slow/x 200 slow 1"}));
  EXPECT_EQ(calls, (std::vector<std::string>{"use /", "api users 42 vv2", "use /", "use /", "use /admin", "use /",
                                             "use /slow", "slow x"}));
}
