# Benchmarks

The hot paths of nodenative, with their latest numbers in one place. Each section names the program that measures it
(in `samples/`, built with the samples), the doc that explains the design, and the raw results in
[samples/benchmark_results](../samples/benchmark_results):

- [HTTP](#http): a request to the server, every version, against node.js and Rust servers
- [Dispatcher](#dispatcher): one `publish()` to the subscribers on its thread
- [Between threads](#between-threads): a message to a node on another thread, through a Disruptor or a
  ConflatedDisruptor node
- [Last value cache](#last-value-cache): the latest value of a cell, written and read by several threads
- [Clock and latency histograms](#clock-and-latency-histograms): reading the time, recording a latency
- [Network nodes](#network-nodes): a message to another process over TCP, TLS, UDP and QUIC; many subscribers,
  announcements and snapshots of 100k symbols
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

A `publish()` on one thread is a call through the dispatcher: it loads the route of the message and calls a function
pointer for each subscriber ([messages](engine/messages.md#cost)). One subscriber:

| | Time | Allocations |
|---|---:|---:|
| `publish(symbol, msg)` | 5.4 ns | 0 |
| a v1 message to a v2 subscriber (copy) | 13.6 ns | 0 |
| a book with 10 levels to a v1 and a v2 subscriber | 91 ns | 0 |

The call of a subscriber, `handler_benchmark` (1, 4 and 16 subscribers, `-O2` and `-O3 -flto`): 1.2 to 2.1 ns with the
function pointer, 1.7 to 3.0 ns with `std::function`, which is also 3 times larger and may allocate
([why not std::function](engine/messages.md#why-not-stdfunction)). Raw: `2026-12-22-handler-i9-9980HK-macos.txt`.

## Between threads

`engine_benchmark`: a message of 32 bytes in a whole engine, from before `publish()` to the handler of a node, on the
same thread or on another thread through a Disruptor or a ConflatedDisruptor node. One message at a time for the
latency, as fast as possible for the throughput. Five rounds at a load of 3; the latencies include a read of the clock,
38-46 ns:

| | p50 | p99 | ns per message, as fast as possible |
|---|---:|---:|---:|
| same thread (a dispatcher) | 38-48 ns | 44-49 ns | 5.7-8.3 |
| Disruptor, reader thread busy | 106-127 ns | 209-276 ns | 36-55 |
| ConflatedDisruptor, reader thread busy | 241-270 ns | 278-347 ns | 89-115 (93-95% handled) |
| Disruptor, reader thread libuv | 13 µs | 37-50 µs | 24-33 |
| ConflatedDisruptor, reader thread libuv | 13-14 µs | 35-49 µs | |

- Across cores the message crosses in cache lines: about 100 ns. With one publisher and one subscriber, the Disruptor
  uses its ring of slots, whose reader finds the sequence in the line of the frame: 112-140 ns at p50 against 155-247 ns
  with an `SpscRing` (`-DNNATIVE_DISRUPTOR_SPSC=ON`), at `-O2` and `-O3 -flto` ([Disruptor](util.md#disruptor)).
- A libuv thread sleeps when it has nothing to do, and the publisher wakes it up: 13 µs, the wakeup through the kernel,
  not the ring. A busy thread spins on a core of its own ([threads](engine/threads.md#threads)).

More in [engine](engine/README.md#latency). Raw: `2026-12-23-disruptor-slots-1to1-i9-9980HK-macos.txt`.

## Last value cache

`lvc_benchmark`: a read of a cell, while a publisher writes the same cell all the time (medians, `-O2` and `-O3 -flto`,
load 4-6: indicative). A cell nobody writes reads in 4-5 ns (32 bytes) to 11-12 ns (256 bytes); a publish takes 5-8 ns
to 13-17 ns.

| Value | 1 copy | 2 copies (default) | 4 copies |
|---|---|---|---|
| 32 bytes | 46-52 ns | 33-46 ns | 29-40 ns |
| 64 bytes | 1.2-4.1 µs | 117-130 ns | 36-47 ns |
| 256 bytes | 8.5-19 µs | 267-282 ns | 75 ns |

A read retries when the publisher comes around to its copy: give a cell that is written every few tens of nanoseconds 4
copies ([LastValueCache](util.md#lastvaluecache)). Raw: `2026-12-22-lvc-copies-i9-9980HK-macos.txt`.

## Clock and latency histograms

`latency_benchmark`, medians of 5 runs of 10 million, 3 rounds, load 2.3-2.7:

| Operation | ns, `-O2` | ns, `-O3 -flto` |
|---|---:|---:|
| `cpuTicks()` (rdtsc) | 5.7-6.3 | 5.8-5.9 |
| `steady_clock::now()` | 35-37 | 35-45 |
| `LatencyReporter::record()` | 3.6-3.9 | 3.2-4.0 |
| `recordSince(cpuTicks())`, two reads of the clock and a record | 11.7-12.7 | 11.6-11.8 |
| `LockedReporter::record()`, the design not chosen | 7.2-8.0 | 7.3-7.6 |

([Latency](util.md#latency)). Raw: `2026-12-22-latency-designs-i9-9980HK-macos.txt`, and
`2026-12-22-latency-i9-9980HK-macos.txt`.

## Network nodes

`net_benchmark`: a publisher to a subscriber on loopback, one message of 32 bytes at a time, from before `publish()` to
its handler, then as fast as possible. 3 rounds of 100000, a busy machine: indicative. TCP and TLS come from one run,
UDP and QUIC from another:

| I/O threads | TCP | TLS | UDP | QUIC |
|---|---:|---:|---:|---:|
| busy, p50 | 7.2-7.6 µs | 12.0-12.3 µs | 9.0-9.7 µs | 14.6-16.3 µs |
| libuv, p50 | 18.2-18.3 µs | 19.6-20.4 µs | 18.7-20.6 µs | 30.1-32.4 µs |
| busy, throughput | 13-14 M msg/s | 9.5-10.5 M msg/s | 4.6-4.9 M msg/s | 2.0-2.2 M msg/s |

- TLS adds 4.7 µs with busy threads, 1.5 µs of it on the publisher's I/O thread; QUIC's time is in the system calls of
  the acknowledgements, not in the encryption ([TLS](engine/network.md#tls), [QUIC](engine/network.md#quic)).
  `-O3 -flto` changes neither the order nor much the numbers (`2026-12-22-net-o3-lto-i9-9980HK-macos.txt`).
- `sendmmsg` and `recvmmsg` (Linux): 84 against 91 ns per message with busy threads; a message alone takes one call
  either way ([system calls](engine/network.md#system-calls-and-buffers)).
- Each TCP subscriber adds about 4.8 µs (TLS: 7 µs) to the latency of the last one: p50 18 µs with 1 subscriber, 90 µs
  with 16. The encoding is 9 to 20 ns of it, so it is not shared ([many TCP
  subscribers](engine/network.md#many-tcp-subscribers)). Writing each byte of a frame once saves 2 to 9 ns of the
  encoding at `-O3 -flto`, nothing at `-O2` (`2026-12-22-wire-no-zero-fill-i9-9980HK-macos.txt`).
- 100k symbols: an announcement of 11.2 MB is 3.5 ms of encoding and 1.5 ms of reading (12 ms when the subscriber
  looked up every symbol); sent in slices of 64 KiB, the live messages wait 0.5 ms at most instead of 31-35 ms. A
  snapshot of 17.6 MB stops the I/O thread for about 20 µs per part of 64 KiB instead of 11 ms
  ([symbols](engine/network.md#symbols), [conflation and recovery](engine/network.md#conflation-and-recovery)).

Raw: `2026-12-22-net-tls-i9-9980HK-macos.txt`, `2026-12-22-net-quic-i9-9980HK-macos.txt`,
`2026-12-22-net-udp-batches-i9-9980HK.txt` (Linux in Docker), `2026-12-22-tcp-fanout-i9-9980HK-macos.txt`,
`2026-12-22-announce-i9-9980HK-macos.txt`, `2026-12-22-announce-slices-i9-9980HK-macos.txt`,
`2026-12-22-snapshot-i9-9980HK-macos.txt`.

## Processes in sync

The [sync sample](../samples/sync/README.md): a feed publishes 100000 ticks in 1 s to five processes, each a mirror
over another transport, from the feed's publish to the check of the mirror. Medians of 3 rounds, the threads that send
and receive sleeping (libuv) or spinning (busy, 9 cores), load 5-7: indicative:

| Mirror | libuv, p50 | libuv, p99 | busy, p50 | busy, p99 |
|---|---:|---:|---:|---:|
| TCP | 69 µs | 158 µs | 32 µs | 70 µs |
| TLS | 82 µs | 192 µs | 50 µs | 106 µs |
| UDP | 74 µs | 186 µs | 38 µs | 90 µs |
| QUIC | 110 µs | 276 µs | 81 µs | 174 µs |
| shared memory | 583 µs | 1.2 ms | 383 ns | 22 µs |

A ShmSubscriber on a libuv thread reads the ring every `interval` (1 ms): nothing in its process wakes it when the feed
writes ([shm](engine/shm.md)). A busy one sees a tick a few hundred nanoseconds after it was written. Raw, with one
tick every ms too: `2026-12-22-sync-i9-9980HK-macos.txt`.

## Run them

On an idle machine (check `uptime` before and after), from the root of the repository, after
`ninja -C out/cmake` (the samples are built by default):

```bash
samples/benchmark.sh out/cmake 5 results.tsv          # HTTP; samples/benchmark_compare.sh OLD NEW compares two runs
out/cmake/handler_benchmark 15                        # rounds
out/cmake/engine_benchmark 100000                     # messages; [PUBLISHER_CPU READER_CPU] pins them on Linux
out/cmake/lvc_benchmark 5 200                         # rounds, ms per case
out/cmake/latency_benchmark 5                         # rounds
out/cmake/net_benchmark out/cmake/test-certs 100000   # messages; then FILTER: the cases whose name has it
out/cmake/fanout_benchmark out/cmake/test-certs 20000 # messages; tls or tcp after them runs only those
out/cmake/announce_benchmark 50                       # rounds
out/cmake/announce_latency_benchmark 10               # seconds
out/cmake/snapshot_benchmark 50                       # rounds
samples/sync/run.sh out/cmake 1000                    # ticks per symbol; SYNC_IO=busy for spinning threads
```

To compare two versions, build both, run them in turns for several rounds, and keep the bench code, the raw results
(with the load before and after) and what they say in `samples/benchmark_results/`. Then update the section here.
