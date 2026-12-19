# Architecture

Every choice on the request path is made for latency: no lock, wakeup, extra loop iteration, timer or allocation when
it can be avoided.

## Event loop

A `Loop` wraps a libuv loop and runs on one thread. Callbacks of sockets, timers and files run on that thread, so the
code of one loop needs no locks. The only calls allowed from other threads are `Loop::post()` and `async(loop, ...)`:
they queue a task and wake the loop.

Sockets (`net::Tcp`, `net::Udp`), timers (`Timer`), files (`fs`) and the DNS resolver are handles of a loop. A handle
keeps its loop alive until it is closed, and it is closed only while the loop runs: close what you open.

## Futures and coroutines

Asynchronous functions return a `Future<R>`, resolved later by a `Promise<R>` on the loop:

```cpp
Future<std::string> text = worker([]() { return std::string("computed on the thread pool"); });
text.then([](const std::string &value) { ... }).error([](const FutureError &e) { ... });
```

A function that returns `Future<R>` can be a coroutine and `co_await` any future:

```cpp
Future<void> handle(std::shared_ptr<ServerConnection> connection) {
  const std::string text = co_await worker([]() { return std::string("C++ FTW\n"); });
  co_await connection->getResponse().end(text);
}
```

Coroutines take their arguments by value: the captures of a lambda die with the lambda, not with the coroutine.

## HTTP

One `http::Server` serves HTTP/1.1 and HTTP/2 on TCP (`listen`, `listenTls` with ALPN) and HTTP/3 on QUIC
(`listenQuic`). A `ServerConnection` is one request and its response, for every version: HTTP/1.1 reuses it on a
connection, each HTTP/2 and HTTP/3 stream has its own. Handlers don't see the difference.

Routes are registered on the server (`get`, `post`, ...). Routes without regular expression characters are compared as
text. A handler returns a `Future<void>`; a handler that throws gives the status 500, and the error goes to
`Server::onError()`.

Timeouts use one timer per server (`ConnectionTimeouts`), never one per request or stream.

The client (`http::get`, `ClientRequest`) speaks all three versions. `http::Agent` reuses connections, so a request
doesn't wait for a new TCP, TLS or QUIC handshake.

## One loop per CPU

`http::Cluster` runs the same server on several threads, each with its own loop. A connection lives on one thread. On
Linux each thread has its own socket with `SO_REUSEPORT`; macOS can't balance a port, so there the first thread hands
out the new connections and UDP packets.

## Where to look

| Topic | Files |
|---|---|
| Event loop, task queue | `src/Loop.cpp` |
| Future/Promise | `include/native/async/`, `coroutine.hpp` |
| TCP/UDP/DNS | `src/base/Stream.cpp`, `src/net/` |
| TLS | `src/tls.cpp` |
| HTTP/1.1, protocol detection | `src/http/ServerConnection.cpp` |
| HTTP/2, HTTP/3 | `src/http2/`, `src/http3/` |
| Client | `src/http/ClientRequest.cpp`, `Agent.cpp` |
| One loop per CPU | `src/http/Cluster.cpp` |
| Engine | `include/native/engine/`, `src/engine/` |
