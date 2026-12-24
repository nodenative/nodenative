# Architecture

Every choice on the request path is made for latency: no lock, wakeup, extra loop iteration, timer or allocation when
it can be avoided.

## Event loop

A `Loop` wraps a libuv loop and runs on one thread. Callbacks of sockets, timers and files run on that thread, so the
code of one loop needs no locks. The only calls allowed from other threads are `Loop::post()` and `async(loop, ...)`:
they queue a task and wake the loop.

Sockets (`net::Tcp`, `net::Udp`), timers (`Timer`), files (`fs`) and the DNS resolver are handles of a loop. A handle
keeps its loop alive until it is closed, and it is closed only while the loop runs: close what you open.

`Loop::run_nowait()` runs what is ready without waiting, for threads that poll (engine threads). On macOS libuv's poll
with a zero timeout, `kevent()`, takes 15 µs when nothing is ready, against 0.15 µs for `epoll_wait()` on Linux. There
`run_nowait()` first asks a second kqueue, which watches the loop's, with `KEVENT_FLAG_IMMEDIATE` (0.5-1 µs), and runs
libuv only when it has events, timers due or callbacks pending ([benchmarks](benchmarks.md#between-threads)).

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

Routes are registered on the server (`get`, `post`, ...) with a `UriTemplate`: text and parameters, `/users/{id}` or
`/users/:id`, each one segment. A method's route matches the whole path. `use` callbacks and plugins (`use("/api",
plugin)`, a `ServerPlugin` with routes of its own) match whole segments at its start: `/api` matches `/api/users`, not
`/apis`, and the plugin gets the rest of the path. The matching routes run in the order of the length of their matched
part, the shortest first, so `use` callbacks such as checks of authentication run before the methods; a route that
sends the response ends the chain. The parameters are in `request.getUriTemplateValues()`.

Text and `{name}` parameters are matched without a regular expression, in one pass over the path. The text of a template
is a regular expression (`.` matches any character), and `{name:Format}` uses a named format (`UriTemplateFormat`):
those templates use RE2. A handler returns a `Future<void>`; a handler that throws gives the status 500, and the error
goes to `Server::onError()`.

Timeouts use one timer per server (`ConnectionTimeouts`), never one per request or stream.

`listenTls` and `listenQuic` ask for client certificates with a `tls::ClientAuth`; a handler reads the verified one
with `connection->getPeerCertificate()` on every version (the socket for HTTP/1.1, the session of the stream for HTTP/2
and HTTP/3).

The client (`http::get`, `ClientRequest`) speaks all three versions; `setCertificate()` gives it one of its own, and
`abort()` stops a request. `Server::onClose()` runs callbacks when the server closes, e.g. to abort the requests of a
handler, since a loop ends only when nothing is left on it. `http::Agent` reuses connections, so a request
doesn't wait for a new TCP, TLS or QUIC handshake. A closed UDP port fails an HTTP/3 request with `UV_ECONNREFUSED`, and
the client then tries the next address of the host, except on Windows: libuv drops that error there (`WSAECONNRESET`),
so the request ends with its timeout.

`http::WebSocket` (RFC 6455) works on the three versions too: HTTP/1.1 upgrades the connection, HTTP/2 and HTTP/3 open
a stream with an extended CONNECT (RFC 8441, RFC 9220). The server shows that CONNECT to handlers as the GET with
`Upgrade: websocket` of HTTP/1.1, so one route serves all of them. In a handler, `WebSocket::Accept(connection)` answers
the handshake and takes the connection (`ServerConnection::upgrade()`); the handler's future ends with the WebSocket
(`closed()`). The server's timer bounds the closing handshake, and `Server::close()` closes the WebSockets with the
other connections. `WebSocket::Connect(loop, "wss://host/path", options)` is the client: `ws` is HTTP/1.1, `wss` asks
for HTTP/2 or HTTP/1.1 by ALPN, `options.version` chooses HTTP/3. Messages are text (checked UTF-8) or binary, whole:
`maxMessageSize` bounds them; ping is answered, extensions (permessage-deflate) are not negotiated.

## One loop per CPU

`http::Cluster` runs the same server on several threads, each with its own loop. A connection lives on one thread. On
Linux each thread has its own socket with `SO_REUSEPORT`; macOS can't balance a port, so there the first thread hands
out the new connections and UDP packets. On Windows a socket belongs to the completion port of one loop, and libuv can
only move one to another loop by emulating that port (a wait on the thread pool for each read): the first thread
serves everything.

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
