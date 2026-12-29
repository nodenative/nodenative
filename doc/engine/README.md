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
| [Symbols](symbols.md) | Symbol tables and `getIndex()`, levels, `SymbolIdOf`, the SymbolPublisher node (the changes of a table), the SymbolSubscriber node (symbols from messages) |
| [Tables](tables.md) | Reference data: tables from CSV, JSON, the config, Parquet or SQL (DuckDB), a query of q (kdb+), formats of the registry, rows as records, symbols from a table |
| [Nodes](nodes.md) | `NodeBase`, `NN_REGISTER_NODE`, names, params, start and stop phases, the MsgPrinter node |
| [Registry and engine](registry.md) | Registering types, creating instances |
| [Config](config.md) | Config files, interpolation, JSON Schema, the main and its command line |
| [Between threads](threads.md) | The threads of the engine (`threads`), the Disruptor, ThrottleDisruptor, ConflatedDisruptor and LVC nodes, subscribers on other threads |
| [Network](network.md) | TcpPublisher, TcpSubscriber (with TLS), UdpPublisher (multicast, or QUIC), UdpSubscriber, the wire frames |
| [HTTP server](http.md) | The HttpServer node: HTTP/1.1, HTTP/2 and HTTP/3 listeners, plugins of the registry, StaticFile for a single page application, users and roles, BasicAuth, TokenAuth, SslAuth, OAuth, KerberosAuth, MsgPublisher, MsgSubscriber, Lvc, Table, Symbols |
| [Latency](latency.md) | Latencies that nodes measure (`latency` in the params of the network nodes, `Engine::addLatency()`), the LatencyMonitor node, `LatencyMsg` |
| [Shared memory](shm.md) | Symbol tables, LVC, Disruptor and ConflatedDisruptor nodes in shared memory, the ShmSubscriber node, LVC nodes that read another instance, the `nnshm` tool |
| [DuckDB](duckdb.md) | The DuckDbPublisher node: messages into tables of the engine's database of DuckDB or of a file, every message or the latest of each symbol, rolled into files of Parquet, CSV or JSON, or a q database (vgi-kdb-files); the setup of the database (extensions, attached databases); in the build by default |
| [PostgreSQL](postgresql.md) | The PgPublisher node (COPY, every message or the latest of each symbol) and the PgSubscriber node (a snapshot of tables, then their changes by logical replication, in binary values), optional |
| [kdb+](kdb.md) | The KdbPublisher node (from a ring node into buffers of q's bytes, a call of `.u.upd` per table and buffer or q's `upsert` of the latest of each symbol, a thread that sends, the columns of q checked at the start and after a reconnect), the KdbSubscriber node (`.u.sub` or a function, a snapshot, the updates read in place, a decoder per column), the table format `kdb` (a query of q at the load, its answer kept and read in place), and the IPC of q they use: messages read in place and checked, written as q writes them, q's compression |

## Latency

On the same thread, a publish is a call through the dispatcher: about 6 ns. To a node on another thread, through a
Disruptor node, the message crosses in cache lines: 106-127 ns at p50 when the reader's thread is busy, and 13 µs when
it is a libuv thread, which sleeps when it has nothing to do and is woken up by the publish. A ConflatedDisruptor moves
more cache lines (the cell, the flag of the key, the key): 241-270 ns, but its publishers never wait. Put the readers
that need the lowest latency on a busy thread, on a core of its own, and the others on libuv threads, which cost no CPU
while they wait. A publish to a Disruptor node with readers on libuv threads costs a fence and a load more, to wake
them; without such readers, nothing.

`engine_benchmark` (`samples/engine_benchmark.cpp`, built with the samples) measures it, from before `publish()` to the
handler: the tables, the throughput and what they say are in [benchmarks](../benchmarks.md#between-threads). Run it on
an idle machine (check `uptime`): `out/cmake/engine_benchmark [MESSAGES [PUBLISHER_CPU READER_CPU]]`, the CPUs to pin
the threads on Linux.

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
| DuckDB, in the build by default: tables in DuckDB, Parquet, SQL tables, `Engine::query()` | done |
| DuckDB: the setup of the engine's database (extensions, attached databases); a q database by vgi-kdb-files, written by DuckDbPublisher, read by SQL | done |
| HttpServer node: listeners of every HTTP version, plugins of the registry, StaticFile | done |
| HTTP plugins: users and roles, BasicAuth, TokenAuth, SslAuth (client certificates), OAuth (JWT), KerberosAuth (SPNEGO, optional GSSAPI) | done |
| HTTP plugins: MsgPublisher, MsgSubscriber (streams, Server-Sent Events, WebSockets, long polling), Lvc, Table, Symbols | done |
| Benchmark of publish: same thread and between threads, p50/p99, throughput (`engine_benchmark`) | done |
| Latencies measured by the nodes (rdtsc, histograms), logged and published by the LatencyMonitor node on its own thread | done |
| PostgreSQL, optional: PgPublisher (COPY, append or latest) and PgSubscriber (snapshot, then logical replication) | done |
| kdb+: the IPC of q (objects read in place and checked, written as q writes them, q's compression) | done |
| kdb+: KdbPublisher (from a Disruptor, ThrottleDisruptor or ConflatedDisruptor; buffers of q's bytes, a send thread; `.u.upd` of a tickerplant or another function, lists or tables, q's types, reconnects; `latest`: q's `upsert` into a table keyed by the symbol) | done |
| kdb+: KdbSubscriber (`.u.sub` of a tickerplant or another function, its snapshot, the updates read in place column by column into the records, q's types and nulls, reconnects, `unknownSymbols`) | done |
| The changes of a symbol table (a log of its adds and fills), published by the SymbolPublisher node | done |
| `SymbolIdOf` fields between processes: the network nodes write the subscriber's IDs, in messages and symbols | done |
| `SymbolIdOf` fields between processes: the ShmSubscriber writes its IDs, in messages and symbols | done |
| `SymbolIdOf` fields between processes: an LVC with `from` | done |
| Typed publishers: `MsgPublisher<T, S>` takes a `T` and `S::Id`, checked by the compiler; handlers may take `S::Id` | done |
| The SymbolSubscriber node: symbols from messages (rows of PostgreSQL, JSON, other processes), each filled once | done |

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
