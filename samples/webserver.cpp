#include <iostream>
#include <native/native.hpp>

using namespace native;
using namespace http;

// usage: (executable) [CERT_FILE KEY_FILE]
// Port 8080: HTTP/1.1 and HTTP/2 without TLS. With a certificate also 8443: TCP for HTTP/1.1 and HTTP/2, UDP for HTTP/3

int main(int argc, char **argv) {
  std::shared_ptr<Loop> loop = Loop::Create();
  std::shared_ptr<Server> server = Server::Create(loop);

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

  if (!server->listen("0.0.0.0", 8080)) {
    std::cerr << "cannot start server. Check the port 8080 if it is free.\n";
    return 1;
  }
  std::cout << "Server running at http://0.0.0.0:8080/" << std::endl;

  if (argc == 3) {
    try {
      if (!server->listenTls("0.0.0.0", 8443, argv[1], argv[2]) ||
          !server->listenQuic("0.0.0.0", 8443, argv[1], argv[2])) {
        std::cerr << "cannot start server. Check the port 8443 if it is free.\n";
        return 1;
      }
      std::cout << "Server running at https://0.0.0.0:8443/ (HTTP/1.1, HTTP/2, HTTP/3)" << std::endl;
    } catch (const Exception &e) {
      std::cerr << e.message() << "\n";
      return 1;
    }
  }
  return run() ? 0 : 1;
}
