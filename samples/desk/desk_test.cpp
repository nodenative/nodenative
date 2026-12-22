// The desk sample end to end: its config (desk.yaml), its nodes and the HTTP API that its UI uses.
#include "desk.hpp"

#include <native/crypto/utils.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/Main.hpp>
#include <native/native.hpp>

#include <gtest/gtest.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

using namespace native;
using namespace native::engine;

namespace {

/// A port that is free now
int freePort() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t length = sizeof(address);
  ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address));
  ::getsockname(fd, reinterpret_cast<sockaddr *>(&address), &length);
  ::close(fd);
  return ntohs(address.sin_port);
}

struct Reply {
  int status = 0;
  std::string body;
};

/// A request from a loop of the test's thread, as the UI sends it: Basic auth with name:password, JSON
Reply request(const std::string &method,
              const std::string &url,
              const std::string &user,
              const std::string &body = {}) {
  std::shared_ptr<Loop> loop = Loop::Create();
  Reply reply;
  std::shared_ptr<http::ClientRequest> request = http::ClientRequest::Create(loop, method, url);
  request->setTimeout(10);
  if (!user.empty()) {
    request->setHeader("Authorization", "Basic " + crypto::base64Encode(user));
  }
  if (!body.empty()) {
    request->setHeader("Content-Type", "application/json");
  }
  request->end(body)
      .then([&reply](std::shared_ptr<http::ClientResponse> response) {
        reply.status = response->getStatusCode();
        reply.body = response->getBody();
      })
      .error([&url](const FutureError &e) { ADD_FAILURE() << url << ": " << e.message(); });
  loop->run();
  return reply;
}

bool waitFor(const std::function<bool()> &condition) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return true;
}

bool has(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

/// The engine of samples/desk/desk.yaml, on a free port, with a UI of one file
class Desk : public ::testing::Test {
protected:
  void SetUp() override {
    _ui = std::filesystem::temp_directory_path() / ("desk-ui-" + std::to_string(::getpid()));
    std::filesystem::create_directories(_ui);
    std::ofstream(_ui / "index.html") << "<html>desk</html>";
    const int port = freePort();
    _base = "http://127.0.0.1:" + std::to_string(port);
    MainOptions options;
    options.config = "samples/desk/desk.yaml";
    options.vars = {{"ui", _ui.string()}, {"httpPort", std::to_string(port)}};
    _engine = std::make_unique<Engine>(Registry::instance());
    _engine->configure(loadMainConfig(options));
    _engine->start();
  }
  void TearDown() override {
    _engine->stop();
    std::filesystem::remove_all(_ui);
  }

  Reply get(const std::string &path, const std::string &user = "trader:trader") {
    return request("GET", _base + path, user);
  }
  Reply post(const std::string &path, const std::string &body, const std::string &user = "trader:trader") {
    return request("POST", _base + path, user, body);
  }
  /// The events of the blotter stream after a number, as the UI's long poll gets them
  std::string blotter(uint64_t after = 0) {
    return get("/api/stream/blotter/poll?timeout=0&after=" + std::to_string(after)).body;
  }

  std::filesystem::path _ui;
  std::string _base;
  std::unique_ptr<Engine> _engine;
};

} // namespace

TEST_F(Desk, UsersAndRoles) {
  EXPECT_EQ(get("/api/me", "").status, 401);
  EXPECT_EQ(get("/api/me", "trader:wrong").status, 401);
  Reply me = get("/api/me");
  EXPECT_EQ(me.status, 200);
  EXPECT_EQ(me.body, "{\"name\":\"trader\",\"roles\":[\"trader\",\"viewer\"]}\n");
  EXPECT_EQ(get("/api/me", "viewer:viewer").body, "{\"name\":\"viewer\",\"roles\":[\"viewer\"]}\n");
  // A viewer reads, and can't send orders
  EXPECT_EQ(get("/api/ref/instruments", "viewer:viewer").status, 200);
  EXPECT_EQ(post("/api/orders/Orders/AAPL", R"({"orderId": 1, "qty": 1, "side": 1})", "viewer:viewer").status, 403);
  EXPECT_EQ(get("/api/latest/Quotes/AAPL", "").status, 401);
  // The UI is for everybody: its login page asks for the user
  Reply page = request("GET", _base + "/", "");
  EXPECT_EQ(page.status, 200);
  EXPECT_EQ(page.body, "<html>desk</html>");
}

TEST_F(Desk, ReferenceDataAndSymbols) {
  const Reply instruments = get("/api/ref/instruments");
  EXPECT_EQ(instruments.status, 200);
  EXPECT_TRUE(has(instruments.body, R"({"name":"AAPL","description":"Apple","currency":"USD","refPrice":195.5,)"))
      << instruments.body;
  EXPECT_TRUE(has(get("/api/ref/instrument?name=VOD").body, R"("lot":100)"));
  EXPECT_EQ(get("/api/ref/instrument?name=XXX").body, "[]\n");
  EXPECT_TRUE(has(get("/api/symbols/main/symbols?limit=100").body, R"("size":10)"));
  EXPECT_EQ(get("/api/symbols/main/symbols/MSFT").body, "{\"id\":1,\"symbol\":{\"name\":\"MSFT\"}}\n");
  // Only an admin adds a symbol
  EXPECT_EQ(post("/api/admin/symbols/main/symbols", R"({"name": "IBM"})").status, 403);
  EXPECT_EQ(post("/api/admin/symbols/main/symbols", R"({"name": "IBM"})", "admin:admin").body,
            "{\"id\":10,\"created\":true}\n");
}

// An order at the market is filled at the quote: an execution, a position, and the latency of the matcher
TEST_F(Desk, OrdersExecutionsPositions) {
  ASSERT_TRUE(waitFor([&] { return get("/api/latest/Quotes/AAPL").status == 200; })) << "a first quote";
  const Reply quote = get("/api/latest/Quotes/AAPL");
  EXPECT_TRUE(has(quote.body, R"("message":{"time":)")) << quote.body;

  Reply published = post("/api/orders/Orders/AAPL", R"({"orderId": 1, "qty": 10, "side": 1, "trader": "ann"})");
  EXPECT_EQ(published.status, 200) << published.body;
  EXPECT_EQ(published.body, "{\"published\":1}\n");
  ASSERT_TRUE(waitFor([&] { return has(blotter(), R"("orderId":1,)"); }));
  std::string events = blotter();
  EXPECT_TRUE(has(events, R"("message":"Executions","symbol":"AAPL")")) << events;
  EXPECT_TRUE(has(events, R"("qty":10,"side":1,"status":1,"trader":"ann","text":"")")) << events;
  ASSERT_TRUE(waitFor([&] { return has(get("/api/latest/Positions/AAPL").body, R"("qty":10,)"); }));

  // Sold again: flat, with a realized profit or loss
  post("/api/orders/Orders/AAPL", R"({"orderId": 2, "qty": 10, "side": -1, "trader": "ann"})");
  ASSERT_TRUE(waitFor([&] { return has(get("/api/latest/Positions/AAPL").body, R"("qty":0,"avgPrice":0,)"); }))
      << get("/api/latest/Positions/AAPL").body;

  // A limit far from the market waits
  post("/api/orders/Orders/MSFT", R"({"orderId": 3, "qty": 5, "side": 1, "price": 1})");
  ASSERT_TRUE(waitFor([&] { return has(blotter(), R"("orderId":3,"price":1,"qty":5,"side":1,"status":0)"); }))
      << blotter();

  // The latency of the matcher, every second
  ASSERT_TRUE(waitFor([&] { return has(blotter(), R"("message":"Latency")"); }));
  EXPECT_TRUE(has(blotter(), R"("node":"matcher","stage":"order")")) << blotter();
}

TEST_F(Desk, RejectedOrders) {
  ASSERT_TRUE(waitFor([&] { return get("/api/latest/Quotes/VOD").status == 200; }));
  post("/api/orders/Orders/VOD", R"({"orderId": 1, "qty": 50, "side": 1})"); // lot 100
  post("/api/orders/Orders/VOD", R"({"orderId": 2, "qty": 100, "side": 0})");
  post("/api/orders/Orders/VOD", R"({"orderId": 3, "qty": 100, "side": 1, "price": 72.51})"); // tick 0.02
  post("/api/orders/Orders/VOD", R"({"orderId": 4, "qty": 200000, "side": 1})");              // maxQty 100000
  post("/api/orders/Orders", R"({"orderId": 5, "qty": 100, "side": 1})");                     // no instrument
  ASSERT_TRUE(waitFor([&] { return has(blotter(), R"("orderId":5,)"); })) << blotter();
  const std::string events = blotter();
  EXPECT_TRUE(
      has(events, R"("orderId":1,"price":0,"qty":50,"side":1,"status":2,"trader":"","text":"qty: a multiple of 100)"))
      << events;
  EXPECT_TRUE(has(events, R"("orderId":2,"price":0,"qty":100,"side":0,"status":2,"trader":"","text":"side is 1)"));
  EXPECT_TRUE(has(events, R"("orderId":3,"price":72.51,"qty":100,"side":1,"status":2,"trader":"","text":"price: )"));
  EXPECT_TRUE(has(events, R"("orderId":4,)") && has(events, R"(up to 100000")"));
  EXPECT_TRUE(
      has(events, R"("orderId":5,"price":0,"qty":100,"side":1,"status":2,"trader":"","text":"unknown instrument")"));
  // Invalid JSON never reaches the matcher
  EXPECT_EQ(post("/api/orders/Orders/VOD", R"({"orderId": 6, "quantity": 1})").status, 400);
}
