# nodenative

C++23 framework for low latency: an engine of nodes that exchange messages (threads, shared memory, network,
databases), on a runtime with the API of node.js on libuv: promises, coroutines, HTTP/1.1, HTTP/2, HTTP/3.
**Goal: ultra-low latency.** It decides every trade-off on the request path.

## Commands
```bash
git submodule update --init && git -C deps/nghttp3 submodule update --init lib/sfparse
cmake -S . -B out/cmake -G Ninja            # needs OpenSSL >= 3.5, or -DNNATIVE_HTTP3=OFF; downloads DuckDB
ninja -C out/cmake
ctest --test-dir out/cmake --output-on-failure   # serial: some tests use the fixed port 8080
cmake -S . -B out/asan -G Ninja -DNNATIVE_ASAN=ON -DCMAKE_BUILD_TYPE=Debug   # run before finishing async/HTTP work
cmake -S . -B out/tsan -G Ninja -DNNATIVE_TSAN=ON                            # run after changes in Loop, Cluster, Endpoint
```
Leaks are only found on Linux: macOS ASan has no LeakSanitizer. Also check Linux for `SO_REUSEPORT` and GCC (`Dockerfile`, see README.md).

## Map (open only what you need)
| Topic | Files |
|---|---|
| Event loop, task queue | `src/Loop.cpp` |
| Future/Promise | `include/native/async/` (`.ipp` = templates), `coroutine.hpp` |
| TCP/UDP/DNS | `src/base/Stream.cpp`, `src/net/` |
| TLS + ALPN | `src/tls.cpp` (TCP only, QUIC has its own in `src/http3/Connection.cpp`) |
| HTTP/1.1 server, protocol detection | `src/http/ServerConnection.cpp` |
| Parsing / formatting | `src/http/IncomingMessage.cpp` (llhttp) / `OutgoingMessage.cpp` |
| Glue for h2 and h3 streams | `src/http/StreamExchange.*` |
| HTTP/2, HTTP/3 | `src/http2/Session.*`, `src/http3/{Endpoint,Connection}.*` |
| WebSocket (all versions: h2/h3 extended CONNECT is shown to handlers as a GET with `Upgrade`) | `src/http/WebSocket.cpp`, `ServerConnection::upgrade()` |
| Client for all versions | `src/http/ClientRequest.cpp`, opening connections `ClientTransport.cpp`, reuse `Agent.cpp` |
| One loop per CPU, QUIC packets between threads | `src/http/Cluster.cpp`, `src/net/SharedPort.cpp`, `Endpoint::forward()` |
| Routing, URI templates (no regex for text and `{name}`) | `src/http/ServerPlugin.cpp`, `src/UriTemplate.cpp` |
| Tests for every HTTP version | `test/http/Versions_test.cpp`, CI in `.github/workflows/ci.yml` |
| Logging (Quill, `NN_LOG_*`) | `include/native/log.hpp`, `src/log.cpp`, `doc/logging.md` |
| Between threads: spin locks, pinning, SPSC ring, Disruptor, last value cache (`LvcCycleCache`: once per cycle, `LvcLocal`: one thread's table); `NanoTimestamp`, durations; `cpuTicks()` (rdtsc), `LatencyReporter` | `include/native/util/`, `src/util/`, `doc/util.md` |
| Engine: records, messages, symbols, registry, nodes; the changes of a symbol table (`SymbolChanges`, SymbolPublisher) | `include/native/engine/`, `src/engine/`, `src/engine/SymbolPublisherNode.cpp`, design in `doc/engine/` |
| Fields of records (`NN_FIELDS`): pretty print, JSON, CSV | `include/native/engine/{Fields,RecordText}.hpp`, `src/engine/RecordText.cpp` |
| Engine threads (`threads:`, pollers, phases on the node's thread); between threads: Disruptor, ThrottleDisruptor, ConflatedDisruptor, LVC nodes (`LvcCycleCache`: once per cycle); latency (`samples/engine_benchmark.cpp`) | `src/engine/{EngineThread,DisruptorNode,ThrottleDisruptorNode,ConflatedDisruptorNode,LvcNode}.cpp`, `doc/engine/threads.md` |
| Engine over the network: TCP/UDP publisher and subscriber nodes, wire frames, I/O thread, TLS on TCP, QUIC on UDP (ngtcp2) | `src/engine/{NetPublisherNode,NetSubscriberNode,NetIo,NetTls,NetQuic,Wire}.cpp`, `doc/engine/network.md` |
| Engine in shared memory: symbol tables, LVC (`from`: another instance's), Disruptor (`DisruptorReader`), ConflatedDisruptor (`ConflatedReader`), the instance's folder and lock, the `nnshm` tool | `src/engine/{SharedMemory,ShmTool,ShmSubscriberNode,LvcNode,ConflatedDisruptorNode}.cpp`, `src/util/MappedFile.cpp`, `doc/engine/shm.md` |
| Engine tables of reference data: CSV, JSON, rows, formats of the registry, rows as records, records into a table (columns, paths through symbols: `RecordSchema`, `FieldPath`, for the nodes of other formats); DuckDB (SQL, Parquet, on by default but not with sanitizers, prebuilt; `duckdb: setup`, extensions), messages into it and rolled files (DuckDbPublisher; q databases by the vgi-kdb-files extension, tests with a fake COPY format) | `src/engine/{Table,TableFormats,EngineTables,RecordSchema,FieldPath,DuckDb,DuckDbPublisherNode}.cpp`, `cmake/duckdb.cmake`, `doc/engine/{tables,duckdb}.md` |
| Engine HTTP server: the HttpServer node, plugins of the registry (`NN_REGISTER_HTTP_PLUGIN`), StaticFile, users and roles, auth plugins (JWT in `src/crypto/Jwt.cpp`, Kerberos with `-DNNATIVE_GSSAPI=ON`), MsgPublisher, MsgSubscriber (streams), Lvc, Table, Symbols | `src/engine/{HttpServerNode,HttpPlugins,HttpStaticFile,HttpAuth,HttpOAuth,HttpKerberos,HttpMessages,HttpTable,HttpStream,HttpSymbols}.cpp`, `doc/engine/http.md` |
| Engine latencies: `latency` in node params, `Engine::addLatency()`, the LatencyMonitor node, `LatencyMsg` | `src/engine/LatencyMonitorNode.cpp`, `src/engine/NodeParams.cpp`, `doc/engine/latency.md` |
| Config files (YAML, JSONC), the engine's main | `src/engine/ConfigFile.cpp`, `src/engine/Main.cpp`, `main/`, `samples/engine/` |
| Engine and PostgreSQL (`-DNNATIVE_POSTGRESQL=ON`, libpq non-blocking): PgPublisher (COPY), PgSubscriber (logical replication, pgoutput, binary values: `pg::binaryReader()`); tests start their own server | `src/engine/{PgLink,PgWire,PgPublisherNode,PgSubscriberNode}.cpp`, `test/postgresql/`, `doc/engine/postgresql.md` |
| Engine and kdb+: the IPC of q (objects as views into a message, checked first; `Writer`; q's compression), tests from qPython's bytes; the connection (`kdb::Link`: login, rare reads, vectored sends), KdbPublisher (from a ring node, buffers of q's bytes, send thread, meta checked), tests with a fake q; KdbSubscriber (.u.sub, updates read in place, a decoder per column); the table format kdb (`kdb::toTable()`: columns that keep the message, `Table::addColumn(..., buffer, ...)`) | `src/engine/{KdbIpc,KdbLink,KdbPublisherNode,KdbSubscriberNode,KdbTable}.cpp`, `doc/engine/kdb.md`, `doc/engine/tables.md` |
| Sample application: engine + React UI (Vite, `npm ci`, `npm run lint`, `npm test`), its end-to-end test | `samples/desk/` (README.md) |
| Sample: processes in sync over TCP, TLS, UDP, QUIC, shared memory; `run.sh` (ctest `SyncSample`) | `samples/sync/` (README.md) |

`ServerConnection` = one request + response. HTTP/1.1 reuses it, every h2/h3 stream has its own. Handlers don't see the
difference, so new features must work for all versions.

## Rules
- Request path: no wakeup, lock, extra loop iteration, timer or `stringstream` if it can be avoided.
  Check `isReady()` before adding a `.then()`.
- A benchmark that keeps a large buffer changes the heap of the cases after it (glibc's mmap threshold, page faults):
  an A/B runs one case per process.
- Benchmark: `samples/benchmark.sh out/cmake 5 FILE`, compare two runs with `samples/benchmark_compare.sh` (results in
  README.md). Measure changes A/B, alternating both binaries on an idle machine.
  Check `uptime`: a busy machine gave 2x wrong numbers.
- `doc/benchmarks.md` has the numbers of every hot path. A change to a part it measures: run that benchmark before and
  after, and update its section (and the README's tables for HTTP). A new hot path: a benchmark and a section. Raw
  results in `samples/benchmark_results/`; the design doc keeps what the numbers decided and links to the section.
- Only `Loop::post()` / `async(loop, ...)` may be called from other threads.
- libuv doesn't copy write buffers: pass `std::string` to `write()`, it keeps the data.
- Exceptions must not cross C callbacks (libuv, llhttp, nghttp2, ngtcp2).
- nghttp2, nghttp3 and ngtcp2 can't send from their callbacks: see `_busy` in the sessions.
- nghttp2 doesn't report the close of a request that is cancelled while it is still in its queue.
- `Cluster`: a connection lives on one thread. macOS can't balance a port, so there the first thread gives away
  the new connections and UDP packets. Don't share a listening socket: libuv accepts the whole queue on one thread;
  with `SO_REUSEPORT` (Linux) only packets of migrated clients are.
- nghttp3 doesn't copy the body: keep it until it is acknowledged (`retain()` / `acknowledge()`).
- Closing a socket removes its callbacks. Reject the pending promises first, or the caller waits forever.
- A resolved future must not keep its callbacks: a callback returning a future otherwise makes a cycle. Because it
  doesn't change anymore, one resolved future can be shared (`ServerPlugin::resolved()`).
- Allocations are the largest cost per request (macOS malloc is slow). Count them with a counting `operator new`
  linked into `webserver`: 10 per HTTP/1.1 request, 23 per HTTP/2 request at the end of 2026.
- Server timeouts: one timer per server (`ConnectionTimeouts`), never one per request or stream.
- Coroutines: take arguments by value. Lambda captures die with the lambda, not with the coroutine.
- `Timer` closes itself if repeat is 0.
- macOS: a poll with a zero timeout (`kevent`, `poll`) takes 15 µs when nothing is ready. Poll loops call
  `Loop::run_nowait()`, which checks first, never `uv_run(UV_RUN_NOWAIT)`.
- Linux ends the process with SIGPIPE on a write to a closed socket (macOS doesn't): `Loop::Create()` ignores it.
- `Stream` copies its callbacks before each call: keep changing state in a `shared_ptr`, not in a `mutable` lambda.
- Linux, macOS and Windows: code that uses an OS API has a branch for each (`_WIN32`), compiler attributes go through
  the macros of `util/Cpu.hpp` (`NN_ALWAYS_INLINE`).
- Never edit `deps/*`, only the pinned commits. Workarounds are in `deps/CMakeLists.txt`.
- Concepts start with `Is`: `IsMessage`.
- A node's base-class constructor arguments run before `NodeBase` exists: read params there from the `NodeConfig`.
- `doc/` explains how nodenative works to new users: change it with the code it describes.
- Constant expressions: check GCC Debug too (CI's ASan job), it refuses `&T::f == nullptr` that GCC Release accepts.
- CI's macOS has Xcode 16.4: its libc++ has no `std::from_chars` for `double`.
- OpenSSL on libuv's thread pool (`worker()`): call `OPENSSL_thread_stop()` after, or LSan reports its thread state.
- Don't name a function `quoted`: GCC's argument-dependent lookup picks `std::quoted` for a `std::string` argument.
- macOS TSan doesn't see `memcpy` (Linux's does): a race through a copy shows only in CI's TSan job or in Docker.
  Shared memory mapped twice in one process hides its synchronization from TSan: two addresses.
- Durations: `steady_clock` or `cpuTicks()`, never `nanoNow()` (the wall clock): Docker's clock steps back.
- UDP: macOS refuses a datagram above 9216 bytes unless `SO_SNDBUF` is larger; Linux caps `SO_SNDBUF`/`SO_RCVBUF` at
  `wmem_max`/`rmem_max` (212992) and reports twice the size set.
- libpq: call `PQconnectPoll` only when its socket is ready, never from a poller or timer: called before the connect
  ends (macOS: even on loopback), its first message stays in its buffer and both sides wait. Linux hides it.
- An error between threads: not with `std::promise::set_exception()`. It drops its copy after the waiter woke up, and
  libstdc++'s reference count is hidden from TSan (Linux only). Store it in the waiter's `exception_ptr`, then `set_value()`.
- No certificate or key in git: the build makes the tests' ones (`test/tools/make_test_certs.cpp`, `testCert()`).
- A pid doesn't tell two runs apart: a container's first process is 1 at each start (`docker run ... bash -c 'cd x &&
  prog'` too). Shared memory compares files (`ShmSegment::atPath()`).

Add a line here when something costs time to discover. Keep it short: this file is loaded in every session.
Machine specific notes go to `CLAUDE.local.md` (not in git).
