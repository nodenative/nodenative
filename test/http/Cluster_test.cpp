#include "../TestCerts.hpp"
#include "gtest/gtest.h"
#include <native/native.hpp>

#include <atomic>
#include <mutex>
#include <set>
#include <thread>

using namespace native;
using namespace native::http;

namespace {

const std::string Cert(testCert("cert.pem"));
const std::string Key(testCert("key.pem"));

struct Threads {
  std::mutex mutex;
  std::set<std::thread::id> ids;

  void add() {
    std::lock_guard<std::mutex> lock(mutex);
    ids.insert(std::this_thread::get_id());
  }
};

void setup(std::shared_ptr<Server> server, Threads &threads) {
  server->getSync("/", [&threads](std::shared_ptr<ServerConnection> c) {
    threads.add();
    c->getResponse().end("ok");
  });
  // The coroutine finds the loop of its own thread
  server->post("/echo", [&threads](std::shared_ptr<ServerConnection> c) -> Future<void> {
    threads.add();
    co_await c->getResponse().end(c->getRequest().getBody());
  });
}

Future<void> sendAll(std::shared_ptr<Loop> loop, std::string url, HttpVersion version, int &received) {
  std::vector<Future<std::shared_ptr<ClientResponse>>> pending;
  const std::string body(50000, 'x');
  for (int i = 0; i < 60; ++i) {
    // Without an agent, so each request has its own connection
    std::shared_ptr<ClientRequest> request =
        i % 2 == 0 ? ClientRequest::Create(loop, "GET", url) : ClientRequest::Create(loop, "POST", url + "echo");
    request->setHttpVersion(version);
    request->setCaFile(Cert);
    request->setTimeout(20);
    pending.push_back(request->end(i % 2 == 0 ? "" : body));
  }
  for (size_t i = 0; i < pending.size(); ++i) {
    std::shared_ptr<ClientResponse> response = co_await pending[i];
    received += response->getBody() == (i % 2 == 0 ? "ok" : body);
  }
}

void test(const std::string &schema, const HttpVersion version) {
  Threads threads;
  std::shared_ptr<Cluster> cluster =
      Cluster::Create([&threads](std::shared_ptr<Server> server) { setup(server, threads); }, 4);
  EXPECT_EQ(cluster->size(), 4u);
  int port = 20300;
  for (; port < 20400; ++port) {
    if (schema == "http" ? cluster->listen("127.0.0.1", port)
                         : version == HttpVersion::Http3 ? cluster->listenQuic("127.0.0.1", port, Cert, Key)
                                                         : cluster->listenTls("127.0.0.1", port, Cert, Key)) {
      break;
    }
  }
  ASSERT_LT(port, 20400);

  std::shared_ptr<Loop> loop = Loop::Create();
  int received = 0;
  sendAll(loop, schema + "://127.0.0.1:" + std::to_string(port) + "/", version, received)
      .error([](const FutureError &e) { ADD_FAILURE() << e.message(); });
  loop->run();
  EXPECT_EQ(received, 60);
#ifdef _WIN32
  EXPECT_EQ(threads.ids.size(), 1u) << "the first thread serves everything, see Cluster.hpp";
#else
  // 60 connections, it is improbable that a thread gets nothing even if they are distributed randomly
  EXPECT_EQ(threads.ids.size(), 4u);
#endif
  EXPECT_EQ(threads.ids.count(std::this_thread::get_id()), 0u);
  cluster->close();
  cluster->wait();
}

} /* namespace */

TEST(Cluster, Http1) { test("http", HttpVersion::Http1); }
TEST(Cluster, Http2Tls) { test("https", HttpVersion::Http2); }
#if NNATIVE_HTTP3
TEST(Cluster, Http3) { test("https", HttpVersion::Http3); }
#endif

TEST(Cluster, SetupError) {
  std::atomic<int> count(0);
  EXPECT_THROW(Cluster::Create(
                   [&count](std::shared_ptr<Server>) {
                     if (++count == 3) {
                       throw std::runtime_error("setup");
                     }
                   },
                   4),
               std::runtime_error);
  EXPECT_EQ(count, 3);
}

TEST(Cluster, ListenErrors) {
  std::shared_ptr<Cluster> cluster = Cluster::Create([](std::shared_ptr<Server>) {}, 2);
  EXPECT_THROW(cluster->listenTls("127.0.0.1", 20400, "missing.pem", "missing.pem"), Exception);
#if NNATIVE_HTTP3
  EXPECT_THROW(cluster->listenQuic("127.0.0.1", 20400, "missing.pem", "missing.pem"), Exception);
#endif
  EXPECT_FALSE(cluster->listen("256.0.0.1", 20400));
  cluster->close();
  EXPECT_FALSE(cluster->listen("127.0.0.1", 20400));
  cluster->wait();
  EXPECT_FALSE(cluster->listen("127.0.0.1", 20400));
}

// The error of a worker is the caller's once the call returns: the worker holds no reference to it anymore
// (ThreadSanitizer, on Linux, saw a worker free an error that the caller had read)
TEST(Cluster, ErrorsOfTheWorkersReachTheCaller) {
  std::shared_ptr<Cluster> cluster = Cluster::Create([](std::shared_ptr<Server>) {}, 2);
  for (int i = 0; i < 300; ++i) {
    std::string message;
    try {
      cluster->listenTls("127.0.0.1", 20400, "missing.pem", "missing.pem");
    } catch (const Exception &error) {
      message = error.message(); // reads the error, as a caller does
    }
    ASSERT_NE(message, "");
  }
  cluster->close();
  cluster->wait();
}

TEST(Cluster, CloseFromHandler) {
  std::weak_ptr<Cluster> clusterWeak;
  std::shared_ptr<Cluster> cluster = Cluster::Create(
      [&clusterWeak](std::shared_ptr<Server> server) {
        server->getSync("/", [&clusterWeak](std::shared_ptr<ServerConnection> c) {
          c->getResponse().end("bye");
          clusterWeak.lock()->close();
        });
      },
      3);
  clusterWeak = cluster;
  int port = 20300;
  while (port < 20400 && !cluster->listen("127.0.0.1", port)) {
    ++port;
  }
  std::shared_ptr<Loop> loop = Loop::Create();
  std::string body;
  get(loop, "http://127.0.0.1:" + std::to_string(port) + "/").then([&body](std::shared_ptr<ClientResponse> response) {
    body = response->getBody();
  });
  loop->run();
  EXPECT_EQ(body, "bye");
  cluster->wait();
}
