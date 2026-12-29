# Benchmarks

The hot paths of nodenative, with their numbers in one place. Each section names the program that measures it (in
`samples/`, built with the samples), the doc that explains the design, and the raw results in
[samples/benchmark_results](../samples/benchmark_results). The docs of the designs keep what a measure decided, and link
to their section here:

- [HTTP](#http): a request to the server, every version, against node.js and Rust servers
- [Dispatcher](#dispatcher): one `publish()` to the subscribers on its thread, and the call of a subscriber
- [Between threads](#between-threads): a message to a node on another thread, through a Disruptor or a
  ConflatedDisruptor node, read by a busy or a libuv thread
- [Last value cache](#last-value-cache): the latest value of a cell, written and read by several threads
- [Tables](#tables): a table of reference data loaded from CSV, read by cell and by column, into and out of DuckDB,
  records into a table, [from a message of q](#tables-from-kdb), [messages into DuckDB](#duckdb-publisher)
- [kdb+ IPC](#kdb-ipc): a batch of trades written and read in q's messages, q's compression, the
  [KdbPublisher](#kdbpublisher) and [KdbSubscriber](#kdbsubscriber) nodes
- [PostgreSQL](#postgresql): a row that [PgSubscriber](#pgsubscriber) reads, from its text and from binary values
- [Clock and latency histograms](#clock-and-latency-histograms): reading the time, recording a latency
- [Network nodes](#network-nodes): a message to another process over [TCP and TLS](#tcp-and-tls),
  [UDP and QUIC](#udp-and-quic), [batches of system calls](#system-calls-and-batches),
  [many TCP subscribers](#many-tcp-subscribers), [announcements](#announcements-of-symbols) and
  [snapshots](#snapshots) of 100k symbols, the [encoding of frames](#encoding-of-frames), the
  [symbol ID fields](#symbol-id-fields) of messages and symbols, also
  [in shared memory](#symbol-id-fields-in-shared-memory), the check of [unknown symbols](#unknown-symbols)
- [Processes in sync](#processes-in-sync): the sync sample, five mirrors of a feed
- [Run them](#run-them)

Unless a section says otherwise: an Intel i9-9980HK laptop (8 cores), macOS 26.7, Apple clang 21, at `-O2`
(RelWithDebInfo, the default build). A laptop is noisy: the programs run in turns, several rounds, and the numbers are
the medians of the rounds, or their range. The load of the machine is in each results file; numbers measured above a
load of about 4 are marked indicative. Both `-O2` and `-O3 -flto` are measured where the order of two designs could
change between them.

## HTTP

A GET with a response of 8 bytes, client and server on the same machine, medians of 5 runs. One request at a time on a
reused connection (`Agent`):

| | p50 | p99 |
|---|---:|---:|
| HTTP/1.1 | 40 µs | 117 µs |
| HTTP/2 | 49 µs | 137 µs |
| HTTP/1.1 + TLS | 59 µs | 198 µs |
| HTTP/2 + TLS | 68 µs | 191 µs |
| HTTP/3 | 104 µs | 246 µs |

Requests per second with 64 connections (HTTP/2: 10 requests at a time on each), against node.js 23.11 and the
fastest Rust servers, [hyper](https://hyper.rs) 1.13 on tokio and [actix-web](https://actix.rs) 4.24 (one runtime per
thread, like `http::Cluster`); their TLS is rustls with aws-lc, nodenative's OpenSSL 4.1:

| Requests per second | 1 thread | 4 threads | 8 threads |
|---|---:|---:|---:|
| HTTP/1.1, nodenative | 111,100 | 173,700 | 175,500 |
| HTTP/1.1, hyper | 131,400 | 183,800 | 173,000 |
| HTTP/1.1, actix-web | 119,000 | 178,400 | 169,100 |
| HTTP/1.1, node.js (1 process) | 35,200 | | |
| HTTP/2 + TLS, nodenative | 153,000 | 474,100 | 614,900 |
| HTTP/2 + TLS, hyper | 208,400 | 394,900 | 386,300 |
| HTTP/2 + TLS, actix-web | 158,800 | 553,700 | 654,200 |
| HTTP/2 + TLS, node.js (1 process) | 28,900 | | |

nodenative serves 3.2 to 5.3 times more requests than node.js. With one thread, hyper serves 1.2 (HTTP/1.1) to 1.4
(HTTP/2) times more; with 4 and 8 threads nodenative serves more HTTP/2 requests than hyper and 6 to 14% fewer than
actix-web. HTTP/1.1 with 4 and 8 threads is limited by the load generator, `h2load`, on the same CPU. New connections
and memory: [README](../README.md#benchmarks). Raw: `2026-12-17-i9-9980HK-macos.tsv`, `2026-12-18-i9-9980HK-macos.tsv`
(`samples/benchmark.sh`, which runs node.js and the Rust servers of
[samples/benchmark_rust](../samples/benchmark_rust) too when `node` and `cargo` are installed).

## Dispatcher

### Publish

A `publish()` on one thread is a call through the dispatcher: it loads the route of the message and calls a function
pointer for each subscriber ([messages](engine/messages.md#cost)). `dispatcher_benchmark` publishes 10 million
messages per case, Intel i9-9980HK, macOS, the median of 5 runs of 15 rounds:

| | `-O2` | `-O3 -flto` | Allocations |
|---|---:|---:|---:|
| `publish(symbol, msg)` to one subscriber | 4.5 ns | 3.5 ns | 0 |
| a v1 message to a v2 subscriber (copy) | 13.6 ns | 13.5 ns | 0 |
| the same, the v2 struct has `upgrade()` | 14.9 ns | 13.8 ns | 0 |
| the same, the new field has a default, without `upgrade()` | 14.3 ns | 13.7 ns | 0 |
| a book with 10 levels to a v1 and a v2 subscriber | 90 ns | 81 ns | 0 |
| a book with 10 levels built for each publish (`push()`), to one subscriber | 19.6 ns | 17.8 ns | 0 |

Load 3.8 at the start, 4.4 at the end, nothing else ran. The new fields of an older version get their defaults, a copy
from `T{}` ([versions](engine/messages.md#versions)). Against the code before, which set the whole struct to 0 and
then copied the older record, a copy is 2 to 3 ns faster at `-O2` (convert 16.4 to 13.6 ns, upgrade 17.0 to 14.9,
defaults 16.5 to 14.3) and the same with LTO (13.4 to 13.5, 14.3 to 13.8, 13.1 to 13.7). A converted book is 2 ns
slower at `-O2` (88 to 90, in each run) and 7 ns faster with LTO (88 to 81). The gain at `-O2` is the call:
`convertRecord()` is now inline for the struct, the arrays stay out of line. Out of line, LTO no longer inlined it into
the dispatcher once it copied the defaults, and its call saved 6 registers: 2.5 ns more per copy. Raw:
`2026-12-27-record-defaults-i9-9980HK-macos.txt`.

`push()` gives its element the defaults of its fields: a copy of `E{}` of a size known when it compiles, a few moves,
where it set the element to 0 with a `memset` of the element size of the array, a call. A book built for each publish is
twice as fast: 39.4 to 19.6 ns at `-O2`, 38.3 to 17.8 with LTO (another run, load 3.3, then 2.9). The other cases have
the same instructions as before in every function of the dispatcher (objdump); they were up to 2 ns slower at `-O2` and
faster with LTO, as their code moved in its cache lines. Raw: `2026-12-27-made-record-defaults-i9-9980HK-macos.txt`.

The `upgrade()` hook, before the defaults (indicative: another session ran its tests, load 2.8, then 8.6). The copy for
a subscriber of a newer version is out of the loop of `route()`, in a function that is never inlined, and the dispatcher
picks the `upgrade()` of each route at `start()`. Against the code before the hook, a publish without a copy is 1.3 ns
faster (`-O2`) and 2 ns faster with LTO, which now inlines `route()` into the caller; a copy costs about the same, a
converted book 5 ns more with LTO. A first design checked the versions in each copy (`-O2`: about 2 ns more per copy), a
second kept the copy in the loop (LTO: 2 ns more for a publish without a copy). The numbers before this program (5.4,
13.6 and 91 ns) came from a program that is not in the repository. Raw:
`2026-12-24-dispatcher-upgrade-i9-9980HK-macos.txt`.

### The call of a subscriber

`handler_benchmark` calls 1, 4 and 16 subscribers like `publish()` does: a function pointer and its context, the
subscription of the dispatcher, against `std::function`
([why not std::function](engine/messages.md#why-not-stdfunction)):

| | Subscription | `std::function` |
|---|---|---|
| Size | 16 bytes | 48 (libc++), 32 (libstdc++) |
| Allocations, a callable of 40 bytes | 0 | 1 |
| Call, macOS, clang, libc++ (`-O2` and `-O3 -flto`) | 1.2 to 2.1 ns | 1.7 to 3.0 ns |
| Call, Linux, GCC 14, libstdc++ (in Docker, indicative) | 1.2 to 2.0 ns | 1.6 to 2.9 ns |

The pointer is faster by 0.2 to 0.9 ns per call in every case but one: with GCC, a method and 16 subscribers, the
place of the loop in the code decides which one wins (2.0 against 1.6 ns at `-O2`; 1.22 against 1.33 ns with
`-falign-loops=64`). Raw: `2026-12-22-handler-i9-9980HK-macos.txt`.

### Typed publishers

`MsgPublisher<T, S>` checks the message and the symbol type at compile time
([symbols of a message](engine/nodes.md#symbols-of-a-message)), and handlers may take `S::Id`. Both cost nothing:
`samples/msg_publisher_codegen.py out/cmake` compiles `msg_publisher_codegen.cpp` at `-O2` and `-O3` and compares
the instructions of each pair. The pairs are a publish through `Publisher` and through `MsgPublisher`, and the thunk of
a handler taking a `SymbolId` and one taking `S::Id`, for a method, a function object and a Disruptor reader. Each pair
has the same instructions (14, 7, 8 and 8), with Apple clang 21 on macOS: `S::Id` is 8 bytes, passed in a register like
the `SymbolId`. Raw: `2026-12-27-msg-publisher-codegen-i9-9980HK-macos.txt`.

## Between threads

`engine_benchmark`: a message of 32 bytes in a whole engine, from before `publish()` to the handler of a node, on the
same thread or on another thread through a Disruptor or a ConflatedDisruptor node, whose thread is busy or libuv
([threads](engine/threads.md#threads)). The latencies are of one message at a time, so none waits in a queue: the next
one is published as soon as the last was handled, or 100 µs later, when a libuv reader sleeps. The throughput is of
messages published as fast as possible. macOS can't pin threads. Three rounds of 100000 messages at a load of 3; the
latencies include a read of the clock, 35-44 ns:

| From before `publish()` to the handler | p50 | p99 | p99.9 |
|---|---:|---:|---:|
| Same thread (a dispatcher) | 37-48 ns | 39-50 ns | 40-67 ns |
| Disruptor, reader thread busy | 143-168 ns | 196-219 ns | 0.23-1.2 µs |
| ConflatedDisruptor, reader thread busy | 195-206 ns | 241-328 ns | 0.35-2.3 µs |
| Disruptor, reader thread libuv | 501-547 ns | 552-637 ns | 20-25 µs |
| ConflatedDisruptor, reader thread libuv | 544-607 ns | 598-692 ns | 16-25 µs |
| Disruptor, reader thread busy, 100 µs apart | 164-165 ns | 1.2-1.5 µs | 14-27 µs |
| Disruptor, reader thread libuv, 100 µs apart (a wakeup each) | 4.0-5.4 µs | 40-51 µs | 69-81 µs |
| Disruptor, libuv, `spin: 200us`, 100 µs apart | 180-199 ns | 1.2-1.7 µs | 18-30 µs |
| Disruptor, libuv, `spin: 50us`, 100 µs apart (it sleeps) | 3.9-4.1 µs | 52-56 µs | 81-87 µs |

| Published as fast as possible (1 million) | per message | messages/s |
|---|---:|---:|
| Same thread | 5.7-6.5 ns | 154-177 M |
| Disruptor, reader thread busy | 37-51 ns | 20-27 M |
| Disruptor, reader thread libuv | 30-34 ns | 30-33 M |
| ConflatedDisruptor, reader thread busy (99% handled, the others replaced) | 97-139 ns | 7-10 M |

- On the same thread, a publish is a call through the dispatcher: a few nanoseconds.
- To another core, the message crosses in cache lines: about 100 ns on this machine. The ConflatedDisruptor moves more
  of them (the cell, the flag of the key, the key), so it costs more than a Disruptor, but its publishers never wait.
- With one publisher and one subscriber, the Disruptor uses its ring of slots, whose reader finds the sequence in the
  line of the frame: 112-140 ns at p50 (medians of 3 runs) against 155-247 ns with an `SpscRing`
  (`-DNNATIVE_DISRUPTOR_SPSC=ON`, the default before), 35-49 against 51-67 ns per message, at `-O2` and `-O3 -flto`
  ([Disruptor](util.md#disruptor)).
- A libuv thread sleeps when it has nothing to do, and a publish wakes it up: about 4 µs at p50 on macOS, 40-51 µs at
  p99. A message that comes while the thread still runs its rounds costs no wakeup: 0.5 µs.
- With `spin` ([threads](engine/threads.md#threads)) longer than the time between the messages, a libuv thread never
  sleeps between them, and a message takes what it takes with a busy thread. Shorter, it sleeps, and gains nothing. While
  it spins its loop runs every 10 µs: in every round a message took 419-499 ns at p50, every 2 µs 283-335 ns, every
  10 µs 180-199 ns, a busy thread 160-205 ns (the spin rows of the table: runs of their own, at a load of 3 to 4).
  `2026-12-24-engine-spin-i9-9980HK-macos.txt`.
- Until 2026-12-24, `Loop::run_nowait()` called libuv's poll, a `kevent()` with a zero timeout, which takes 15 µs on
  macOS when nothing is ready (0.15 µs for `epoll_wait()` on Linux). A libuv thread called it after each round with
  work, and a busy thread every `interval`: a message that came meanwhile waited. Before the check that skips it
  ([event loop](architecture.md#event-loop)), in the same runs: a libuv reader 12.9-15.7 µs at p50 and 35-46 µs at
  p99, a Disruptor's busy reader 14-17 µs at p99.9, and 5.2-9.7 µs at p99 with 100 µs between the messages.
- A busy thread reads the clock in each round, to run its loop every `interval`, and pauses (`pause`) in a round
  without work. Reading the clock every 64 rounds only, and not pausing, didn't lower the latency (the crossing between
  cores dominates it) and lowered the throughput by a third: a reader that spins faster takes the cache lines of the
  ring away from the publisher more often. For the same reason a libuv reader was faster while each of its rounds
  ended with the 15 µs poll (23-26 ns per message): it took larger batches.
- The slow messages of a busy thread that remain (p99.9 up to 16 µs in some runs) come from the system, which moves or
  interrupts a thread it can't pin.

Raw: `2026-12-24-loop-nowait-i9-9980HK-macos.txt`, before: `2026-12-23-disruptor-slots-1to1-i9-9980HK-macos.txt`.

## Last value cache

`lvc_benchmark`, medians at `-O2` and `-O3 -flto`, load 4-6: indicative ([LastValueCache](util.md#lastvaluecache)). A
read of a cell that nobody writes takes 4-5 ns (32 bytes) to 11-12 ns (256 bytes), a publish 5-8 ns to 13-17 ns. While
a publisher writes the same cell all the time, a read takes:

| Value | 1 copy | 2 copies (default) | 4 copies |
|---|---|---|---|
| 32 bytes | 46-52 ns, 1.4-1.5 tries | 33-46 ns, 1.0-1.3 tries | 29-40 ns, 1 try |
| 64 bytes | 1.2-4.1 µs, 17-55 tries | 117-130 ns, 1.9-2 tries | 36-47 ns, 1 try |
| 256 bytes | 8.5-19 µs, 99-215 tries | 267-282 ns, 2.7-2.8 tries | 75 ns, 1 try |

A read retries when a publisher came around to its copy while it read. `-O3 -flto` makes a publish 20-40% faster and the
reads of 32 and 64 bytes 10-28% faster; 256 bytes don't change. Raw: `2026-12-22-lvc-copies-i9-9980HK-macos.txt`.

Against a plain seqlock (one copy: its sequence and its value, no state, no choice of a copy), at load 3.4-4.8:
indicative. Medians of 15 rounds, `-O2` / `-O3 -flto`. Busy writer: another thread publishes the cell all the time.

| | Seqlock | 1 copy | 2 copies | 4 copies |
|---|---:|---:|---:|---:|
| Read, 32 bytes | 4.4 / 3.0 ns | 5.0 / 3.5 ns | 5.0 / 3.5 ns | 5.0 / 3.5 ns |
| Read, 64 bytes | 5.1 / 3.4 ns | 5.5 / 4.1 ns | 5.5 / 4.2 ns | 5.4 / 4.2 ns |
| Read, 256 bytes | 9.5 / 8.7 ns | 10.2 / 9.6 ns | 10.1 / 10.2 ns | 10.2 / 9.7 ns |
| Publish, 32 bytes | 3.0 / 3.0 ns | 7.0 / 4.9 ns | 7.1 / 4.9 ns | 7.1 / 4.9 ns |
| Publish, 64 bytes | 3.9 / 3.7 ns | 7.8 / 5.6 ns | 7.7 / 5.6 ns | 7.7 / 5.7 ns |
| Publish, 256 bytes | 9.4 / 9.7 ns | 16.0 / 12.1 ns | 14.9 / 12.0 ns | 15.0 / 12.6 ns |
| Read, 32 bytes, busy writer | 60 / 58 ns | 58 / 50 ns | 51 / 42 ns | 47 / 43 ns |
| Read, 64 bytes, busy writer | 10.8 / 9.1 µs | 4.7 / 13.3 µs | 160 / 125 ns | 51 / 43 ns |
| Read, 256 bytes, busy writer | 51 / 47 µs | 23 / 28 µs | 309 / 424 ns | 68 / 73 ns |
| Tries, busy writer, 32/64/256 B (`-O2`) | 1.3 / 164 / 785 | 1.4 / 64 / 292 | 1.0 / 2.5 / 3.4 | 1.0 / 1.0 / 1.0 |
| Publish of the busy writer, 64 bytes | 8.8 / 9.6 ns | 20 / 12 ns | 45 / 43 ns | 49 / 43 ns |
| Publish of the busy writer, 256 bytes | 20 / 19 ns | 27 / 30 ns | 73 / 64 ns | 61 / 59 ns |

A read and a publish alone don't depend on the copies: the state costs the same with 1 or 4. The reads differ by less
than the layout of the code moves them at `-O2` (a later run of the same seqlock code gave 3.3-4.4 ns for 32 bytes); at
`-O3 -flto` the seqlock reads 0.5-0.9 ns faster in every run. The publish pays for the state: load it, pick the copy,
store it. Under a busy writer the seqlock starves like 1 copy, and its publisher runs almost undisturbed because the
reader rarely finishes. With 2 and 4 copies the reads finish, and the publisher waits for the cache lines they take:
43-73 ns a publish.
Raw: `2026-12-23-lvc-seqlock-i9-9980HK-macos.txt`.

The publish is always inlined: at `-O2` clang called it, and inlining it saves 0.5-1.2 ns (32 bytes: 7.1 -> 6.2 ns).
A publisher that kept its own copy of the states, so as never to load a cell before storing to it, was measured and
not kept: nothing gained alone, a busy writer of 32 bytes 20-30 ns faster whose readers retried more, and no change
in `engine_benchmark`. Raw: `2026-12-23-lvc-publish-i9-9980HK-macos.txt`.

### Cycle cache

`lvc_cycle_benchmark`: a cycle reads 16 cells, each 1, 2 or 8 times, straight from the cache (direct) or through an
[LvcCycleCache](util.md#lvccyclecache) (cycle); busy: another thread publishes the 16 cells in turns all the time, idle:
nobody publishes. Medians of 15 rounds, ns per cycle, `-O2` / `-O3 -flto`, 2 copies, load 2.2-3.2:

| Cells, reads of each | Idle, direct | Idle, cycle | Busy, direct | Busy, cycle |
|---|---:|---:|---:|---:|
| 32 bytes, 1x | 72 / 66 | 71 / 44 | 276 / 435 | 324 / 767 |
| 32 bytes, 2x | 145 / 143 | 103 / 56 | 603 / 802 | 397 / 749 |
| 32 bytes, 8x | 548 / 532 | 323 / 129 | 2330 / 3276 | 661 / 865 |
| 64 bytes, 1x | 90 / 83 | 69 / 45 | 447 / 552 | 500 / 635 |
| 64 bytes, 2x | 177 / 171 | 106 / 56 | 904 / 1059 | 586 / 678 |
| 64 bytes, 8x | 695 / 650 | 329 / 131 | 3539 / 4327 | 865 / 808 |
| 256 bytes, 1x | 193 / 178 | 71 / 45 | 1040 / 878 | 1109 / 939 |
| 256 bytes, 2x | 382 / 363 | 105 / 56 | 2115 / 1690 | 1148 / 955 |
| 256 bytes, 8x | 1490 / 1409 | 322 / 129 | 8316 / 6733 | 1502 / 1159 |

Idle, the cycle cache skips the copy of the cells that didn't change: it costs what direct reads of 32 bytes cost, and
less for larger values; a further read costs 1-2 ns. Busy, the cells change between two cycles, so each first read
copies: 2 reads of each cell are 1.1-1.8x faster through the cycle cache, 8 reads 3.5-5.8x, but 1 read is 1.1-1.8x
slower (`-O3 -flto`, 32 bytes: 767 against 435 ns). A shorter run, of the busy cases only, gave the same cost for both
at 1 read: under a busy writer the first reads depend on where the memory falls. A first run without the alignment of
the cycle cache, and with the benchmark's stop flag next to it, lost up to 2x more: both shared a cache line with
what the writer reads. Raw: `2026-12-23-lvc-cycle-cache-i9-9980HK-macos.txt`.

With a transform: the cells hold quotes, and each read uses the mid price. direct: read the quote, compute the mid;
cycle: the quote from an `LvcCycleCache`, compute the mid; transform: the mid an
[LvcCycleTransform](util.md#lvccyclecache) computed once per new quote, which keeps the mids only. Medians, ns or µs per
cycle, `-O2` (15 rounds, load 3.0-5.1) / `-O3 -flto` (10 rounds, load 2.7-3.4):

| Cells, quote, reads of each, writer | Direct | Cycle | Transform |
|---|---:|---:|---:|
| 16, 64 bytes, 1x, idle | 88 / 92 ns | 86 / 61 ns | 43 / 46 ns |
| 16, 64 bytes, 4x, idle | 369 / 365 ns | 252 / 112 ns | 77 / 78 ns |
| 16, 64 bytes, 1x, busy | 433 / 418 ns | 506 / 811 ns | 302 / 565 ns |
| 16, 64 bytes, 4x, busy | 1704 / 1733 ns | 715 / 814 ns | 380 / 626 ns |
| 16, 256 bytes, 1x, idle | 196 / 196 ns | 92 / 63 ns | 44 / 54 ns |
| 16, 256 bytes, 4x, idle | 797 / 773 ns | 244 / 139 ns | 74 / 90 ns |
| 16, 256 bytes, 1x, busy | 970 / 925 ns | 1061 / 981 ns | 740 / 1153 ns |
| 16, 256 bytes, 4x, busy | 3916 / 3628 ns | 1315 / 1123 ns | 819 / 1209 ns |
| 4096, 64 bytes, 1x, idle | 29.5 / 28.6 µs | 25.6 / 19.9 µs | 16.5 / 16.2 µs |
| 4096, 64 bytes, 4x, idle | 116.8 / 118.8 µs | 68.3 / 47.4 µs | 24.7 / 24.1 µs |
| 4096, 64 bytes, 1x, busy | 53.9 / 77.2 µs | 56.4 / 206.7 µs | 65.4 / 45.5 µs |
| 4096, 64 bytes, 4x, busy | 228.9 / 295.7 µs | 99.3 / 217.6 µs | 108.8 / 48.3 µs |
| 4096, 256 bytes, 1x, idle | 67.5 / 66.3 µs | 31.7 / 26.9 µs | 17.0 / 17.4 µs |
| 4096, 256 bytes, 4x, idle | 268.3 / 250.4 µs | 88.4 / 72.1 µs | 26.3 / 24.9 µs |
| 4096, 256 bytes, 1x, busy | 114.0 / 161.7 µs | 118.2 / 190.2 µs | 95.0 / 91.8 µs |
| 4096, 256 bytes, 4x, busy | 465.3 / 627.8 µs | 172.9 / 230.6 µs | 132.3 / 92.0 µs |

The transform is the fastest in most cases: it reads no value for an unchanged cell, computes once per new value, and
its cells (32 bytes for a mid) stay in the caches closest to the core, which counts with 4096 cells: 4 reads of each
take 24-26 µs per cycle against 47-88 µs (cycle) and 117-268 µs (direct) idle, 48-132 µs against 99-231 and 229-628
busy. It loses in some cases with a busy writer: 16 cells of 64 bytes read once at `-O3 -flto` (565 against 418 ns
direct), 16 cells of 256 bytes at `-O3 -flto` (1.15-1.21 µs, the cycle cache 0.98-1.12 µs), and 4096 cells of 64 bytes
at `-O2` (read once 65 against 54 µs direct, 4 times 109 against 99 µs for the cycle cache). The same run measured
`LvcCycleCache` before and after it shares its code with the transform: within the ranges of each other. Raw:
`2026-12-23-lvc-cycle-transform-i9-9980HK-macos.txt`.

### Engine cycle cache

`lvc_engine_benchmark`: a cycle reads each of 16 symbols 1 or 4 times and uses the mid price of their quotes, through
the [engine's LvcCycleCache](engine/threads.md#cycle-cache) of an LVC node (local) or of an LVC node with `from:`, the
cells of another instance in shared memory (remote). Util: the `LvcCycleCache` of a `LastValueCache`, the same cells
without the engine. Busy: another thread publishes the 16 symbols in turns all the time, through the engine's
dispatcher, which is slower than a publish into the cache: compare the engine's columns among themselves. Medians of 15
rounds, ns per cycle, `-O2` / `-O3 -flto`, load 2.8-10.9: indicative.

| Quote, reads of each, writer | Util cycle | Local direct | Local cycle | Remote direct | Remote cycle |
|---|---:|---:|---:|---:|---:|
| 64 bytes, 1x, idle | 83 / 70 | 163 / 124 | 105 / 116 | 215 / 169 | 104 / 110 |
| 64 bytes, 4x, idle | 220 / 133 | 641 / 488 | 159 / 185 | 856 / 670 | 159 / 176 |
| 256 bytes, 1x, idle | 80 / 71 | 266 / 234 | 108 / 116 | 347 / 299 | 104 / 112 |
| 256 bytes, 4x, idle | 218 / 152 | 1054 / 949 | 167 / 183 | 1412 / 1162 | 160 / 179 |
| 64 bytes, 1x, busy | 571 / 545 | 364 / 317 | 302 / 283 | 424 / 337 | 355 / 297 |
| 64 bytes, 4x, busy | 725 / 692 | 1430 / 1271 | 490 / 453 | 1753 / 1386 | 508 / 489 |
| 256 bytes, 1x, busy | 1212 / 1168 | 941 / 791 | 932 / 823 | 1008 / 882 | 962 / 872 |
| 256 bytes, 4x, busy | 1465 / 1328 | 3500 / 3240 | 1089 / 1037 | 3853 / 3488 | 1172 / 1063 |

A first version called one function at every read: the check of the cycle, then the read of the cache. It also
checked the type against the subscriber's fields after each call, which the compiler had to load again. 4 reads of
each symbol took 266-332 ns idle (`-O2`), 1.4-2.1x more than now. Now the `Cycle` checks the cycle inline and calls
only for the first read of a symbol, and it holds copies of what doesn't change during the cycle: it is a local of its
caller, so the compiler keeps them in registers across the calls. 1 read stayed within the noise; the util column,
the same code in both builds, moved up to 20%. The engine's reads cost 2-3 ns more than the util cache's for the same
cells, direct and first reads alike, with the cells in shared memory or not. Raw:
`2026-12-24-lvc-engine-cycle-i9-9980HK-macos.txt`.

### Older versions in shared memory

`lvc_engine_benchmark`'s older cases: the other instance publishes version 1 of the quotes, this one knows version 2,
with one more field that `upgrade()` sets, so its LVC node with `from:` converts at each read ([shm.md](engine/shm.md)).
Remote: the same cells in the version of the reader, no conversion. Medians of 5 rounds,
ns per cycle, `-O2` / `-O3 -flto`, load 2.9-4.2: indicative.

| Quote, reads of each, writer | Remote direct | Older direct | Remote cycle | Older cycle |
|---|---:|---:|---:|---:|
| 64 bytes, 1x, idle | 195 / 170 | 290 / 322 | 108 / 100 | 169 / 184 |
| 64 bytes, 4x, idle | 790 / 674 | 1130 / 1239 | 181 / 153 | 239 / 262 |
| 256 bytes, 1x, idle | 325 / 268 | 400 / 431 | 113 / 97 | 173 / 211 |
| 256 bytes, 4x, idle | 1267 / 1105 | 1560 / 1695 | 181 / 153 | 217 / 282 |
| 64 bytes, 1x, busy | 407 / 348 | 478 / 543 | 355 / 297 | 469 / 633 |
| 64 bytes, 4x, busy | 1616 / 1369 | 1811 / 2005 | 518 / 479 | 582 / 708 |
| 256 bytes, 1x, busy | 952 / 917 | 1127 / 1170 | 965 / 959 | 1053 / 1200 |
| 256 bytes, 4x, busy | 3753 / 3605 | 4489 / 4677 | 1125 / 1103 | 1174 / 1342 |

A converted direct read of 64 bytes costs about 6 ns more at `-O2`: one copy into the reader's record, the zeros of the
new field, the call of `upgrade()`. The first read of a symbol in a cycle about 4 ns more, also when it didn't change.
The conversion is a function of its own, never inlined: inlined into the cycle's read, it took registers from the copy
of the cells that need none, 2-11% slower at `-O2`. Out of line, those reads gain one compare and a jump: an A/B of the
library, with the same benchmark on both sides, stayed within -2% and +8% at `-O2`; at LTO the turns spread as much as
the differences. Raw: `2026-12-24-lvc-from-versions-i9-9980HK-macos.txt`.

### Symbol ID fields of an LVC with from

`lvc_engine_benchmark`'s refs cases: the quotes of the remote cases with two `SymbolIdOf<MainSymbol>` fields, which the
LVC node with `from:` translates at each read that copies a quote
([shm.md](engine/shm.md#reading-the-lvc-of-another-instance)). Before, the same quotes were copied as they were, with
the IDs of the other instance. 4 turns of each build, the order reversed every other turn, medians of 5 rounds, ns per
cycle of 16 symbols, `-O2` / `-O3 -flto`, load 2.8-3.4.

| Quote, reads of each, writer | Direct, before | Direct, after | Cycle, before | Cycle, after |
|---|---:|---:|---:|---:|
| 64 bytes, 1x, idle | 219 / 163 | 353 / 283 | 95 / 96 | 152 / 130 |
| 64 bytes, 4x, idle | 829 / 687 | 1437 / 1077 | 150 / 150 | 226 / 180 |
| 256 bytes, 1x, idle | 346 / 295 | 433 / 361 | 107 / 101 | 150 / 130 |
| 256 bytes, 4x, idle | 1383 / 1245 | 1764 / 1432 | 150 / 166 | 220 / 213 |
| 64 bytes, 1x, busy | 432 / 341 | 523 / 460 | 294 / 301 | 511 / 558 |
| 64 bytes, 4x, busy | 1620 / 1365 | 2119 / 1929 | 427 / 454 | 705 / 631 |
| 256 bytes, 1x, busy | 947 / 890 | 1103 / 999 | 841 / 916 | 1126 / 1086 |
| 256 bytes, 4x, busy | 3886 / 3505 | 4460 / 3902 | 1027 / 1052 | 1268 / 1253 |

A direct read of 64 bytes costs 8 ns more (13.7 against 22.1 ns at `-O2`, 10.2 against 17.7 at `-O3 -flto`): a call,
then for each field a load of the map of its table and one of the local ID. In a cycle, the first read of a symbol that
didn't change costs 2.7-3.6 ns more at `-O2`, 1.8-2.1 at `-O3 -flto`. With a writer that writes the cells all the
time, a read of the cycle costs 11-18 ns more, a direct one 6-10 ns: the plain read of a cycle is the fast one there
(18 ns against 27 for a direct read at `-O2`), and the converted reads of older versions cost 11-13 ns more than it
too (run 1 of the raw results).

What the turns decided, in the same harness:

- The cycle read a cell once, comparing its version. A first version loaded the version, then read the cell, which
  loads it again: with a busy writer, which takes the cache line back in between, a read cost 25 ns more (712 against
  306 per cycle at `-O2`). But reading at once costs a symbol that didn't change 5.6 ns more than the plain read,
  against 3.1 with its version first: the copy's code saves registers before it compares. So a cell found unchanged at
  its last read is checked by its version first, the others are read at once.
- The fields of the struct are translated in the read, those of the arrays by a function of their own: a function
  for both, called after the copy, cost 11.8 ns per direct read instead of 7.8.
- The reads of names without symbol ID fields gain one instruction: a byte compared instead of a pointer (the
  converted read one more `xor`). Between the builds the remote and older cases move by -24% to +15%, in both
  directions: the layout of the code.

Raw: `2026-12-25-lvc-from-refs-i9-9980HK-macos.txt`.

### Push or pull

`lvc_local_benchmark`: a calculation that uses the mid price of quotes of 64 bytes, each cycle reading each of 16 or
4096 cells 1 or 4 times. Pull: a `LastValueCache` of the quotes, through an `LvcCycleTransform` of their mids. Push: a
`Disruptor` of 1024 slots of the quotes, drained at the start of each cycle into an [LvcLocal](util.md#lvclocal) of
mids. The writer publishes the cells in turns: not at all, one quote per microsecond, or all the time (busy). Medians
of 15 rounds, per cycle, `-O2` / `-O3 -flto`; the writer's millions of publishes per second at `-O3 -flto` (pull /
push), and the quotes a push cycle handled. Load 3.6-5.5: indicative.

| Cells, reads of each, writer | Pull | Push | Writer, Mpub/s | Quotes per push cycle |
|---|---:|---:|---:|---:|
| 16, 1x, none | 62 / 47 ns | 12 / 10 ns | - | 0.0 |
| 16, 4x, none | 102 / 80 ns | 26 / 22 ns | - | 0.0 |
| 16, 1x, 1 per µs | 68 / 52 ns | 13 / 10 ns | 1 / 1 | 0.0 |
| 16, 4x, 1 per µs | 109 / 88 ns | 29 / 24 ns | 1 / 1 | 0.0 |
| 16, 1x, busy | 415 / 608 ns | 799 / 825 ns | 62 / 106 | 77.2 |
| 16, 4x, busy | 550 / 712 ns | 1446 / 1612 ns | 65 / 107 | 147.0 |
| 4096, 1x, none | 17.2 / 16.6 µs | 1.1 / 1.0 µs | - | 0.0 |
| 4096, 4x, none | 26.2 / 24.5 µs | 4.3 / 4.2 µs | - | 0.0 |
| 4096, 1x, 1 per µs | 17.5 / 17.2 µs | 1.1 / 1.1 µs | 1 / 1 | 1.1 |
| 4096, 4x, 1 per µs | 27.6 / 25.2 µs | 4.5 / 4.4 µs | 1 / 1 | 4.5 |
| 4096, 1x, busy | 53.6 / 46.4 µs | 10.3 / 9.5 µs | 88 / 107 | 980.4 |
| 4096, 4x, busy | 58.1 / 52.4 µs | 12.0 / 11.7 µs | 79 / 87 | 1021.1 |

Push wins whenever few cells change: 3.6-5.2x with 16 cells, 5.7-16x with 4096, where a pull cycle loads the state
of every cell it reads and a push cycle checks an almost empty ring. With 4096 cells and a busy writer push still wins
4.5-5.2x: the ring is almost full at each cycle (980-1021 of its 1024 quotes), so the writer waits for room.
With 16 cells and a busy writer pull wins (415-712 against 799-1612 ns): a push cycle handles 77-147 quotes for 16
cells. A Disruptor's writer waits when its reader falls behind (here it publishes as fast as the reader drains); a
writer that can't wait, a feed, needs a ring for its bursts, or drops the quotes that `tryPublish()` finds no room
for. Raw: `2026-12-23-lvc-local-push-pull-i9-9980HK-macos.txt`.

## Symbol tables

`symbol_benchmark`: lookups in a table of 1000 or 100000 symbols (names of 64 bytes), in a shuffled order. Medians of
25 rounds, ns per lookup, `-O2` / `-O3 -flto`, load 2.8-4.2:

| Case | 1000 symbols | 100000 symbols |
|---|---:|---:|
| `getIndex()` of a known symbol | 34.3 / 34.1 | 56.3 / 55.4 |
| `find()` of a known symbol | 33.1 / 31.2 | 58.8 / 53.4 |
| `find()` of a missing symbol | 25.2 / 20.7 | 38.1 / 35.6 |
| `getIndex()` of a new symbol | 37.7 / 36.8 | 66.7 / 64.0 |
| `getIndex()` through a parent view, a table of 3 levels | 33.5 / 33.7 | 61.4 / 58.6 |
| `getIndex()` that fills the derived levels of a symbol a parent added | 44.9 / 44.3 | 71.6 / 71.0 |

The hash of the name and the compare of the symbol take most of a lookup. The
[fill of a level](engine/symbols.md#filling-the-levels) costs about 10 ns, once per symbol and level: the lock, the copy
of the level's fields, the store of the filled size.
Lookups of known symbols cost what they cost before the fill existed, within the noise of a run (single turns vary by
4-8 ns): they compare the key with the smallest filled size of the table, one load, and stop there when every symbol
was added at one level. Raw: `2026-12-24-symbol-fill-i9-9980HK-macos.txt` (15 rounds at load 2.8-3.5, which gave
47.0 / 44.4 ns for a known symbol of 100000: the 100000 cases vary most between runs).

Each add and each fill also writes the table's [log of changes](engine/symbols.md#changes-of-a-table-symbolpublisher):
the claim, the entry of the ring, then the count, under the lock it holds anyway, about 7 instructions. Measured
before and after in turns, it costs within the noise: 1000 symbols, a new symbol 36.7 -> 37.7 ns (`-O2`) and
36.8 -> 36.8 (`-O3 -flto`), a fill 43.8 -> 44.9 and 44.1 -> 44.3, while `find()`, whose code didn't change, moved by as
much (31.9 -> 33.1). Lookups don't see the log. Raw: `2026-12-24-symbol-changes-i9-9980HK-macos.txt`.

A key longer than the identity is compared with the fields its symbol has filled, to
[warn of other values](engine/symbols.md#filling-the-levels): `getIndex()` of a known symbol through the table's own
type (80 bytes, 16 after the name) 30.0 -> 32.8 ns at 1000 symbols (`-O2`; `-O3 -flto` 29.5 -> 32.8), the first fill
of a level 39.4 -> 41.3 (`-O3 -flto`), keys of the identity unchanged within the noise: one load and a compare stop
them, as before. The compare is inline, in words, and stops at the first difference: `memcmp` cost 10 ns (two calls
through a stub), a loop the compiler made a vector loop 5. 8 turns, load 2.3-4.8, indicative. Raw:
`2026-12-24-symbol-kept-warning-i9-9980HK-macos.txt`.

## Tables

`table_benchmark` loads a table of 200,000 rows and 8 columns from a CSV text: texts of 9, 4 and 40 bytes, a float, two
ints (one null in 10 rows), a bool and a timestamp. Then it reads the table and hands it to DuckDB
([kept by column](engine/tables.md#kept-by-column)). ns per row, the median of 5 runs of 5 rounds, before and after the
columns became vectors of the types they keep:

| | `-O2` before | after | `-O3 -flto` before | after |
|---|---:|---:|---:|---:|
| `parseCsv()`, then `convert()` of the timestamp | 3054 | 3041 | 2887 | 2675 |
| every cell with its getter: `null()`, then `text()`, `number()`... | 33.0 | 37.4 | 19.3 | 18.5 |
| the same with `cells<T>()` and `validity()` | | 8.8 | | 6.1 |
| `rows<T>()`: each row into a record | 2199 | 2199 | 2311 | 2075 |
| `TableDatabase::add()`: into DuckDB | 506 | 298 | 533 | 305 |
| `query("SELECT * FROM t")`: from DuckDB into a table | 387 | 234 | 415 | 234 |
| bytes that the table holds per row | 161 | 137 | 161 | 137 |

Load 3.4 at the start and 3.2 at the end, higher in the middle: indicative. DuckDB takes and gives chunks of columns: a
column that both keep alike is one `memcpy` per chunk, where each cell was a call. That's 40% less per row both ways.
The texts are views of blocks of their column instead of `std::string`s: 24 bytes less per row. The getters of a cell
cost 0.3 ns more each at `-O2`, the same with LTO: their code has a switch on the type that the column keeps, since a
bool has 1 byte, where every type but the texts had 8. Padding the descriptor of a column to 128 bytes, so that the
getters find it with a shift rather than a multiply, changed nothing. `cells<T>()` reads a column 3 to 4 times faster
than the getters. Raw: `2026-12-27-table-columns-i9-9980HK-macos.txt`.

`rows<T>()` cost 2 µs per row, before and after: `RowReader::read()` built the place of an error for each cell ("table
t, row 3, column qty"), and `setFieldNanos()` the text of each time, which only a string field and the errors use. Now
a catch adds the place to an error, and the text is made only when used. Run again, `-O2` then `-O3 -flto`:

| ns per row | before | place on an error | and text when used |
|---|---:|---:|---:|
| `-O2` | 2240 | 951 | 91 |
| `-O3 -flto` | 2125 | 862 | 89 |

24 times faster. Load 3.8 at the start, 11.7 at the end: indicative; another build slowed the last turn of `-O3
-flto`, the median of 5 turns leaves it out. Raw: `2026-12-27-row-reader-errors-i9-9980HK-macos.txt`.

The way back: the records of `rows<T>()` into a table again, by the columns of their type
([`RecordSchema`](engine/tables.md#records-into-a-table-columns-and-paths), what the nodes that write other formats
use). ns per row, the median of 5 turns:

| | `-O2` | `-O3 -flto` |
|---|---:|---:|
| `append()` of one record | 269 | 265 |
| `append()` of 1000 records | 139 | 143 |

Load 3.6 at the start, 4.9 at the end: indicative. One record at a time, `Table::addRow()` resizes each column for
each row, more than half of the time. A batch adds its rows at once, then sets the cells column by column; what it has
left is the work: the end of each text, its copy, the growth of the columns. Raw:
`2026-12-27-field-schema-i9-9980HK-macos.txt`.

### Tables from kdb+

`table_benchmark` also reads its table from a message of q, as the table format
[kdb](engine/tables.md#kdb-a-query-of-q) does: symbol and venue as symbols, note as strings, traded from 2000. `kdb`:
the message checked (`readMessage()`), then `kdb::toTable()`, whose columns read their cells in the message where they
can (the texts, price, qty and active; limit has nulls and traded moves to 1970: copied); `kdbcopy`: every column
copied; `kdbcols`: `columns` on the table of `kdb`, its cells read in the message, not aligned. On a Linux host with an
AMD Ryzen AI 9 HX PRO 370 (Debian 13, GCC 14, pinned to 3 of its Zen 5 cores), one case per run, before (master) and
after in turns. ns per row, the median of 5 turns of 5 rounds:

| | `-O2` before | after | `-O3 -flto` before | after |
|---|---:|---:|---:|---:|
| `csv` | 591 | 604 | 630 | 627 |
| `scan` | 20.9 | 20.3 | 7.9 | 8.5 |
| `columns` | 2.6 | 2.7 | 2.6 | 2.7 |
| `rows` | 52.8 | 50.5 | 38.9 | 38.7 |
| `schema` | 69.0 | 65.4 | 57.8 | 57.0 |
| `batch` | 44.8 | 45.4 | 45.7 | 45.3 |
| `add` | 107 | 103 | 102 | 103 |
| `query` | 83.4 | 82.5 | 80.5 | 79.7 |
| `kdb` | | 26.5 | | 27.1 |
| `kdbcopy` | | 42.6 | | 42.0 |
| `kdbcols` | | 2.4 | | 2.5 |

A table from q takes 27 ns a row in place, 42 copied, 22 times less than from its CSV: no text to parse. Its cells in
the message read as fast as those of a vector (`kdbcols`, `columns`). But it keeps the whole message: 65 bytes a row
and the 95 of the message, 160, where the copy holds 137 and lets the message go.

The other cases: a write to a cell checks first that its column doesn't borrow its cells. The copy of borrowed cells
is a function of its own, which the setter jumps to: inlined, it made each write save 6 registers with LTO, and
`schema` took 65.1 ns, 13% more, until the check alone stayed inline. A column's descriptor grew from 136 to 168 bytes
(the buffer, its flag and its count of cells): the loop of `scan` is the same code but for that stride, and costs 0.6
ns more a row with LTO, 0.6 less at `-O2`; master's benchmark linked to the new library gives the same. Putting what a
getter reads in 24 bytes of the descriptor changed nothing with LTO, and made `scan` at `-O2` take 20 or 30 ns from
one run to the next: not kept. `csv` varies by 2% from a run to the next.

A first run of all the cases in one process made `rows` 21 to 30% slower after: the message that the process kept for
the cases of kdb moved glibc's threshold of mmap, and the records of `rows` took page faults (14,000 more). The
benchmark builds the message only for the cases of kdb, and an A/B runs a case per process. Load 1.2 to 3.0 (24
threads, 3 used). Raw: `2026-12-29-table-kdb-ryzen-ai-9-hx-pro-370-linux.txt`.

### DuckDB publisher

`duckdb_publisher_benchmark` writes trades of 12 columns (the symbol's name, ids, prices, a bool, a text, a time, a
duration, 4 ints) through a [DuckDbPublisher](engine/duckdb.md#duckdbpublisher) node into the engine's DuckDB, in
memory. `batch N`: N trades wait in the node's ring, then the time until the node has committed them (`append`);
`latest N`: the same into a table of mode `latest`, N symbols; `latency`: a trade alone, the node's thread asleep
before it. µs per batch, the median of 3 turns of 3 rounds:

| | `-O2` | `-O3 -flto` | µs per row, `-O2` |
|---|---:|---:|---:|
| `batch 1` | 797 | 783 | 797 |
| `batch 16` | 793 | 747 | 50 |
| `batch 256` | 970 | 836 | 3.8 |
| `batch 4096` | 2727 | 2395 | 0.67 |
| `latest 16` | 3390 | 3068 | 212 |
| `latest 256` | 3921 | 3762 | 15 |
| `latest 4096` | 6479 | 6514 | 1.6 |
| `latency`: p50, p99 | 1029, 1744 | 1044, 1864 | |

Load 3.0 at the start, 10.4 at the end (another build): indicative. A commit costs DuckDB 0.8 ms whatever its size:
each flush of an appender runs an `INSERT` statement, parsed, bound, planned and optimized again. One of `latest` costs
3 ms: its `INSERT ... ON CONFLICT DO UPDATE` is planned again (half of a sample), and running it costs more than its
rows (pipelines, the allocators of an index). A row adds 0.6 µs to a batch of `append`, 1.5 µs to one of `latest`. So
the node commits what waits in its ring at once, and a busy stream makes larger batches: about 1250 commits per second.

`duckdb_append_probe` (DuckDB alone) tried an `INSERT` prepared once over a table function of the C API that gives the
batch. DuckDB binds it again at each execution: it saves a quarter of `append` (800 to 580 µs for a row), nothing of
`latest`. The appender stays. Load 8.9, then 3.7: indicative. Raw: `2026-12-27-duckdb-publisher-i9-9980HK-macos.txt`.

A roll of [files](engine/duckdb.md#files) stops the node's thread while DuckDB writes the file: `copy F` writes 102,400
trades into a file by `COPY` (a duration into Parquet as its nanoseconds, as the node does), then empties the table.
The median of 3 turns of 3 rounds:

| | `-O2`, ns per row | ms per file | `-O3 -flto`, ns per row | ms per file |
|---|---:|---:|---:|---:|
| `copy parquet` | 434 | 44.5 | 427 | 43.7 |
| `copy csv` | 694 | 71.0 | 747 | 76.5 |
| `copy json` | 852 | 87.3 | 810 | 82.9 |

Load 2.8 at the start and 2.7 at the end, after another build (the 5-minute average 9.4): indicative. A roll costs the
node 0.6 to 1.3 times what writing its rows did (0.67 µs a row in batches of 4096), and messages gather in the ring
meanwhile: 4,400 at 100,000 a second while a Parquet file of 100,000 rows is written. Raw: `2026-12-28-duckdb-files-i9-9980HK-macos.txt`.

## kdb+ IPC

`kdb_ipc_benchmark` writes a batch of trades of 4 columns (time, sym, price, size) as tick.q's `.u.upd[`trade;
columns]` with the [kdb+ IPC](engine/kdb.md), then reads it: `check` is `readMessage()` alone, `read` adds every value
of the columns. ns per row, the median of 5 turns of 25 rounds; before is the first version of the code:

| | `-O2` before | after | `-O3 -flto` before | after |
|---|---:|---:|---:|---:|
| write, 1 row | 183 | 39 | 173 | 33 |
| write, 4096 rows | 16.3 | 6.3 | 17.0 | 6.3 |
| check, 1 row | | 68 | | 63 |
| check, 4096 rows | | 1.26 | | 1.21 |
| read, 1 row | 220 | 154 | 149 | 118 |
| read, 4096 rows | 18.7 | 8.9 | 17.4 | 7.4 |

Three changes made the after, each measured alone. The end of a symbol vector is found in one pass, 8 bytes at a time
(the zero bytes of a word, `popcount`): a `memchr` for each symbol, three times (the check, the walk to the next column,
`symbols()`), cost half of a read. The `Writer` writes at a cursor into its string, which grows ahead of it: a call of
`std::string` for each part cost about 5 ns, 25 calls for a message of one row; now a small write is a copy. The errors
of the reader built their texts where they are checked, so that its checks were calls, not inlined; in cold functions
they are a compare and a jump. What a message of one row has left is a call of the reader for each object, 7 here,
twice: the check, then the iterators.

q's compression of the batch of 4096 rows (118,336 bytes to 50,331, 43%) takes 42 to 54 ns a row, about 600 MB/s, and
its expansion 49 to 58 ns, in all 8 binaries, which run the same code there: differences below 25% are noise in this
run. It is faster than a link of 1 Gb/s and slower than one of 10, so compression is for slow links. Load 2.98
(5-minute average) at the start, 2.96 at the end. Raw: `2026-12-28-kdb-ipc-i9-9980HK-macos.txt`.

### KdbPublisher

`kdb_publisher_benchmark` sends trades of 12 columns (the symbol's name, ids, prices, a bool, a text, a time, a
duration, 4 ints) through a [KdbPublisher](engine/kdb.md#rings-buffers-and-connections) node to a fake q on threads of
the process, over loopback. `batch N`: N trades wait in the node's ring, then the time until the node has written them
whole to the socket; `send N`: the same with a `sendThread`; `compressed N`: with `compress: true`; `latency`: a trade
alone, the node's libuv thread asleep before it, until written (`busy`: on a busy thread; `send`: with a
`sendThread`; `q`: until the fake q has read it whole). Three versions: before, the first design (the node's own
queue, the rows copied, then a Table, then q's bytes column by column); cells, buffers of q's bytes filled from a ring
node, every value through `RecordSchema::cell()`; after, the values at a fixed offset of the message written directly.
ns per row, the median of 5 turns of 5 rounds:

| | `-O2` before | cells | after | `-O3 -flto` before | cells | after |
|---|---:|---:|---:|---:|---:|---:|
| `batch 1`, µs | 6.95 | 7.28 | 7.04 | 7.05 | 7.30 | 7.09 |
| `batch 16` | 649 | 698 | 500 | 587 | 689 | 524 |
| `batch 256` | 184 | 205 | 93 | 170 | 208 | 103 |
| `batch 4096` | 160 | 187 | 72 | 150 | 181 | 79 |
| `send 256` | | 227 | 115 | | 230 | 121 |
| `send 4096` | | 183 | 72 | | 190 | 81 |
| `compressed 256` | 307 | 335 | 216 | 276 | 314 | 211 |
| `compressed 4096` | 280 | 310 | 195 | 255 | 299 | 190 |
| a publish in a batch of 4096, ns | 37 | 39 | 35 | 34 | 36 | 33 |
| `latency`: p50, p99, µs | 11.3, 76 | 11.7, 76 | 11.2, 70 | 11.9, 77 | 12.3, 80 | 11.1, 71 |
| `latency busy` | 5.1, 29 | 5.6, 29 | 5.2, 28 | 5.0, 28 | 5.3, 29 | 4.9, 28 |
| `latency send` | | 16.7, 80 | 16.5, 76 | | 16.2, 74 | 16.1, 77 |
| `latency q` | 21.8, 113 | 23.7, 113 | 23.8, 118 | 25.8, 123 | 22.5, 117 | 23.2, 117 |

The cells cost 20 to 40 ns a row more than before. A profile (`sample`) showed half of a row in `cell()`: a call
per value, which builds a `Cell` that `putItem()` then switches on again, and a call of libc++ for each text appended.
The first design converted column by column, the checks of a path once per column, which made up for its copies.
After: the plan gives each column whose value is at a fixed offset, of the column's own type (`j i f e b p n`, a
text into `C` or `s`), an op that writes it with a load and a store; the others still go through `cell()`. The
vectors of symbols and strings count their own bytes, so that a text is a `memcpy`. A row then costs 72 ns in batches
of 4096, half of before; the latency doesn't change: the wakeup of the node's thread (`busy`: 6 µs less) and the
loopback make it.

A publish costs the publisher 35 ns in a batch: a copy into the ring, whatever the node does after. Alone it costs 0.8
µs (`batch 1`): it wakes the node's libuv thread, which the next publishes of a batch share; a busy thread needs none. A
`sendThread` costs a wakeup more per message: 5 µs alone, 20 ns a row in batches of 256, nothing seen in batches of
4096. Compression adds about 120 ns a row of 80 bytes, 1.5 ns a byte, q's algorithm. Load 2.21 at the start (5-minute
average 2.96), then other work reached 29: indicative. Two other runs gave the same order, one of them about idle (load
2.4 to 4.0, the trades then built in the timed loop, which only changed the publish): 151, 177 and 74 ns a row in
batches of 4096 at `-O2`. Raw: `2026-12-28-kdb-publisher-i9-9980HK-macos.txt`.

`mode: latest` ([kdb](engine/kdb.md#modes-append-and-latest)) adds two cases: `latest 4096`, trades of 4096 symbols,
a copy of each message, then a row each from the copies, q's `upsert`; `latest 4096/64`, the trades of 64 symbols in
turn, a copy each and 64 rows a batch, ns per trade. Before: the node without `mode`; after: with it (a buffer opened
by a function of its own, the mode checked in the flush). ns per row, the median of 5 turns of 5 rounds:

| | `-O2` before | after | `-O3 -flto` before | after |
|---|---:|---:|---:|---:|
| `batch 256` | 92.6 | 91.2 | 101.6 | 103.1 |
| `batch 4096` | 71.9 | 69.4 | 77.9 | 80.7 |
| `send 4096` | 72.2 | 69.7 | 80.7 | 80.3 |
| `compressed 4096` | 190 | 194 | 183 | 188 |
| `latency`: p50, µs | 10.2 | 10.7 | 10.2 | 10.3 |
| `latest 4096` | | 80.0 | | 89.5 |
| `latest 4096/64`, per trade | | 14.3 | | 15.0 |

`append` doesn't change: the differences are those of two runs of one binary. A row of `latest` costs 10 ns more than
one of `append` in batches of 4096, the copy of the message; a trade of a symbol that changes again in its batch costs
14 ns, the copy, and sends no row. Load 2.02 at the start (5-minute average 2.96), 5.18 at the end, the benchmark's
busy thread among it: indicative. Raw: `2026-12-29-kdb-latest-i9-9980HK-macos.txt`.

### KdbSubscriber

`kdb_subscriber_benchmark` sends trades of 12 columns (the symbol's name, ids, prices, a bool, a text, a time, a
duration, 4 ints) as tick.q's updates, `(`upd; `trade; table)`, from a thread of the process to a
[KdbSubscriber](engine/kdb.md#subscriber) node over loopback, after a fake tickerplant answered its `.u.sub`.
`batch N`: an update of N trades of one symbol written to the socket, then the time until the subscribers got them
all; `symbols N`: the trades of 64 symbols in turn; `compressed N`: the update compressed as q does; `loopback N`: the
same bytes to a thread that spins on `recv()`, without the node; `latency`: a trade alone, from its write to the
subscriber's call, the node's libuv thread asleep before it (`busy`: on a busy thread; `loopback`: to the spinning
thread). Before: the first version; after: the strings of a list walked without a call of the reader for each. ns per
row, the median of 5 turns of 5 rounds:

| | `-O2` before | after | `-O3 -flto` before | after |
|---|---:|---:|---:|---:|
| `batch 1`, µs | 15.6 | 15.6 | 15.4 | 15.3 |
| `batch 16` | 1077 | 1060 | 1061 | 1045 |
| `batch 256` | 155 | 125 | 165 | 136 |
| `batch 4096` | 94 | 74 | 103 | 73 |
| `symbols 4096` | 131 | 101 | 139 | 108 |
| `compressed 4096` | 185 | 152 | 171 | 178 |
| `loopback 4096` | 13.6 | 13.2 | 15.9 | 14.8 |
| `latency`: p50, p99, µs | 16.5, 99 | 16.1, 100 | 17.1, 103 | 16.5, 99 |
| `latency busy` | 11.3, 86 | 11.2, 86 | 11.5, 91 | 11.2, 84 |
| `loopback` | 9.8, 82 | 10.4, 81 | 10.7, 83 | 10.0, 77 |

A profile (`sample`) of the node's thread in batches of 4096, before: the decoders of the columns took 25% of it, the
dispatcher's route and the subscribers 14%, `recv()` 22%, and the walks of the message 29%: `readMessage()`'s check
(10%), then the column of texts walked twice more, a call of the reader for each text, by the iterator of the table's
columns and by the check that a general list holds only texts. After: the reader's walk of a list skips a char vector
inline (its count and end checked), and the subscriber's check is a loop over the bytes of the checked message. A row
costs 20 to 30 ns less; the IPC's benchmark, without a column of texts, doesn't change.

A row of 12 columns then costs 74 ns in batches of 4096, of which TCP over loopback takes 13: about 5 ns a value.
A lookup of the symbol's name for each row adds 27 to 35 (`symbols`; the rows of one symbol find it in a cache), q's
expansion 80 to 105 (only 24 updates a round: noisy). A trade alone takes 16 µs from its write to the subscriber, of
which loopback takes 10: the node adds 1 µs on a busy thread, 6 µs when its thread sleeps, the wakeup. The p99 are
loopback's. Load 1.96 at the start (5-minute average 2.98), 3.91 at the end, most of it the benchmark's spinning
threads; four earlier runs of the before, at loads up to 7, gave 99 to 115 ns in batches of 4096 at `-O2`. Raw:
`2026-12-28-kdb-subscriber-i9-9980HK-macos.txt`.

With [unknownSymbols](engine/kdb.md#subscriber) (`add`, the default, measured): a lookup that the cache doesn't answer
takes one more branch, and the counting of the rows not published moved out of line. Medians of 15 turns of 5 rounds,
ns per row, before and after in turns, then again with after first, at a 1-minute load of 3.5 to 3.9 (5-minute 7 to 8):
indicative.

| | `-O2` before | after | `-O3 -flto` before | after |
|---|---:|---:|---:|---:|
| `batch 4096` | 81.5, 82.3 | 74.1, 77.8 | 75.5, 84.1 | 67.7, 73.5 |
| `symbols 4096` | 117.3, 123.2 | 108.8, 119.6 | 112.9, 122.7 | 104.3, 111.2 |
| `compressed 4096` | 169.3, 167.3 | 155.5, 172.0 | 166.0, 186.8 | 159.9, 164.6 |
| `loopback 4096` | 17.7, 17.0 | 17.1, 15.8 | 18.1, 18.2 | 15.4, 17.0 |

No slower. After is faster in most cases and in both orders, `loopback` too, which doesn't run the node: the place of
the code in the binary, or the noise of a busy machine, not the change. Raw:
`2026-12-29-kdb-unknown-symbols-i9-9980HK-macos.txt`.

## PostgreSQL

### PgSubscriber

`pg_decode_benchmark` reads a row of a table of trades, the 15 columns that [PgPublisher](engine/postgresql.md#tables)
creates for its record (`text`, two `numeric(20,0)`, `bigint`, `double precision`, `real`, `smallint`, `boolean`,
`timestamptz`, `interval`, four `integer`), into the record as [PgSubscriber](engine/postgresql.md#binary-values) does:
from the text of its values, as before, and from their binary values. `decode` is `pg::decode()` of the pgoutput
message of the insert, `values` every value into its field, `row` both. ns per row, the median of 5 turns of 25
rounds:

| | `-O2` text | binary | `-O3 -flto` text | binary |
|---|---:|---:|---:|---:|
| decode | 79 | 78 | 80 | 80 |
| values | 1011 | 146 | 1001 | 157 |
| row | 1093 | 226 | 1077 | 241 |

A row costs 4.5 to 5 times less. Value by value (`-O2`): the binary ones cost 6 to 12 ns, a `numeric` of 20 digits 17
(the integer of its digits, without a text). From their text: a `double` or a `real` 340 ns, two thirds of the row for
the two: `parseFloat()` reads them with a rapidjson `Document`, which allocates; an `interval` 41, a time 32, an integer
20 to 24, a `numeric` 16 to 39. The binary readers check the size of each value and give the same fields and errors as
the text (`PgWire.BinaryValues`, `PgSubscriber.BinaryAsText`).

End to end, with PostgreSQL 14.18 on the same machine (`fsync=off`): a table of 100,000 such rows, its snapshot until
a node on the subscriber's thread has them all, then 100,000 rows inserted in one transaction, timed from the end of
the `INSERT`. Rows per second, the median of 2 turns of 5 rounds:

| | `-O2` text | binary | `-O3 -flto` text | binary |
|---|---:|---:|---:|---:|
| snapshot | 384k | 578k | 387k | 588k |
| changes | 139k | 155k | 140k | 153k |

The snapshot reads 1.5 times more rows a second: a row costs the node 0.87 µs less (the micro benchmark), the server
doesn't write their texts, and fewer bytes come. The changes gain 10 to 11%: a row costs 7 µs there, most of it before
the node (the server decodes its WAL, then pgoutput writes each row), and the node saves the same 0.87 µs. The 1-minute
load was 2.3 to 2.8 before each turn (the 5-minute average 4.1 to 6.6, after builds of another project); the server part
then stopped after 2 turns, the machine busy again. A first run, partly on a busy machine, gave the same in its idle
turns: 1,091 to 1,190 and 230 to 242 ns a row, 329k to 365k and 511k to 572k rows a second in the snapshot, 127k to 140k
and 144k to 146k in the changes.
Raw: `2026-12-29-pg-binary-i9-9980HK-macos.txt`.

## Clock and latency histograms

`latency_benchmark`, median of 5 runs of 10 million, 3 rounds, load 2.3-2.7 ([latency](util.md#latency)):

| Operation | ns, `-O2` | ns, `-O3 -flto` |
|---|---:|---:|
| `cpuTicks()` (rdtsc) | 5.7-6.3 | 5.8-5.9 |
| `mach_absolute_time()` | 14-15 | 14 |
| `steady_clock::now()` | 35-37 | 35-45 |
| `record()` | 3.6-3.9 | 3.2-4.0 |
| `record()`, while another thread collects every 1 ms | 3.3-4.3 | 3.2-3.7 |
| `recordNanos()` | 2.6 | 2.5-3.0 |
| `recordSince(cpuTicks())`, two reads of the clock and a record | 11.7-12.7 | 11.6-11.8 |
| `LockedReporter::record()` | 7.2-8.0 | 7.3-7.6 |
| `LockedReporter::record()`, while another thread collects every 1 ms | 7.5-8.3, 2.2% skipped | 7.2-7.4, 1.9% skipped |
| `LockedReporter::recordSince(cpuTicks())` | 17.9-19.6 | 18.5-19.1 |

`LockedReporter` is the design not chosen: one histogram under a `SpinMutex`. Raw:
`2026-12-22-latency-designs-i9-9980HK-macos.txt`, and `2026-12-22-latency-i9-9980HK-macos.txt`.

## Network nodes

`net_benchmark`: a publisher to a subscriber on loopback, one message of 32 bytes at a time, from before `publish()` to
its handler, then as fast as possible. A busy machine: indicative. `-O3 -flto` changes neither the order nor much the
numbers (`2026-12-22-net-o3-lto-i9-9980HK-macos.txt`).

### TCP and TLS

3 rounds of 100000 ([TLS](engine/network.md#tls)):

| I/O threads | p50 plain | p50 TLS | p99 plain | p99 TLS | throughput plain | throughput TLS |
|---|---|---|---|---|---|---|
| busy | 7.2-7.6 µs | 12.0-12.3 µs | 56-64 µs | 72-87 µs | 13-14 M msg/s | 9.5-10.5 M msg/s |
| libuv | 18.2-18.3 µs | 19.6-20.4 µs | 62-70 µs | 75-78 µs | 13.4-14.2 M msg/s | 9.3-11 M msg/s |

Of the 4.7 µs that TLS adds with busy threads, 1.5 µs are the publisher's (`send`: the encryption and the write), and
the rest is the subscriber's read and decryption. Reading ahead (one `read()` per record instead of two) changes
nothing measurable. Raw: `2026-12-22-net-tls-i9-9980HK-macos.txt`.

### UDP and QUIC

Rounds 2 and 3 of 100000, at `-O2` and `-O3 -flto` ([QUIC](engine/network.md#quic)):

| I/O threads | p50 UDP | p50 QUIC | p99 UDP | p99 QUIC | throughput UDP | throughput QUIC |
|---|---|---|---|---|---|---|
| busy | 9.0-9.7 µs | 14.6-16.3 µs | 30-43 µs | 60-66 µs | 4.6-4.9 M msg/s | 2.0-2.2 M msg/s |
| libuv | 18.7-20.6 µs | 30.1-32.4 µs | 36-59 µs | 82-85 µs | 4.5-4.8 M msg/s | 1.7-2.2 M msg/s |

A profile (macOS `sample`) showed both I/O threads in system calls rather than in the encryption: the acknowledgements
the subscriber wrote and the publisher read. Acknowledging each datagram, as ngtcp2 does on loopback (its delay is an
eighth of the round trip), gave 21.5-25.5 µs and 40-52 µs, and lost 69-100% of a burst: the publisher's thread was busy
reading the acknowledgements while its window filled. Raw: `2026-12-22-net-quic-i9-9980HK-macos.txt`.

Since `run_nowait()` skips libuv's empty poll on macOS ([between threads](#between-threads)), QUIC with libuv threads
takes 21.8-22.2 µs at p50 instead of 28.7-30.0 µs: its threads work in many rounds (acknowledgements, timers), and each
ended with the 15 µs poll. TCP, UDP and the busy threads didn't change; TLS with libuv threads gave 22.9-23.4 against
19.2-22.4 µs, within the spread of its rounds. Three rounds of each build in turns, at a load of 3:
`2026-12-24-loop-nowait-i9-9980HK-macos.txt`.

### System calls and batches

UDP on loopback, Linux in Docker, medians of 6 rounds, a busy machine: indicative
([system calls](engine/network.md#system-calls-and-buffers)):

| I/O threads | one call per datagram | `sendmmsg` + `recvmmsg` | p50 latency, both |
|---|---|---|---|
| busy | 91 ns/msg | 84 ns/msg | 10.8 µs |
| libuv | 100 ns/msg | 95 ns/msg | 131 µs (the VM's wakeups; 19 µs on macOS) |

Batches change the throughput only: a message alone takes one call either way. `sendmmsg` alone is as fast, but the
subscriber then falls behind and loses up to 11% of the messages of a burst: `recvmmsg` keeps up with it. Raw:
`2026-12-22-net-udp-batches-i9-9980HK.txt`.

### Many TCP subscribers

`fanout_benchmark` ([many TCP subscribers](engine/network.md#many-tcp-subscribers)): each subscriber adds about 4.8 µs
(TCP) or 7 µs (TLS) to the latency of the last one: p50 18 µs with 1 subscriber, 90 µs with 16 (TLS: 22 and 130 µs).
The encoding is 9 to 20 ns of these microseconds, so one encoding shared by the subscribers would save 0.2% of the
latency, and at most 8 to 25% of the throughput with 16 subscribers. Raw: `2026-12-22-tcp-fanout-i9-9980HK-macos.txt`.

### Announcements of symbols

`announce_benchmark`, 100k main symbols ([symbols](engine/network.md#symbols)): an announcement is 11.2 MB, about
3.5 ms of encoding for the publisher and 1.5 ms of reading for the subscriber, 12 ms when it looked up every symbol
(1k symbols: 56 to 14 µs, 10k: 597 to 136 µs). `announce_latency_benchmark`: during an announcement of 100k symbols,
the live messages waited up to 31 to 35 ms once a second; in slices of 64 KiB, up to 0.5 ms (p99 0.22 ms). Raw:
`2026-12-22-announce-i9-9980HK-macos.txt`, `2026-12-22-announce-slices-i9-9980HK-macos.txt`.

A symbol sent again once its table [filled](engine/symbols.md#filling-the-levels) more of it: the check per message
became a byte load and a compare with 1 instead of a compare with 0, the rest of `encode()` is the same.
`net_benchmark` and the sync sample's shm mirror, 3 rounds of each build in turns at a load of 9-15, differ less than
their rounds do (TCP busy p50 8.9-14.0 µs before, 10.9-13.9 after; shm 383-639 ns both). Raw:
`2026-12-24-symbol-fill-net-i9-9980HK-macos.txt`.

An announcement copies each symbol with the size its table filled: at `-O3 -flto` it takes 3-4% longer, about 0.9 ns
per symbol (100k symbols: 2537 and 2607 µs against 2461 and 2516 µs, two runs of 5 turns at a load of 4-5), at `-O2`
less than the spread of the turns; the subscriber's reading doesn't change. Copying a symbol filled whole with the
size of its struct, so that the inlined copy clears only the padding, didn't help (2694 µs). Raw:
`2026-12-24-symbol-fill-announce-i9-9980HK-macos.txt`.

The levels of the symbol type in the Hello ([between processes](engine/symbols.md#between-processes)) add 16 bytes per
level, and up to 7 of padding, to each announcement; a symbol the subscriber knows costs what it did (100k symbols at
`-O3 -flto`: 1545 µs of reading, 1534 µs before the filled sizes; run 1 of the same raw file).

### Snapshots

`snapshot_benchmark`, 100k symbols, 17.6 MB of latest values
([conflation and recovery](engine/network.md#conflation-and-recovery)): sent at once, the snapshot stopped the I/O
thread for 11 ms; in parts of 64 KiB, about 20 µs per part (p99 50-150 µs). Raw:
`2026-12-22-snapshot-i9-9980HK-macos.txt`.

### Encoding of frames

`fanout_benchmark` and `net_benchmark` (TCP), with `appendFrame()` writing each byte of a frame once
(`resize_and_overwrite`) against `resize()` (zeros, then the bytes): at `-O2` the same, encoding in 12-18 ns; at
`-O3 -flto` 7-11 ns against 9-20 ns, and 35-36 against 41-49 ns per message through TCP with libuv I/O threads. Load
5-7: indicative. Raw: `2026-12-22-wire-no-zero-fill-i9-9980HK-macos.txt`.

### Symbol ID fields

`net_encode_benchmark` ([symbol ID fields](engine/network.md#symbol-id-fields)): the code of a TcpPublisher and of a
UdpSubscriber without their sockets, on one thread: `encode()` of 1000 messages of 32 bytes into the publisher's
stream, then `handle()` of these frames by the subscriber, the median of 25 rounds. Medians of 7 turns of each build,
at a load of 2.7, in ns per message:

| | before, `-O2` | after, `-O2` | before, `-O3 -flto` | after, `-O3 -flto` |
|---|---|---|---|---|
| encode, no symbol ID field | 17.9 | 18.4 | 15.0 | 15.9 |
| read, no symbol ID field | 26.5 | 26.5 | 21.2 | 26.8 |
| encode, 3 fields | 17.9 | 37.9 | 15.0 | 30.6 |
| read, 3 fields | 26.7 | 57.3 | 21.2 | 50.1 |

Before, the fields went as they were: the subscriber saw the publisher's IDs. With 3 fields, the publisher checks for
each one whether its symbol was sent; the subscriber copies the message and looks up each ID. Of its 596 instructions
per message, about 200 are the generic loop over the fields and 55 the copy, which clears the struct before it copies
it: a flat list of the fields, and a clear of only what the copy doesn't write, would cut them.

Without fields, the subscriber runs per message the same 326 instructions as before at `-O2`, and 286 against 279 at
`-O3 -flto` (a register saved on the stack, a jump), counted with lldb, one instruction at a time. Two builds with the
same 286 instructions read in 22.7 and 26.8 ns: where the code lands decides between them, not its work. Fixed on the
way: the state the subscriber keeps per message name grew from 16 to 40 bytes, a multiplication per message (25.9 ns at
`-O3 -flto`); the code of the fields, inlined, took registers from the messages without them (now out of line); whether
a message needs converting is now decided once, at its Name frame.

An announcement of 100k symbols: the publisher's encoding takes 3204 µs against 3062 at `-O2` (within the spread of
the turns, 2827 to 3496), 2465 µs against 2644 at `-O3 -flto`: the table of the messages' symbols has its own copy of
`encodeSymbol()`, without the branches of the other tables, which cost 8% (2841 µs). The subscriber reads it in 1536
µs against 1609, and 1415 against 1637.

`net_benchmark` with busy I/O threads, 5 turns at a load of 1-4.5, differs less than its turns: TCP p50 8.7 µs against
8.8 at `-O2`, 8.5 against 8.8 at `-O3 -flto`, the same throughput for TCP, TLS, UDP and QUIC. Raw:
`2026-12-24-symbolref-net-i9-9980HK-macos.txt`.

A `SymbolIdOf` that holds the ID itself, not the ID + 1, does the same work: per message with 3 fields the publisher
runs 459 instructions against 468 and the subscriber the same 679, without fields the same 222 and 326, at `-O2`. In
7 turns (load 1.9), the read with fields took 51.6 ns against 44.1 at `-O2` and 50.9 against 50.8 at `-O3 -flto`;
the encoding without fields, whose code didn't change, moved by 3 ns too: the layout, not the work. Raw:
`2026-12-25-symbolref-id-i9-9980HK-macos.txt`.

A message of an older version goes to a function of its own, which translates only the fields that its version has
([network](engine/network.md#symbol-id-fields)): per message with 3 fields of the same version, the subscriber runs 675
instructions against 679 at `-O2` (no check for `upgrade()` after the copy), 597 against 596 at `-O3 -flto`. Checking
in the same loop, for every version, which fields the publisher's has cost 19 more (spills, and a test per field). In
21 turns at a load of 1.9, the read with fields took 45.3 ns against 42.7 at `-O2` and 39.7 against 42.2 at `-O3
-flto`, the read without them, whose code didn't change, 22.1 against 21.1 and 18.1 against 20.7. Raw:
`2026-12-25-symbolref-older-i9-9980HK-macos.txt`.

With the same IDs (`net_encode_benchmark 25 same`: the subscriber's tables start empty, and the messages first name
the symbols in the order of their IDs), a message with 3 fields is published as it came: a comparison per field, no
copy, no lookup. Its read takes 36.2 ns against 57.4 at `-O2`, 36.3 against 49.9 at `-O3 -flto` (468 instructions
against 679, 399 against 596). With other IDs, the flat list of the fields costs less than the generic loop and
pays for the comparison that fails: 673 instructions against 679, 557 against 596; 56.3 ns against 57.4, 49.3
against 49.9. Without fields, the read runs one more instruction (a register move): 26.4 ns against 26.7 at `-O2`,
27.0 against 24.8 at `-O3 -flto`, where the encoding with fields, whose code didn't change, moved by +4 ns at `-O2`
and -2 ns at `-O3 -flto`: the layout. Medians of 15 turns at a load of 2.0 to 2.4, raw:
`2026-12-27-same-ids-i9-9980HK-macos.txt`.

### Symbol ID fields in shared memory

`shm_subscriber_benchmark` ([symbol ID fields](engine/shm.md#subscribing-from-another-instance)): another instance
publishes 1024 messages of 32 bytes into its ring, then the code of a ShmSubscriber reads them, on one thread (its
`step()` until the ring is empty), the median of 25 rounds. The same messages as `net_encode_benchmark`. Medians of 7
turns of each build, at a load of 2.8 (indicative), in ns per message:

| | before, `-O2` | after, `-O2` | before, `-O3 -flto` | after, `-O3 -flto` |
|---|---|---|---|---|
| no symbol ID field | 18.0 | 16.4 | 15.7 | 16.9 |
| 3 fields | 18.0 | 46.1 | 15.5 | 42.7 |

Before, the fields were copied as they were. Without fields, the node runs per message 216 instructions against 236
at `-O2` (the fast path of the symbol's ID is now inlined), and 196 against 198 at `-O3 -flto`, counted with lldb: the
turns of each build differ by 3 ns between two modes, more than the builds. With 3 fields, 526 instructions against
198: the conversion of the network subscriber (a copy of the message, the generic loop over its fields, a lookup per
field), out of line. Raw: `2026-12-25-symbolref-shm-i9-9980HK-macos.txt`.

With the ID itself in a `SymbolIdOf` (no ID + 1): 577 instructions against 578 per message with 3 fields, the same 216
without, at `-O2`; 35.5 ns against 46.6 at `-O2` and 41.5 against 40.6 at `-O3 -flto`, within the spread of the
turns. Raw: `2026-12-25-symbolref-id-i9-9980HK-macos.txt`.

A message of an older version goes to a function of its own, as over the network: per message with 3 fields of the
same version, 579 instructions against 577 at `-O2` (the check of the version), 535 against 531 at `-O3 -flto`. The
same loop for every version cost 13 to 25 more (spills, a test per field), and a local array of the element sizes a
stack protector. In 21 turns at a load of 1.9, both builds go between two modes, in the same turns: 32-36 or 40-44
ns with fields, 12-13 or 15-16 without. With fields, 37.7 ns against 37.5 at `-O2`; at `-O3 -flto` 39.5 against 33.0,
with 11 turns in the slow mode against 8: per mode, 32.8 against 32.4 and 40.6 against 41.1. Raw:
`2026-12-25-symbolref-older-i9-9980HK-macos.txt`.

With the same IDs (`shm_subscriber_benchmark 25 same`, the subscriber's tables empty at the start), a message with 3
fields is published as it came: 26.4 ns against 42.8 at `-O3 -flto`, 25.6 against 39.0 at `-O2` (312 instructions
against 531, 357 against 577, counted from one `Dispatcher::route()` to the next). With other IDs, 499 instructions
against 531 and 573 against 577: 42.4 ns against 42.8 at `-O3 -flto`; at `-O2` both builds move by 10 ns between two
modes of the turns. Without fields, the same instructions. Medians of 15 turns at a load of 2.0 to 2.4, raw:
`2026-12-27-same-ids-i9-9980HK-macos.txt`.

### Unknown symbols

`net_encode_benchmark` and `shm_subscriber_benchmark` as above, after the subscribers learned
[unknownSymbols](engine/network.md#unknown-symbols). Every mode runs the same check, so the default (`add`) is measured.
Medians of 21 turns of each build at a load of 1.2 to 2.4, in ns per message, and the instructions per message (lldb):

| | before, `-O2` | after, `-O2` | before, `-O3 -flto` | after, `-O3 -flto` |
|---|---|---|---|---|
| network read, no symbol ID field | 21.9 (327) | 21.8 (331) | 19.7 (286) | 20.3 (286) |
| network read, 3 fields | 42.3 (621) | 41.6 (636) | 35.6 (534) | 36.1 (543) |
| network read, 3 fields, the same IDs | 31.4 (470) | 31.1 (476) | 25.4 (405) | 28.5 (407) |
| shared memory, no field | 13.7 (222) | 12.8 (222) | 12.6 (196) | 11.5 (198) |
| shared memory, 3 fields | 32.1 (521) | 29.6 (504) | 27.5 (474) | 30.1 (471) |
| shared memory, 3 fields, the same IDs | 22.4 (360) | 21.2 (354) | 20.0 (317) | 19.3 (317) |

A symbol that its table doesn't have gets its own value in the subscriber's map, next to `UndefinedSymbol`. The
message's symbol is checked with one comparison, as before (`cmp $-2; jb` instead of `cmp $-1; jne`). A symbol ID field
tests that value too. At `-O2` the network subscriber spills a register and takes one more jump per message: 331
instructions against 327, and 15 more with 3 fields. At `-O3 -flto` it runs the same 286 without fields.

At `-O3 -flto`, two reads were slower in both runs:

- The network read with the same IDs took 3 ns more (25.7 to 29.0 in the first run), with 2 more instructions.
- The shared memory read with other IDs took 2.6 ns more, with 3 fewer instructions.

The encoding, whose code didn't change, moved by -2 ns. Fewer of the jumps they run cross or end on a 32-byte boundary
(the JCC erratum): 14 against 16, and 5 against 6. So it is the layout, not the work. Raw:
`2026-12-28-unknown-symbols-i9-9980HK-macos.txt`.

## Processes in sync

The [sync sample](../samples/sync/README.md): a feed publishes ticks to five processes, each a mirror over another
transport, from the feed's publish to the check of the mirror. Medians of 3 rounds of p50 / p99 in µs, the threads
that send and receive sleeping (libuv) or spinning (busy, 9 cores), load 7: indicative:

| Mirror | libuv, 100 ticks every ms | busy, 100 ticks every ms | libuv, 1 tick every ms | busy, 1 tick every ms |
|---|---|---|---|---|
| TCP | 69 / 158 | 32 / 70 | 43 / 128 | 27.5 / 60 |
| TLS | 82 / 192 | 50 / 106 | 66 / 164 | 38 / 77 |
| UDP | 74 / 186 | 38 / 90 | 54 / 150 | 27.5 / 57 |
| QUIC | 110 / 276 | 81 / 175 | 76 / 197 | 41 / 85 |
| shared memory | 583 / 1185 | 0.38 / 22 | 367 / 1182 | 2.2 / 17 |

Busy threads halve the latency, at the price of a core per thread, also when idle. A ShmSubscriber on a libuv thread
reads the ring every `interval` (1 ms): nothing in its process wakes it when the feed writes ([shm](engine/shm.md)); a
busy one sees a tick a few hundred nanoseconds after it was written. The latencies are larger than those of
[network nodes](#network-nodes), where one publisher sends to one subscriber: here each tick goes to five senders and
two shared memory nodes, and six processes share the 8 cores. Raw: `2026-12-22-sync-i9-9980HK-macos.txt`.

## Run them

On an idle machine (check `uptime` before and after), from the root of the repository, after
`ninja -C out/cmake` (the samples are built by default):

```bash
samples/benchmark.sh out/cmake 5 results.tsv          # HTTP; samples/benchmark_compare.sh OLD NEW compares two runs
out/cmake/handler_benchmark 15                        # rounds
out/cmake/dispatcher_benchmark 15                     # rounds
python3 samples/msg_publisher_codegen.py out/cmake    # MsgPublisher against Publisher: the same instructions
out/cmake/engine_benchmark 100000                     # messages; [PUBLISHER_CPU READER_CPU] pins them on Linux
out/cmake/lvc_benchmark 5 200                         # rounds, ms per case
out/cmake/lvc_cycle_benchmark 5 200                   # rounds, ms per case; then FILTER: raw or mid
out/cmake/lvc_engine_benchmark 5 200                  # rounds, ms per case; then FILTER, e.g. "local idle"
out/cmake/lvc_local_benchmark 5 200                   # rounds, ms per case
out/cmake/symbol_benchmark 5                          # rounds; then FILTER, e.g. main
out/cmake/latency_benchmark 5                         # rounds
out/cmake/net_benchmark out/cmake/test-certs 100000   # messages; then FILTER: the cases whose name has it
out/cmake/fanout_benchmark out/cmake/test-certs 20000 # messages; tls or tcp after them runs only those
out/cmake/announce_benchmark 50                       # rounds
out/cmake/announce_latency_benchmark 10               # seconds
out/cmake/snapshot_benchmark 50                       # rounds
out/cmake/net_encode_benchmark 25                     # rounds
out/cmake/shm_subscriber_benchmark 25                 # rounds
out/cmake/kdb_ipc_benchmark 25                        # rounds
out/cmake/kdb_publisher_benchmark 5                   # rounds; then FILTER, e.g. latency
out/cmake/kdb_subscriber_benchmark 5                  # rounds; then FILTER, e.g. latency
samples/sync/run.sh out/cmake 1000                    # ticks per symbol; SYNC_IO=busy for spinning threads
```

With DuckDB (on by default; here in `out/duckdb`):

```bash
out/duckdb/duckdb_publisher_benchmark 5               # rounds; then FILTER, e.g. latest or copy
out/duckdb/duckdb_append_probe                        # [THREADS] of DuckDB, 1
```

With PostgreSQL (`-DNNATIVE_POSTGRESQL=ON`; here in `out/cmake`), the end to end part on a server with
`wal_level=logical`:

```bash
out/cmake/pg_decode_benchmark 25                      # rounds
out/cmake/pg_decode_benchmark 5 "host=127.0.0.1 port=5432 user=nn dbname=postgres" 100000   # rounds, conninfo, rows
```

To compare two versions, build both, run them in turns for several rounds, and keep the bench code, the raw results
(with the load before and after) and what they say in `samples/benchmark_results/`. Then update the section here.
