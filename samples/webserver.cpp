#include <cstdlib>
#include <iostream>
#include <native/native.hpp>

using namespace native;
using namespace http;

// usage: (executable) [CERT_FILE KEY_FILE]
// The environment variable THREADS is the number of event loops, default is one for each CPU
// Port 8080: HTTP/1.1 and HTTP/2 without TLS. With a certificate also 8443: TCP for HTTP/1.1 and HTTP/2, UDP for HTTP/3

/// It is called for each thread
void setup(std::shared_ptr<Server> server) {
  std::shared_ptr<Loop> loop = server->getLoop();

  // Same handlers for all the HTTP versions
  server->get("/", [](std::shared_ptr<ServerConnection> connection) -> Future<void> {
    // Some work on the thread pool to keep the main thread free
    const std::string text = co_await worker([]() -> std::string { return "C++ FTW\n"; });

    ServerResponse &res = connection->getResponse();
    res.setHeader("Content-Type", "text/plain");
    co_await res.end(text);
  });

  // Nothing to wait for: the lowest latency
  server->getSync("/plain", [](std::shared_ptr<ServerConnection> connection) {
    connection->getResponse().end("C++ FTW\n");
  });

  server->get("/stream", [loop](std::shared_ptr<ServerConnection> connection) -> Future<void> {
    ServerResponse &res = connection->getResponse();
    res.setHeader("Content-Type", "text/plain");
    for (int i = 0; i < 5; ++i) {
      co_await res.write("part " + std::to_string(i) + "\n");
      co_await delay(loop, 200);
    }
    co_await res.end();
  });

  server->post("/echo", [](std::shared_ptr<ServerConnection> connection) -> Future<void> {
    co_await connection->getResponse().end(connection->getRequest().getBody());
  });

  server->onError([](const Error &err) { std::cerr << "error: " << err.str() << "\n"; });
}

int main(int argc, char **argv) {
  const char *threads = std::getenv("THREADS");
  try {
    std::shared_ptr<Cluster> cluster = Cluster::Create(setup, threads ? std::strtoul(threads, nullptr, 10) : 0);
    if (!cluster->listen("0.0.0.0", 8080)) {
      std::cerr << "cannot start server. Check the port 8080 if it is free.\n";
      return 1;
    }
    std::cout << "Server running at http://0.0.0.0:8080/ with " << cluster->size() << " threads" << std::endl;

    if (argc == 3) {
      if (!cluster->listenTls("0.0.0.0", 8443, argv[1], argv[2]) ||
          !cluster->listenQuic("0.0.0.0", 8443, argv[1], argv[2])) {
        std::cerr << "cannot start server. Check the port 8443 if it is free.\n";
        return 1;
      }
      std::cout << "Server running at https://0.0.0.0:8443/ (HTTP/1.1, HTTP/2, HTTP/3)" << std::endl;
    }
    cluster->wait();
  } catch (const Exception &e) {
    std::cerr << e.message() << "\n";
    return 1;
  }
  return 0;
}
