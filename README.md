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

Measured on a laptop with Intel Core i9-9980HK (8 cores, 16 hardware threads) and macOS 26.7, with client and server on
the same machine. The response has 8 bytes. All values are medians of 5 runs.

Time for one request, when they are sent one after other. The reused connections come from `Agent`:

| | New connection, p50 | New connection, p99 | Reused connection, p50 | Reused connection, p99 |
|---|---|---|---|---|
| HTTP/1.1 | 101 µs | 318 µs | **39 µs** | 137 µs |
| HTTP/2 | 142 µs | 371 µs | **52 µs** | 177 µs |
| HTTP/1.1 + TLS | 1338 µs | 2117 µs | **68 µs** | 220 µs |
| HTTP/2 + TLS | 1387 µs | 2131 µs | **80 µs** | 234 µs |
| HTTP/3 | 1796 µs | 2617 µs | **113 µs** | 301 µs |

Throughput with 64 connections, and for HTTP/2 10 simultaneous requests on each connection. The comparison is node.js
23.11 and the fastest Rust servers: [hyper](https://hyper.rs) 1.13 on tokio, and
[actix-web](https://actix.rs) 4.24, which like `http::Cluster` has one single threaded runtime for each thread. Their
TLS is rustls with aws-lc; nodenative uses OpenSSL 4.1.

| Requests per second | 1 thread | 4 threads | 8 threads |
|---|---|---|---|
| HTTP/1.1, nodenative | 91,600 | 191,600 | 184,300 |
| HTTP/1.1, hyper | 132,200 | 192,100 | 183,700 |
| HTTP/1.1, actix-web | 119,700 | 182,400 | 167,400 |
| HTTP/1.1, node.js (1 process) | 35,000 | | |
| HTTP/2 + TLS, nodenative | 95,200 | 295,500 | 388,600 |
| HTTP/2 + TLS, hyper | 204,600 | 390,900 | 384,200 |
| HTTP/2 + TLS, actix-web | 158,400 | 550,200 | 641,200 |
| HTTP/2 + TLS, node.js (1 process) | 28,900 | | |

nodenative is 2.6 to 3.3 times faster than node.js, but slower than Rust: with one thread hyper does 1.4 times more
HTTP/1.1 requests and 2.1 times more HTTP/2 requests. With 4 and 8 threads HTTP/1.1 is limited by the load generator
`h2load`, which uses 4 threads on the same CPU.

Memory, resident (RSS) in MB: when the server is idle, and the highest value during the tests:

| | Idle | HTTP/1.1 | HTTP/2 + TLS |
|---|---|---|---|
| nodenative, 1 thread | 5.7 | 6.5 | 18.1 |
| nodenative, 8 threads | 6.9 | 8.4 | 17.2 |
| hyper, 1 thread | 1.6 | 4.6 | 13.9 |
| hyper, 8 threads | 2.0 | 4.6 | 10.0 |
| actix-web, 1 thread | 2.1 | 3.6 | 16.7 |
| actix-web, 8 threads | 2.5 | 4.4 | 11.1 |
| node.js, 1 process | 30.4 | 59.6 | 164.7 |

To measure it on your machine, which must be idle: `samples/benchmark.sh out/cmake 5 results.tsv`. It also runs node.js
and the Rust servers ([samples/benchmark_rust](samples/benchmark_rust)) when `node` and `cargo` are installed. Compare
two runs with `samples/benchmark_compare.sh OLD NEW`; the results above are in
[samples/benchmark_results](samples/benchmark_results).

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
