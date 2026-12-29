# nodenative

**nodenative** is a C++23 framework for applications of low latency. It has two parts:

- **The engine** (`native::engine`): an application is a set of nodes, written in C++ and put together by a YAML or
  JSON config file, that talk only by messages. A message reaches a node on the same thread in a few nanoseconds, on
  another thread in about 150 ns, and other processes through shared memory or over TCP, TLS, UDP and QUIC. The engine
  keeps the symbols (instruments, venues...) and the reference data, writes messages into DuckDB, PostgreSQL and kdb+,
  reads the changes of PostgreSQL tables and the updates of a kdb+ tickerplant, and serves its data over HTTP.
- **The runtime** (`native`): the API of node.js in C++, on libuv: an event loop, promises and coroutines, TCP, UDP,
  DNS and TLS, the file system, and servers and clients of HTTP/1.1, HTTP/2 and HTTP/3, with WebSockets. The engine
  runs on it: its threads, its network nodes and its HTTP server.

nodenative runs on Linux, macOS and Windows. It began as a port of node.js, continuing
[d5's node.native](https://github.com/d5/node.native), and has changed much since. It is *under heavy development*:
its API may still change.

## Features

The [engine](doc/engine/README.md):
  * [Records and messages](doc/engine/records.md): plain C++ structs, with versions, and their fields as text
    (`NN_FIELDS`: pretty print, JSON, CSV)
  * [Dispatchers](doc/engine/messages.md): a publish reaches a subscriber on its thread in about 5 ns, without
    allocation, lock or wakeup; typed publishers checked by the compiler
  * [Symbol tables](doc/engine/symbols.md) (instruments, venues...): levels of detail, `SymbolIdOf` fields, their
    changes published to other nodes and processes
  * [Between threads](doc/engine/threads.md): Disruptor, ThrottleDisruptor, ConflatedDisruptor and last value cache
    nodes; threads that the engine runs, libuv or busy, pinned to a core
  * [Shared memory](doc/engine/shm.md): symbol tables, last value caches and rings that other processes read without
    waiting, and the `nnshm` tool
  * [Network](doc/engine/network.md): TCP (with TLS) and UDP (multicast, or QUIC) publishers and subscribers, with gaps,
    conflation and recovery of the latest values; a symbol that the local tables lack is added, ignored or fails the
    engine
  * [Tables](doc/engine/tables.md) of reference data: CSV, JSON, rows of the config, Parquet and SQL with DuckDB, a
    query of q (kdb+) whose answer the table reads in place
  * Databases: [DuckDB](doc/engine/duckdb.md) (messages into tables, rolled into Parquet, CSV or JSON files or a q
    database; extensions and attached databases), [PostgreSQL](doc/engine/postgresql.md) (COPY; a snapshot of tables,
    then their changes by logical replication, in binary values), [kdb+](doc/engine/kdb.md) (q's IPC, without KX's
    library: a publisher to a tickerplant or of the latest row of each symbol, a subscriber whose updates are read in
    place)
  * [HttpServer](doc/engine/http.md) node: static files, users and roles, Basic, token, client certificate, OAuth (JWT)
    and Kerberos authentication, messages over HTTP (Server-Sent Events, WebSockets, long polling), last values, tables
    and symbols
  * [Latencies](doc/engine/latency.md) measured by the nodes, in histograms, and the LatencyMonitor node
  * [Config files](doc/engine/config.md): YAML or JSON with comments, variables from the command line and the
    environment, checked by a JSON Schema; a standard `main()`

The runtime, with the API of node.js ([architecture](doc/architecture.md)):
  * Promises (`native::Promise<R>`, `native::Future<R>`, `native::async(F, Args...)`): a callback may return a future
  * C++ coroutines: `co_await` any `Future`, and any function that returns `Future<R>` can be a coroutine
  * Thread pool (`native::worker(F, Args...)`)
  * TCP, UDP and DNS (`native::net`), TLS with ALPN
  * HTTP/1.1, HTTP/2 (TLS with ALPN, or h2c) and HTTP/3 (QUIC), for server and client. The same handlers work with all
    of them
  * One event loop for each CPU (`native::http::Cluster`), also for HTTP/3
  * HTTP server with plugins (`ServerPlugin`) and asynchronous handlers (`native::Future<void>`), routes by URI
    templates
  * HTTP client (`native::http::get()`, `native::http::ClientRequest`), with connection reuse (`native::http::Agent`)
  * WebSockets (`native::http::WebSocket`), server and client, on HTTP/1.1, HTTP/2 and HTTP/3
  * File System I/O (`native::fs`), Timer (`native::Timer`)
  * Logging with [Quill](doc/logging.md) (`NN_LOG_*`), and tools for threads: spin locks, pinning, an SPSC ring, a
    Disruptor, last value caches, `rdtsc` clocks and latency histograms ([doc/util.md](doc/util.md))

Samples: [a desk](samples/desk/README.md) (an engine and its React UI: quotes, orders, positions, users and roles),
[processes in sync](samples/sync/README.md) over TCP, TLS, UDP, QUIC and shared memory, an
[engine](samples/engine) in two files, and an HTTP [server](samples/webserver.cpp) and
[client](samples/webclient.cpp).

Linux, macOS and Windows: GCC, Clang and MSVC, tested with AddressSanitizer and ThreadSanitizer.

## Example: an engine

A node is a C++ class, a message a plain struct. `StatusNode` publishes the status of a venue, `PrinterNode` logs it
([samples/engine/nodes.cpp](samples/engine/nodes.cpp)):

```cpp
#include <native/engine/Node.hpp>

using namespace native::engine;

struct StatusMsg {
  NN_MSG("sample.Status", 1) // its type and version
  uint32_t up;
  uint32_t _pad0;
  NN_FIELDS(StatusMsg, up) // its text form, e.g. for a MsgPrinter
};
NN_REGISTER_MSG(StatusMsg)

class StatusNode : public NodeBase {
public:
  StatusNode(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _venues(engine.getSymbolTable<MainSymbol>()) {}

  void init() override {
    _venue = MainSymbol::Id(_venues.getIndex(MainSymbol::of(params().at("venue").asString())));
    _status = registerMsg<StatusMsg, MainSymbol>(publishName("status"));
  }
  void startPublish() override {
    StatusMsg status{};
    status.up = 1;
    _status.publish(_venue, status);
  }

private:
  SymbolTable<MainSymbol> _venues;
  MainSymbol::Id _venue;
  MsgPublisher<StatusMsg, MainSymbol> _status; // publish() takes a StatusMsg and a MainSymbol::Id
};
NN_REGISTER_NODE(StatusNode)

class PrinterNode : public NodeBase {
public:
  PrinterNode(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _venues(engine.getSymbolTable<MainSymbol>()) {}

  void init() override {
    subscribeMsg<StatusMsg, MainSymbol, &PrinterNode::onStatus>(subscribeName("status", "Status"));
  }
  void onStatus(MainSymbol::Id venue, const StatusMsg &status) {
    NN_LOG_INFO(logger(), "{} is {}", std::string(_venues.at(venue.id).nameView()), status.up ? "up" : "down");
  }

private:
  SymbolTable<MainSymbol> _venues;
};
NN_REGISTER_NODE(PrinterNode)
```

The config puts them together with nodes of the engine: a last value cache and a ring in shared memory, which other
processes read, and an HTTP server ([samples/engine/engine.yaml](samples/engine/engine.yaml)):

```yaml
vars:
  venue: ${env:VENUE:-XLON}          # the environment variable VENUE, XLON without
  httpPort: ${env:HTTP_PORT:-8080}
shm: true                            # symbol tables in shared memory, named by the instance
tables:                              # reference data
  - { name: venues, csv: venues.csv }
symbols:
  - { type: main, capacity: 100, table: venues }  # MainSymbol: a symbol per row of the table
messages:
  - { name: VenueStatus, type: sample.Status }
nodes:
  - name: status-${arg:instance}     # -i demo: status-demo
    type: StatusNode
    publish: { status: VenueStatus }
    params: { venue: "${var:venue}" }
  - name: printer
    type: PrinterNode
    subscribe: { status: VenueStatus }
  - name: last                       # the latest status of each venue, in shared memory
    type: LVC
    params: { symbols: main, messages: [VenueStatus], shm: true }
  - name: events                     # every status, in a ring in shared memory
    type: Disruptor
    params: { capacity: 1024, messages: ["/Venue.*/"], shm: true }
  - name: web                        # the files of ui/
    type: HttpServer
    params:
      listeners: [{ http: "127.0.0.1:${var:httpPort}" }]
      plugins: [{ type: StaticFile, root: ui, spa: true }]
```

`engine_sample` is these nodes linked with the engine's standard `main()`, `nnshm_sample` with the main of the tool
that reads the shared memory of the running instances:

```bash
out/cmake/engine_sample -c samples/engine/engine.yaml -i demo   # "XLON is up", and http://127.0.0.1:8080/
out/cmake/nnshm_sample ls                                       # in another terminal: the instances and their nodes
out/cmake/nnshm_sample lvc demo last                            # VenueStatus XLON v1: sample.Status{up: 1}
out/cmake/nnshm_sample tail demo events -f                      # every status, as it comes
```

The [engine's documentation](doc/engine/README.md) explains nodes, threads, symbols and the other nodes; the
[desk](samples/desk/README.md) is a whole application.

## Example: an HTTP server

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
Callbacks with `.then()`, `.error()` and `.finally()` work too.

## Benchmarks

Every hot path, with what its numbers decided and how to run it, is in [doc/benchmarks.md](doc/benchmarks.md). All
were measured on a laptop with an Intel Core i9-9980HK (8 cores, 16 hardware threads) and macOS 26.7, at `-O2`; a
range is that of several rounds.

### The engine

A message of 32 bytes, from before its `publish()` to the handler of the node that subscribed:

| To a node | Latency, p50 | Messages per second |
|---|---:|---:|
| On the same thread | 4.5 ns ¹ | 154-177 M |
| On another thread, through a Disruptor, its reader busy | 143-168 ns | 20-27 M |
| The same, its reader on libuv, awake | 501-547 ns | 30-33 M |
| The same, its reader on libuv, woken up by the message | 4.0-5.4 µs | |
| In another process, through shared memory, its reader busy | 0.4 µs ² | |
| In another process, TCP / TLS, busy I/O threads | 7.2-7.6 / 12.0-12.3 µs | 13-14 / 9.5-10.5 M |
| In another process, UDP / QUIC, busy I/O threads | 9.0-9.7 / 14.6-16.3 µs | 4.6-4.9 / 2.0-2.2 M |

¹ The average of 10 million publishes (`dispatcher_benchmark`), 3.5 ns with `-O3 -flto`; the latencies of the other
rows include a read of the clock, 35-44 ns. ² The sync sample, from the feed's publish to the check of the mirror,
100 ticks every ms, at a load of 7: indicative.

A busy thread never sleeps, and takes a core also when idle; a libuv thread sleeps when it has nothing to do, and a
message then wakes it up. Each node chooses. Reading the latest value of a cell (a last value cache, 32 bytes) that
another thread writes all the time takes 33-46 ns.

### HTTP

The response has 8 bytes, client and server on the same machine. All values are medians of 5 runs.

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

## Documentation

* [How nodenative works](doc/README.md), in the order to read it: the event loop and HTTP, then the engine
* [The engine](doc/engine/README.md): nodes, symbols, messages and the nodes that come with it
* [Benchmarks](doc/benchmarks.md): the numbers of every hot path
* Doxygen comments in the [include](include) folder: `doxygen doxyfile` writes them into `out/doc`
* [samples](samples) and [tests](test)

## Getting started

### Requirements

- A C++23 compiler: GCC 14, Clang (Xcode 16.4 or newer on macOS) or MSVC (Visual Studio 2022)
- CMake 3.21 and Ninja
- OpenSSL 3.5 or newer; an older one without HTTP/3 (`-DNNATIVE_HTTP3=OFF`)
- Optional: libpq for the PostgreSQL nodes, MIT Kerberos for the KerberosAuth of the HTTP server

The other libraries are git submodules, and DuckDB a prebuilt library that the build downloads. The packages, as
[CI](.github/workflows/ci.yml) and the [Dockerfile](Dockerfile) install them:

```bash
brew install cmake ninja openssl@3 postgresql@17 krb5                  # macOS
apt-get install g++ cmake ninja-build libssl-dev libpq-dev libkrb5-dev  # Debian trixie (see the Dockerfile)
choco install ninja openssl                                             # Windows, in the shell of vcvars64.bat
```

### Build

```bash
git clone https://github.com/nodenative/nodenative.git && cd nodenative
git submodule update --init
git -C deps/nghttp3 submodule update --init lib/sfparse
cmake -S . -B out/cmake -G Ninja        # macOS: -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
cmake --build out/cmake
```

| Option | Default | |
|---|---|---|
| `NNATIVE_HTTP3` | `ON` | HTTP/3 and the QUIC nodes: needs OpenSSL 3.5 |
| `NNATIVE_DUCKDB` | `ON`, `OFF` with a sanitizer | SQL and Parquet for the [tables](doc/engine/tables.md#duckdb-sql-and-parquet), the [DuckDbPublisher](doc/engine/duckdb.md) node; downloads a prebuilt library of about 25 MB, or takes the one of `NNATIVE_DUCKDB_DIR` |
| `NNATIVE_POSTGRESQL` | `OFF` | The [PgPublisher and PgSubscriber](doc/engine/postgresql.md) nodes: libpq |
| `NNATIVE_GSSAPI` | `OFF` | [KerberosAuth](doc/engine/http.md#kerberosauth) of the HttpServer node: MIT Kerberos |
| `NNATIVE_REGEX` | `re2` | `std`: without RE2 and Abseil |
| `NNATIVE_ASAN`, `NNATIVE_TSAN` | `OFF` | AddressSanitizer with UndefinedBehaviorSanitizer, ThreadSanitizer |
| `NNATIVE_BUILD_TESTS`, `NNATIVE_BUILD_SAMPLES` | `ON` in its own build | `OFF` in the build of another project |

### Use it in your project

Add nodenative as a subdirectory, e.g. a git submodule with its own submodules, and link one of its targets. It
builds neither its tests nor its samples there, and gives C++23 to the targets that link it:

```cmake
add_subdirectory(nodenative)
add_executable(myengine nodes.cpp)
target_link_libraries(myengine PRIVATE nodenative::engine_main)  # the engine's standard main(), as engine_sample
add_executable(myserver server.cpp)
target_link_libraries(myserver PRIVATE nodenative::nodenative)   # the runtime and the engine, your own main()
```

ctest checks it with the project in [test/subdirectory](test/subdirectory).

### Run the samples

```bash
out/cmake/webserver                     # http://localhost:8080
C=out/cmake/test-certs                  # the build makes these certificates for localhost (target test_certs)
out/cmake/webserver $C/cert.pem $C/key.pem    # and https://localhost:8443
out/cmake/webclient https://localhost:8443/ h3 $C/cert.pem
out/cmake/engine_sample -c samples/engine/engine.yaml -i demo
```

[samples/desk](samples/desk/README.md) is an application on the engine: a React UI and the JSON API that the engine
serves, with users and roles, live streams, orders, positions and latencies. [samples/sync](samples/sync/README.md)
keeps five processes in sync with a feed, over TCP, TLS, UDP, QUIC and shared memory, and measures the latency of
each. Their READMEs say how to run them.

No certificate or key is kept in the repository: the build makes those of the tests with
`test/tools/make_test_certs.cpp`, among them expired ones and ones not valid yet.

### Run the tests

```bash
ctest --test-dir out/cmake --output-on-failure
cmake -S . -B out/asan -G Ninja -DNNATIVE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug    # AddressSanitizer and UBSan
cmake -S . -B out/tsan -G Ninja -DNNATIVE_TSAN=ON                             # ThreadSanitizer
```

The tests of the PostgreSQL and Kerberos nodes start their own server. macOS has no LeakSanitizer: leaks are found on
Linux.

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
(GCC, ASan with LeakSanitizer, TSan, and a build without HTTP/3 with `std::regex`), on macOS with Clang, on Windows with
MSVC, and the lint, tests and build of the desk's UI.

## License

Copyright (C) 2013-2026 Ion Lupascu.

nodenative is free software under the [GNU Affero General Public License version 3](LICENSE) (AGPLv3): you may use,
change and share it, and a program that includes it, distributed or offered to users over a network, gives its
source code under the same license. For use in a closed program, a commercial license is available: ask the maintainer
through the GitHub project.

Up to commit e045aad (2026-12-22) nodenative was under the MIT License, and the parts written by its first authors
still are: see [LICENSE-MIT](LICENSE-MIT). The libraries it uses keep their own licenses: see
[THIRD_PARTY.md](THIRD_PARTY.md). Contributions: see [CONTRIBUTING.md](CONTRIBUTING.md).
