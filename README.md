# nodenative

<b>nodenative</b> is a C++23 port of [node.js](https://github.com/nodejs/node) focused on low latency. This is alive project of [d5's node.native](https://github.com/d5/node.native) changed considerably for better maintenance.

Please note that nodenative project is <em>under heavy development</em>.

## Feature highlights
  * Basic functionality of Promise/A+ based on event pool (`native::Promise<R>`, `native::Future<R>`, `native::async(F, Args...)`). A Future callback may return a future object.
  * Thread pool (`native::worker(F, Args...)`)
  * TCP protocol (`native::net::Tcp`)
  * C++ coroutines: `co_await` any `Future`, and any function that returns `Future<R>` can be a coroutine
  * HTTP/1.1, HTTP/2 (TLS with ALPN, or h2c) and HTTP/3 (QUIC), for server and client. The same handlers work with all of them
  * One event loop for each CPU (`native::http::Cluster`), also for HTTP/3
  * HTTP server integrated with `ServerPlugin` and asynchronous callbacks (`native::Future<void>`)
  * HTTP client (`native::http::get()`, `native::http::ClientRequest`), with connection reuse (`native::http::Agent`)
  * File System I/O (`native::fs`)
  * Timer (`native::Timer`)

## Benchmarks

Measured on a laptop with Intel Core i9-9980HK (8 cores) and macOS 26.7, with client and server on the same machine. The response has 8 bytes. All values are medians of 5 runs.

Time for one request, when they are sent one after other. The reused connections come from `Agent`:

| | New connection, p50 | New connection, p99 | Reused connection, p50 | Reused connection, p99 |
|---|---|---|---|---|
| HTTP/1.1 | 105 µs | 327 µs | **42 µs** | 148 µs |
| HTTP/2 | 131 µs | 404 µs | **49 µs** | 175 µs |
| HTTP/1.1 + TLS | 1367 µs | 2599 µs | **71 µs** | 232 µs |
| HTTP/2 + TLS | 1410 µs | 2664 µs | **81 µs** | 268 µs |
| HTTP/3 | 1774 µs | 3205 µs | **106 µs** | 294 µs |

Throughput with 64 connections, and for HTTP/2 10 simultaneous requests for each connection:

| Requests per second | 1 event loop | 4 event loops | 8 event loops | node.js 23.11, 1 process |
|---|---|---|---|---|
| HTTP/1.1 | 87,900 | 193,500 | 175,500 | 33,400 |
| HTTP/2 + TLS | 88,800 | 287,300 | 364,800 | 26,400 |

The load generator `h2load` uses 4 threads on the same CPU, so with many event loops it is a part of the limit.

To measure it on your machine, which must be idle: `samples/benchmark.sh out/cmake`

## Sample code

```cpp
#include <iostream>
#include <native/native.hpp>

using namespace native;
using namespace http;

int main() {
  std::shared_ptr<Loop> loop = Loop::Create();
  std::shared_ptr<Server> server = Server::Create(loop);

  server->get("/", [](std::shared_ptr<ServerConnection> connection) -> Future<void> {
    // Some work on the thread pool to keep the main thread free
    const std::string text = co_await worker([]() -> std::string { return "C++ FTW\n"; });

    ServerResponse &res = connection->getResponse();
    res.setHeader("Content-Type", "text/plain");
    co_await res.end(text);
  });

  server->onError([](const Error &err) { std::cerr << "error: " << err.str() << "\n"; });

  server->listen("0.0.0.0", 8080);                             // HTTP/1.1 and HTTP/2 without TLS
  server->listenTls("0.0.0.0", 8443, "cert.pem", "key.pem");   // HTTP/1.1 and HTTP/2
  server->listenQuic("0.0.0.0", 8443, "cert.pem", "key.pem");  // HTTP/3, uses UDP
  return run() ? 0 : 1;
}
```

To use all CPUs, `Cluster` runs the same server on many threads, each one with its own event loop:
```cpp
std::shared_ptr<Cluster> cluster = Cluster::Create([](std::shared_ptr<Server> server) {
  server->getSync("/", [](std::shared_ptr<ServerConnection> connection) { connection->getResponse().end("hello"); });
});
cluster->listen("0.0.0.0", 8080);
cluster->wait();
```

Client:
```cpp
Future<void> fetch(std::shared_ptr<Loop> loop) {
  std::shared_ptr<ClientRequest> request = ClientRequest::Create(loop, "GET", "https://example.com/");
  request->setHttpVersion(HttpVersion::Http3); // by default it is negotiated: HTTP/2 or HTTP/1.1
  std::shared_ptr<ClientResponse> response = co_await request->end();
  std::cout << response->getStatusCode() << " " << response->getBody();
}
```

Use an `Agent` for many requests: they don't wait for a new connection, so the latency is much lower:
```cpp
std::shared_ptr<Agent> agent = Agent::Create(loop);
std::shared_ptr<ClientResponse> response = co_await agent->request("GET", "https://example.com/")->end();
```
Callbacks with `.then()`, `.error()` and `.finally()` work as before.

## Getting started

Requirements: a C++23 compiler, CMake 3.20 and OpenSSL 3.5 or newer (any supported version without HTTP/3). The other libraries are git submodules.

### Documentation
* Doxygen comments from [include](samples) folder
* [samples](samples)
* [unit-tests](test)

### Build code

```bash
git submodule update --init
git -C deps/nghttp3 submodule update --init lib/sfparse
cmake -S . -B out/cmake -G Ninja
cmake --build out/cmake
```
Options: `-DNNATIVE_HTTP3=OFF`, `-DNNATIVE_REGEX=std` (without RE2 and Abseil), `-DNNATIVE_ASAN=ON`, `-DOPENSSL_ROOT_DIR=...`

### Build documentation

To build documentation just run the `doxygen doxyfile` command from the project root. The result document will be generated into `./out/doc/` path.

### Run samples

In samples dir you can see samples which use native library.

```bash
out/cmake/webserver                     # http://localhost:8080
out/cmake/webserver cert.pem key.pem    # and https://localhost:8443
out/cmake/webclient https://localhost:8443/ h3 cert.pem
```

### Run tests

```bash
ctest --test-dir out/cmake --output-on-failure
```
