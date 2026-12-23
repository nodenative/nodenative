# Engine

The engine runs nodes, the parts of an application, from a config file. The config says which symbols, message names and
nodes exist, and on which thread each node runs. Nodes talk to each other only with messages: each message name has a
dispatcher, and a message is published with the symbol it is about.

```
config.yaml ──> Engine ──> tables            (reference data: CSV, JSON, ...)
                      ──> symbol tables     (instruments, venues, ...)
                      ──> message names     (one Dispatcher each)
                      ──> nodes             (on their threads, subscribe and publish)
```

Like the rest of nodenative, the publish path is built for low latency: no allocation, lock or wakeup per message when
it can be avoided. A publish to one subscriber costs about 5 ns (Intel i9-9980HK).

| Page | Content |
|---|---|
| [Records](records.md) | Plain data structs, type IDs, versions, arrays, bytes from other processes, text forms (pretty print, JSON, CSV) |
| [Messages](messages.md) | Message types, message names, dispatchers, publish and subscribe |
| [Symbols](symbols.md) | Symbol tables and `getIndex()` |
| [Tables](tables.md) | Reference data: tables from CSV, JSON, the config, Parquet or SQL (DuckDB), formats of the registry, rows as records, symbols from a table |
| [Nodes](nodes.md) | `NodeBase`, `NN_REGISTER_NODE`, names, params, start and stop phases, the MsgPrinter node |
| [Registry and engine](registry.md) | Registering types, creating instances |
| [Config](config.md) | Config files, interpolation, JSON Schema, the main and its command line |
| [Between threads](threads.md) | The threads of the engine (`threads`), the Disruptor, ThrottleDisruptor, ConflatedDisruptor and LVC nodes, subscribers on other threads |
| [Network](network.md) | TcpPublisher, TcpSubscriber (with TLS), UdpPublisher (multicast, or QUIC), UdpSubscriber, the wire frames |
| [HTTP server](http.md) | The HttpServer node: HTTP/1.1, HTTP/2 and HTTP/3 listeners, plugins of the registry, StaticFile for a single page application, users and roles, BasicAuth, TokenAuth, SslAuth, OAuth, KerberosAuth, MsgPublisher, MsgSubscriber, Lvc, Table, Symbols |
| [Latency](latency.md) | Latencies that nodes measure (`latency` in the params of the network nodes, `Engine::addLatency()`), the LatencyMonitor node, `LatencyMsg` |
| [Shared memory](shm.md) | Symbol tables, LVC, Disruptor and ConflatedDisruptor nodes in shared memory, the ShmSubscriber node, LVC nodes that read another instance, the `nnshm` tool |
| [PostgreSQL](postgresql.md) | The PgPublisher node (COPY, every message or the latest of each symbol) and the PgSubscriber node (a snapshot of tables, then their changes by logical replication), optional |

## Latency

`engine_benchmark` (`samples/engine_benchmark.cpp`, built with the samples) measures a publish, from before
`publish()` to the handler of the subscriber: on the same thread, and on another thread through a Disruptor or a
ConflatedDisruptor node, whose thread is busy or libuv ([threads](threads.md#threads)). The latencies are of one
message at a time, so none waits in a queue; the throughput is of messages published as fast as possible. Run it on an
idle machine (check `uptime`): `out/cmake/engine_benchmark [MESSAGES [PUBLISHER_CPU READER_CPU]]`, the CPUs to pin the
threads on Linux.

Intel i9-9980HK (8 cores, 16 threads), macOS, which can't pin threads; clang, RelWithDebInfo; five runs of 100000
messages, at a load of 3 (`samples/benchmark_results/2026-12-23-disruptor-slots-1to1-i9-9980HK-macos.txt`). The
latencies include a read of the clock, 38-46 ns here:

| From before `publish()` to the handler | p50 | p99 | p99.9 |
|---|---|---|---|
| Same thread (a dispatcher) | 38-48 ns | 44-49 ns | 54-140 ns |
| Disruptor, reader thread busy | 106-127 ns | 209-276 ns | 0.26-19 µs |
| ConflatedDisruptor, reader thread busy | 241-270 ns | 278-347 ns | 2-19 µs |
| Disruptor, reader thread libuv | 13 µs | 37-50 µs | 75-91 µs |
| ConflatedDisruptor, reader thread libuv | 13-14 µs | 35-49 µs | 70-86 µs |

| Published as fast as possible (1 million) | per message | messages/s |
|---|---|---|
| Same thread | 5.7-8.3 ns | 121-175 M |
| Disruptor, reader thread busy | 36-55 ns | 18-28 M |
| Disruptor, reader thread libuv | 24-33 ns | 30-41 M |
| ConflatedDisruptor, reader thread busy (93-95% handled, the others replaced) | 89-115 ns | 9-11 M |

- On the same thread, a publish is a call through the dispatcher: a few nanoseconds.
- To another core, the message crosses in cache lines: about 100 ns on this machine. The ConflatedDisruptor moves more
  of them (the cell, the flag of the key, the key), so it costs more than a Disruptor, but its publishers never wait.
  The Disruptor rows are of its ring of slots, whose reader finds the sequence in the line of the frame; an `SpscRing`
  (`-DNNATIVE_DISRUPTOR_SPSC=ON`, the default before) took 146-231 ns at p50 and 56-70 ns per message.
- A libuv thread sleeps when it has nothing to do, and a publish wakes it up: 13 µs here (kqueue). Put the readers that
  need the lowest latency on a busy thread, on a core of its own, and the others on libuv threads, which cost no CPU
  while they wait.
- The rare slow messages of a busy thread (p99.9) come from the system, which moves or interrupts a thread it can't
  pin: they come and go between runs, whatever the loop of the thread does.

What the threads of the engine cost. A publish to a Disruptor node with readers on libuv threads costs a fence and a
load more, to wake them; without such readers, nothing. A busy thread reads the clock in each round, to run its loop
every `interval`, and pauses (`pause`) in a round without work. Reading the clock every 64 rounds only, and not
pausing, didn't lower the latency (the crossing between cores dominates it) and lowered the throughput by a third: a
reader that spins faster takes the cache lines of the ring away from the publisher more often. For the same reason, a
libuv reader that has work, and calls its loop after each round, takes larger batches: its throughput is higher.

## Status

| Step | State |
|---|---|
| Records, messages, `MsgBuffer`, version conversion | done |
| Dispatcher on one thread, one per message name, `publish(symbol, msg)` | done |
| Symbol tables, `getIndex()` | done |
| Symbol hierarchies (`h`, `MainSymbol`), views by a parent, the version of the config | done |
| `Registry` for message and symbol types, `Engine` creating tables and dispatchers | done |
| Nodes: `NodeBase`, `NN_REGISTER_NODE`, start and stop phases, a config tree (`ConfigValue`) | done |
| Logging with Quill: the `logging` section, a logger per node, the log of the engine | done |
| Disruptor, ThrottleDisruptor, ConflatedDisruptor and LVC nodes between threads, sized from the capacities, `onRegisterMsg` | done |
| Fields of records (`NN_FIELDS`): pretty print, JSON and CSV both ways | done |
| Threads run by the engine (`threads`: libuv or busy, cpu, pollers), phases on the thread of each node | done |
| Config files (YAML, JSON with comments, optional JSON Schema), interpolation, the optional main | done |
| Network: TCP and UDP (multicast) publishers and subscribers, binary frames, gaps, symbols by record, opt-in conflation (TCP) and recovery of the latest values (UDP) | done |
| Shared memory: symbol tables, LVC and Disruptor nodes (readers that never wait), the `nnshm` tool (`ls`, `symbols`, `lvc`, `tail`) | done |
| Shared memory: the ShmSubscriber node, which publishes the messages of another instance's ring, its symbols mapped | done |
| Shared memory: the LVC node with `from`, which reads the cells of another instance, its symbols mapped | done |
| Shared memory: ConflatedDisruptor (a ring of keys, readers that scan the cells after a lap), read by ShmSubscriber and `tail` | done |
| Tables of reference data: CSV, JSON, rows in the config, formats of the registry, rows as records, symbols from a table | done |
| DuckDB, optional: tables in DuckDB, Parquet, SQL tables, `Engine::query()` | done |
| HttpServer node: listeners of every HTTP version, plugins of the registry, StaticFile | done |
| HTTP plugins: users and roles, BasicAuth, TokenAuth, SslAuth (client certificates), OAuth (JWT), KerberosAuth (SPNEGO, optional GSSAPI) | done |
| HTTP plugins: MsgPublisher, MsgSubscriber (streams, Server-Sent Events, WebSockets, long polling), Lvc, Table, Symbols | done |
| Benchmark of publish: same thread and between threads, p50/p99, throughput (`engine_benchmark`) | done |
| Latencies measured by the nodes (rdtsc, histograms), logged and published by the LatencyMonitor node on its own thread | done |
| PostgreSQL, optional: PgPublisher (COPY, append or latest) and PgSubscriber (snapshot, then logical replication) | done |

## Decisions

- Messages and symbols are C++ structs with C layout. They can have methods.
- They can go to other processes (network, shared memory): fixed layout, little endian, received bytes are checked.
- Several message names can have one type, each with its own dispatcher. There are no topics.
- A handler is a function pointer and a context: 16 bytes instead of 32 to 48 for `std::function`, no allocation,
  plain data, never throws, and 0.2 to 0.9 ns faster per call (1.2 to 2.1 ns). See
  [Why not std::function](messages.md#why-not-stdfunction).
- The config is YAML or JSON with comments, with an optional JSON Schema.
- Code: `native::engine` in `include/native/engine/` and `src/engine/`.

## Open questions

1. What is a signal, and how is it different from a message?
2. Should `${var:...}` values also change while running? Now: the `vars` section and `--var name=value`.
3. Should `-i/--instance` select a part of the config? Now it only gives `${arg:instance}`.
4. Can a node subscribe to one symbol of a message name only?
5. Does a message name record the symbol type of its `SymbolId`, so the config can check it?
