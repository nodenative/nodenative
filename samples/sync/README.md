# Sync: processes that hold the same values

One process, the feed, publishes ticks of 100 symbols. Five other processes, the mirrors, each receive them over another
transport. Each mirror checks that it ends with the feed's latest values, and measures how long each tick took to come
from the feed. They are engines of nodenative with their config files; the only C++ is a node that makes the ticks and
one that checks them ([nodes.cpp](nodes.cpp), [sync.hpp](sync.hpp)).

```bash
cmake -S . -B out/cmake -G Ninja && ninja -C out/cmake sync nnshm_sync test_certs   # from the root of the repository
samples/sync/run.sh out/cmake 1000                 # 1000 ticks per symbol: 100000 ticks in 1 s
SYNC_IO=busy samples/sync/run.sh out/cmake 1000    # the threads that send and receive never sleep (9 cores)
```

The QUIC mirror and the feed's QUIC publisher need a build with HTTP/3 (`-DNNATIVE_HTTP3=ON`, the default).
`run.sh` starts the five mirrors, then the feed, waits until each says it is done, stops them all, and prints:

```
feed: checksum c158aa7303b561dc
mirror state      received, missed, late       latency from the feed's publish
tcp    in sync    100000, 0, 0                 p50 32.639us, p99 75.391us
tls    in sync    100000, 0, 0                 p50 50.559us, p99 106.367us
udp    in sync    100000, 0, 0                 p50 38.783us, p99 91.775us
quic   in sync    100000, 0, 0                 p50 82.047us, p99 175.487us
shm    in sync    100000, 0, 0                 p50 383ns, p99 21.375us
```

It exits with 1 if a mirror is not in sync. ctest runs it as `SyncSample`, with 200 ticks per symbol, in the builds
with HTTP/3.

## What runs

| Process | Config | How the ticks come |
|---|---|---|
| feed | [feed.yaml](feed.yaml) | the `Ticker` node publishes `count` ticks of every symbol, `burst` every `interval` (100 every 1 ms), in turns; five publishers send them, each on a thread of its own, and two nodes keep them in shared memory |
| tcp | [mirror-tcp.yaml](mirror-tcp.yaml) | TcpSubscriber: a TCP connection |
| tls | [mirror-tls.yaml](mirror-tls.yaml) | TcpSubscriber with `tls`: TCP, encrypted; it checks the feed's certificate |
| udp | [mirror-udp.yaml](mirror-udp.yaml) | UdpSubscriber: datagrams; after a gap, the latest values over TCP (`recover: true`) |
| quic | [mirror-quic.yaml](mirror-quic.yaml) | UdpSubscriber with `quic`: encrypted datagrams, the latest values on a stream of the connection after a gap |
| shm | [mirror-shm.yaml](mirror-shm.yaml) | ShmSubscriber: reads the ring of the feed's Disruptor node in shared memory, in place |

Each mirror has a `Checker` node on the thread that receives, without a ring between them. It counts the ticks received,
the missed ones (a sequence skipped) and the late ones (a sequence already seen). Once every symbol has reached `count`,
it logs `complete:` with the checksum of its latest values. The feed logs `done:` with the checksum of its own. Equal
checksums: the mirror holds the feed's values. The latency is measured from the tick's publish in the feed to the
`Checker` in the mirror, with `cpuTicks()`: the processes are on one host.

Each process keeps its latest values in an LVC node in shared memory. `nnshm_sync` reads them while they run, and
compares a symbol in two processes:

```bash
out/cmake/nnshm_sync ls                                   # the instances: sync-feed, sync-tcp, ... and their segments
out/cmake/nnshm_sync lvc sync-feed latest --symbol S042   # the feed's latest tick of S042
out/cmake/nnshm_sync lvc sync-quic latest --symbol S042   # the QUIC mirror's: the same
out/cmake/nnshm_sync tail sync-feed events --count 3      # the first ticks still in the feed's ring
```

The variables, from the environment: `SYNC_COUNT` (ticks per symbol), `SYNC_BURST` (ticks every millisecond),
`SYNC_START` (the feed's wait before its first tick, 3s), `SYNC_IO` (`libuv` or `busy`), `SYNC_CERTS` (cert.pem and key.pem
for localhost; `run.sh` gives those that the build makes), `SYNC_FEED` (the feed's instance, for the shm mirror). Each
process runs alone too, as the first lines of its config say.

## Latency

Measured on an i9-9980HK (8 cores, macOS), Release build, 3 rounds of each mode in turns. The median p50 / p99 of the
rounds, in microseconds. The machine was busy: the load was 7 during the run, so the numbers are indicative. The raw
output is in
[2026-12-22-sync-i9-9980HK-macos.txt](../benchmark_results/2026-12-22-sync-i9-9980HK-macos.txt).

| Mirror | libuv, 100 ticks every ms | busy, 100 ticks every ms | libuv, 1 tick every ms | busy, 1 tick every ms |
|---|---|---|---|---|
| tcp | 69 / 158 | 32 / 70 | 43 / 128 | 27.5 / 60 |
| tls | 82 / 192 | 50 / 106 | 66 / 164 | 38 / 77 |
| udp | 74 / 186 | 38 / 90 | 54 / 150 | 27.5 / 57 |
| quic | 110 / 276 | 81 / 175 | 76 / 197 | 41 / 85 |
| shm | 583 / 1185 | 0.38 / 22 | 367 / 1182 | 2.2 / 17 |

- **libuv or busy.** With `SYNC_IO=busy`, the threads that send in the feed and those that receive in the mirrors never
  sleep. Here that halves the latency, at the price of a core per thread, also when idle.
- **shm** in libuv mode reads the ring every millisecond: nothing in the mirror's process wakes it when the feed writes
  ([shm.md](../../doc/engine/shm.md)). A busy reader sees a tick a few hundred nanoseconds after it was written.
- These latencies are larger than those of [network.md](../../doc/engine/network.md), where one publisher sends to one
  subscriber. Here each tick goes to five senders and two shared memory nodes, and six processes share the 8 cores.
- QUIC costs more than UDP: each datagram is encrypted, and the subscriber acknowledges them (at most once a millisecond).

## A mirror that comes late

A subscriber starts counting from the first sequence it receives, so a mirror that connects after the feed has started
sees no gap and recovers nothing: it would miss the latest values of the ticks sent before it came. That is why the
feed waits 3 s (`start`) before its first tick, while the mirrors connect. A QUIC mirror that starts before the feed
connects late: its first packets are lost, and QUIC sends them again after 1 s, then 2 s. The shm mirror waits up to 10 s
for the feed's shared memory (`wait`), and reads its ring from the oldest tick still in it (`from: oldest`).

## Tests

- [sync_test.cpp](sync_test.cpp): the `Checker` with a node that publishes ticks in the same process: complete with the
  checksum of the latest values, missed and late ticks counted, not complete before every symbol has reached `count`.
- `SyncSample` in ctest: `run.sh` with the six processes, on the ports 17100 to 17104.
