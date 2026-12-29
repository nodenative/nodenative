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
  * WebSockets (`native::http::WebSocket`), server and client, on HTTP/1.1, HTTP/2 and HTTP/3
  * File System I/O (`native::fs`)
  * Timer (`native::Timer`)

## Benchmarks

The HTTP server below; every hot path, from a `publish()` to a message between processes, in
[doc/benchmarks.md](doc/benchmarks.md).

Measured on a laptop with Intel Core i9-9980HK (8 cores, 16 hardware threads) and macOS 26.7, with client and server on
the same machine. The response has 8 bytes. All values are medians of 5 runs.

Time for one request, when they are sent one after other. The reused connections come from `Agent`:

| | New connection, p50 | New connection, p99 | Reused connection, p50 | Reused connection, p99 |
|---|---|---|---|---|
| HTTP/1.1 | 104 µs | 251 µs | **40 µs** | 117 µs |
| HTTP/2 | 131 µs | 304 µs | **49 µs** | 137 µs |
| HTTP/1.1 + TLS | 1298 µs | 1890 µs | **59 µs** | 198 µs |
| HTTP/2 + TLS | 1332 µs | 1871 µs | **68 µs** | 191 µs |
| HTTP/3 | 1711 µs | 2285 µs | **104 µs** | 246 µs |

Throughput with 64 connections, and for HTTP/2 10 simultaneous requests on each connection. The comparison is node.js
23.11 and the fastest Rust servers: [hyper](https://hyper.rs) 1.13 on tokio, and
[actix-web](https://actix.rs) 4.24, which like `http::Cluster` has one single threaded runtime for each thread. Their
TLS is rustls with aws-lc; nodenative uses OpenSSL 4.1.

| Requests per second | 1 thread | 4 threads | 8 threads |
|---|---|---|---|
| HTTP/1.1, nodenative | 111,100 | 173,700 | 175,500 |
| HTTP/1.1, hyper | 131,400 | 183,800 | 173,000 |
| HTTP/1.1, actix-web | 119,000 | 178,400 | 169,100 |
| HTTP/1.1, node.js (1 process) | 35,200 | | |
| HTTP/2 + TLS, nodenative | 153,000 | 474,100 | 614,900 |
| HTTP/2 + TLS, hyper | 208,400 | 394,900 | 386,300 |
| HTTP/2 + TLS, actix-web | 158,800 | 553,700 | 654,200 |
| HTTP/2 + TLS, node.js (1 process) | 28,900 | | |

nodenative is 3.2 to 5.3 times faster than node.js. With one thread hyper still does 1.2 times more HTTP/1.1 requests
and 1.4 times more HTTP/2 requests. With 4 and 8 threads nodenative does more HTTP/2 requests than hyper, and 6 to 14%
fewer than actix-web. With 4 and 8 threads HTTP/1.1 is limited by the load generator `h2load`, which uses 4 threads on
the same CPU.

Memory, resident (RSS) in MB: when the server is idle, and the highest value during the tests:

| | Idle | HTTP/1.1 | HTTP/2 + TLS |
|---|---|---|---|
| nodenative, 1 thread | 5.7 | 6.4 | 19.3 |
| nodenative, 8 threads | 6.9 | 8.3 | 16.6 |
| hyper, 1 thread | 1.6 | 4.6 | 14.1 |
| hyper, 8 threads | 2.0 | 4.6 | 10.0 |
| actix-web, 1 thread | 2.1 | 3.6 | 16.2 |
| actix-web, 8 threads | 2.5 | 4.3 | 11.2 |
| node.js, 1 process | 30.4 | 60.4 | 173.9 |

To measure it on your machine, which must be idle: `samples/benchmark.sh out/cmake 5 results.tsv`. It also runs node.js
and the Rust servers ([samples/benchmark_rust](samples/benchmark_rust)) when `node` and `cargo` are installed. Compare
two runs with `samples/benchmark_compare.sh OLD NEW`; the results above are in
[samples/benchmark_results](samples/benchmark_results).

More benchmarks, of every hot path (the dispatcher, between threads, the last value cache, latency histograms, the
network nodes, processes in sync), with what they say and how to run them: [doc/benchmarks.md](doc/benchmarks.md).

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

Requirements: a C++23 compiler, CMake 3.21 and OpenSSL 3.5 or newer (any supported version without HTTP/3). The other libraries are git submodules.

### Documentation
* [How nodenative works](doc/README.md): architecture, and the engine of nodes, symbols and messages
* Doxygen comments in the [include](include) folder
* [samples](samples)
* [unit-tests](test)

### Build code

```bash
git submodule update --init
git -C deps/nghttp3 submodule update --init lib/sfparse
cmake -S . -B out/cmake -G Ninja
cmake --build out/cmake
```
Options: `-DNNATIVE_HTTP3=OFF`, `-DNNATIVE_REGEX=std` (without RE2 and Abseil), `-DNNATIVE_ASAN=ON`, `-DNNATIVE_TSAN=ON`,
`-DOPENSSL_ROOT_DIR=...`, `-DNNATIVE_DUCKDB=OFF` (DuckDB is on by default, but not with a sanitizer: SQL and Parquet
for the tables of the engine, and a node that writes messages into DuckDB and files; the build downloads a prebuilt
library of about 25 MB, see [doc/engine/tables.md](doc/engine/tables.md#duckdb-sql-and-parquet) and
[doc/engine/duckdb.md](doc/engine/duckdb.md)), `-DNNATIVE_GSSAPI=ON` (KerberosAuth of the HttpServer node: the
GSSAPI of MIT Kerberos, see [doc/engine/http.md](doc/engine/http.md#kerberosauth)), `-DNNATIVE_POSTGRESQL=ON` (nodes
that write messages into PostgreSQL and read its changes: libpq, see [doc/engine/postgresql.md](doc/engine/postgresql.md))

### Build documentation

To build documentation just run the `doxygen doxyfile` command from the project root. The result document will be generated into `./out/doc/` path.

### Run samples

In samples dir you can see samples which use native library.

```bash
out/cmake/webserver                     # http://localhost:8080
C=out/cmake/test-certs                  # the build makes these certificates for localhost (target test_certs)
out/cmake/webserver $C/cert.pem $C/key.pem    # and https://localhost:8443
out/cmake/webclient https://localhost:8443/ h3 $C/cert.pem
```

[samples/desk](samples/desk) is an application on the engine: a React UI and the JSON API that the engine serves,
with users and roles, live streams, orders, positions and latencies. [samples/sync](samples/sync) keeps five processes
in sync with a feed, over TCP, TLS, UDP, QUIC and shared memory, and measures the latency of each.

No certificate or key is kept in the repository: the build makes those of the tests with
`test/tools/make_test_certs.cpp`, among them expired ones and ones not valid yet.

### Run tests

```bash
ctest --test-dir out/cmake --output-on-failure
```

### Build and test on Linux with Docker

The [Dockerfile](Dockerfile) builds with GCC 14 and OpenSSL 3.5 of Debian trixie, and runs the tests. It copies the
sources, so initialize the submodules first (see above). Build the image again after each change: only the copy and
the build run again.

```bash
docker build -t nodenative .
docker run --rm nodenative

# AddressSanitizer with LeakSanitizer, which macOS doesn't have
docker build -t nodenative-asan --build-arg CMAKE_ARGS="-DNNATIVE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug" .
docker run --rm nodenative-asan

# ThreadSanitizer
docker build -t nodenative-tsan --build-arg CMAKE_ARGS="-DNNATIVE_TSAN=ON" .
docker run --rm nodenative-tsan
```

### Continuous integration

[GitHub Actions](.github/workflows/ci.yml) runs the tests on each push and pull request: on Linux with the Dockerfile
(GCC, ASan with LeakSanitizer, TSan, and a build without HTTP/3 with `std::regex`) and on macOS with Clang.

## License

Copyright (C) 2013-2026 Ion Lupascu.

nodenative is free software under the [GNU Affero General Public License version 3](LICENSE) (AGPLv3): you may use,
change and share it, and a program that includes it, distributed or offered to users over a network, gives its
source code under the same license. For use in a closed program, a commercial license is available: ask the maintainer
through the GitHub project.

Up to commit e045aad (2026-12-22) nodenative was under the MIT License, and the parts written by its first authors
still are: see [LICENSE-MIT](LICENSE-MIT). The libraries it uses keep their own licenses: see
[THIRD_PARTY.md](THIRD_PARTY.md). Contributions: see [CONTRIBUTING.md](CONTRIBUTING.md).
