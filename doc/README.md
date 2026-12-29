# nodenative documentation

nodenative is a C++23 framework for applications of low latency. Its engine runs nodes that exchange messages, on
threads, in processes and between machines; its runtime has the API of node.js on libuv: an event loop, futures and
coroutines, HTTP/1.1, HTTP/2 and HTTP/3.

Read in this order:

1. [Architecture](architecture.md): the event loop, futures and coroutines, the HTTP server and client, one loop per CPU.
2. [Engine](engine/README.md): nodes, symbols and messages, created from a config file.
   1. [Records](engine/records.md): the plain data structs that messages and symbols are made of, and their text forms.
   2. [Messages](engine/messages.md): message types, message names, dispatchers.
   3. [Symbols](engine/symbols.md): tables of instruments, venues and other symbols.
   4. [Nodes](engine/nodes.md): the parts of an application, their phases, publishing and subscribing.
   5. [Registry and engine](engine/registry.md): how types are registered and instances created.
   6. [Config](engine/config.md): YAML or JSON with comments, interpolation, JSON Schema, the main.
   7. [Between threads](engine/threads.md): the Disruptor, ThrottleDisruptor, ConflatedDisruptor and LVC nodes.
   8. [Network](engine/network.md): TCP and UDP publishers and subscribers.
   9. [Shared memory](engine/shm.md): symbol tables, LVC and Disruptor nodes that tools and other processes read.
   10. [Latency](engine/latency.md): latencies measured by the nodes, logged and published every interval.
   11. [Tables](engine/tables.md): reference data from CSV, JSON, the config, Parquet or SQL.
   12. [HTTP server](engine/http.md): the HttpServer node and its plugins.
   13. [DuckDB](engine/duckdb.md): messages into tables of DuckDB and rolled files, the setup of its database.
   14. [PostgreSQL](engine/postgresql.md): messages into tables, a snapshot of tables and then their changes.
   15. [kdb+](engine/kdb.md): q's IPC, messages into the tables of a q process, the updates of a tickerplant.
3. [Logging](logging.md): Quill, loggers, levels, the log of the engine.
4. [Utilities](util.md): spin locks, pinning threads, time, SPSC ring, Disruptor, last value cache, latency
   histograms and the counter of the CPU (rdtsc).
5. [Benchmarks](benchmarks.md): the numbers of each hot path in one place, with links to the raw results.

Build, run and benchmark: see the [README](../README.md) of the repository.
