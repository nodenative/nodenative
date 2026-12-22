# Network

Four nodes send messages to other processes and receive them:

| Node | Does |
|---|---|
| **TcpPublisher** | listens; each subscriber that connects gets every message from then on |
| **TcpSubscriber** | connects to a TcpPublisher, again after a loss, and publishes what it receives |
| **UdpPublisher** | sends to a multicast group, or to one address: no connection, no wait for slow subscribers; or encrypted, with [QUIC](#quic) |
| **UdpSubscriber** | joins the group, or binds the address, and publishes what it receives; counts the lost messages |

```
process A                                               process B
feed ──> Quotes ──> TcpPublisher ══ TCP or UDP ══> TcpSubscriber ──> Quotes ──> strategy
         (dispatcher) (ring, I/O thread)            (I/O thread = thread "net")  (dispatcher)
```

## Publishers

```yaml
nodes:
  - type: TcpPublisher
    name: quotesOut
    thread: out                      # required: the I/O thread, not one that publishes its messages
    params:
      listen: 0.0.0.0:9000           # host:port, port 0 for any free one
      messages: [Quotes, "/Book.*/"] # message names, or regular expressions, like a Disruptor node
      symbols: main                  # optional: the symbol table, to send symbols by their records
      capacity: 4096                 # optional: slots of the ring, rounded up to a power of 2 (4096)
      heartbeat: 1s                  # optional: sent when there was nothing else to send (1s)
      maxClientBuffer: 67108864      # optional: bytes waiting for a subscriber before it is disconnected (64 MiB)
      conflate: true                 # optional: a subscriber that falls behind gets the latest values (false)
      conflateAfter: 1048576         # optional: bytes behind before it does (1 MiB)
      snapshot: true                 # optional: keeps the latest values for the subscribers that ask (false)
      sendBuffer: 4194304            # optional: SO_SNDBUF of each connection, in bytes (the system's default)
      tls: {cert: out.pem, key: out-key.pem}  # optional: TLS, see below (none)
      latency: true                  # optional: measures from the publish to the send, see latency.md (false)
  - type: UdpPublisher
    name: quotesMulticast
    thread: out
    params:
      address: 239.1.1.1:9001        # a multicast group, or one address
      interface: 10.0.0.5            # optional: the IPv4 address of the interface for multicast
      ttl: 1                         # optional: hops of multicast datagrams (1)
      maxDatagram: 1400              # optional: bytes of a datagram, at least 64 (1400: no fragments on Ethernet)
      sendBuffer: 4194304            # optional: SO_SNDBUF in bytes (macOS: also the largest datagram, 9216 bytes)
      announce: 1s                   # optional: how often the names and symbols are sent again (1s)
      heartbeat: 1s                  # optional: sent when no message was sent for that long, or after a loss (1s)
      recovery: 0.0.0.0:9002         # optional: TCP address that sends the latest values after a gap (none)
      messages: [Quotes]
      symbols: main
```

All four nodes take `latency`: `true` logs the latencies of the node every interval, `{publish: true}` publishes them as
`LatencyMsg`, see [Latency](latency.md). A publisher measures from the `publish()` of each message to the end of the
send, a subscriber from the read of each message to the end of its handlers.

A publisher node is a [Disruptor node](threads.md#disruptor-node) with its own reader: each message published goes
into a ring on the thread of its publisher, and the node's I/O thread takes it out and sends it. A publishing thread
never waits for a socket or a slow subscriber, only for a full ring (see `fullDisruptorReport`). Both nodes also take
`fullDisruptorReport` and `fullDisruptorInterval`. The I/O thread is the node's `thread`, which other nodes may share
(a thread of the engine, see [Threads](#threads-libuv-or-busy)); it can't be one that publishes the node's messages,
or a full ring would wait for itself.

The TcpPublisher sends each message to every connected subscriber. A subscriber gets the messages published after
it connected, not the ones before. Bytes that a subscriber doesn't take wait in its buffer; past `maxClientBuffer` the
subscriber is disconnected and `slowClients()` counts it, so a slow subscriber never slows the others. With `conflate`,
a slow subscriber gets the latest values instead (see [Conflation](#conflation-and-recovery)).

The UdpPublisher packs whole frames into datagrams of at most `maxDatagram` bytes, without waiting: the frames of the
messages that the I/O thread finds in the ring go out together. A frame larger than `maxDatagram` goes in Part frames,
one per datagram, which the subscriber puts together: no IP fragments, and no limit but the subscriber's capacities. A
Part lost loses the frame, a message is then a gap. A subscriber older than the Part frames counts them as invalid
datagrams and loses these frames: upgrade the subscribers first, or keep `maxDatagram: 65507` until then (one datagram
per frame up to 64 KB, in IP fragments). A datagram the system refuses is lost and counted by
`lostDatagrams()`: a full send buffer, or a datagram too large, which the publisher logs once as a warning and
`sendError()` keeps (`EMSGSIZE`: lower `maxDatagram`, or on macOS raise `sendBuffer`).

## Subscribers

```yaml
nodes:
  - type: TcpSubscriber
    name: quotesIn
    thread: net                        # required: the I/O thread, which publishes what it receives
    params:
      connect: feedhost:9000
      messages:
        Quotes: md.Quote               # the message names it publishes, and their types
        Book: {type: md.Book, capacities: [64, 256]}   # the capacities of a type with arrays
      symbols: main
      reconnect: 1s                    # optional: wait before connecting again (1s)
      timeout: 5s                      # optional: nothing received for that long is a lost connection (5s)
      snapshot: true                   # optional: asks for the latest values at each connect (false)
      receiveBuffer: 4194304           # optional: SO_RCVBUF in bytes (the system's default)
      tls: {ca: out.pem}               # optional: TLS, the authorities of the publisher's certificate (none)
      latency: {log: true, publish: true}  # optional: measures from the read to the end of the handlers (false)
  - type: UdpSubscriber
    name: quotesMulticastIn
    thread: net2
    params:
      address: 239.1.1.1:9001          # the group (or a local address) and the port
      interface: 10.0.0.5              # optional: the interface that joins the group
      receiveBuffer: 8388608           # optional: SO_RCVBUF in bytes
      messages: {Quotes: md.Quote}
      symbols: main
      recover: true                    # optional: after a gap, get the latest values from the publisher (false)
      snapshot: true                   # optional: the latest values at a publisher's new session (false)
  - type: Strategy
    name: strategy
    thread: net                        # on the thread that publishes Quotes, or behind a Disruptor node
```

A subscriber node publishes its `messages` like any node: it registers them in `init()`, with its types and
capacities, and its I/O thread runs under the node's `thread`, so the nodes that subscribe on that thread get the
messages without a copy. Nodes on other threads get them through a Disruptor node, as usual. The I/O thread reads the
records in place (its buffer is aligned to 8) and publishes them as they are when the versions agree.

What a subscriber checks:

- **Types**: a message name of the publisher whose type, number of arrays or array layout differs from the local one
  is logged once as an error and not published. An older or newer version of the same type is converted, as for
  [bytes from other processes](records.md).
- **Records**: each record is checked (`validRecord()`): its size, its arrays inside it. Arrays larger than the local
  capacities are dropped too, because the dispatchers and rings are sized for these capacities.
- **Sequence**: the publisher numbers its messages 1, 2, 3... A hole is counted by `gaps()` (UDP: lost datagrams; a
  heartbeat also shows the lost messages at the end: the announcements don't delay it, and after a loss the publisher
  knows about, a failed send or QUIC's backlog overflow, it goes at the next tick of 100 ms); a message older than the
  last one is dropped.
- **Sessions**: a publisher that starts again has a new session, so its numbers, names and symbols start again.

`received()`, `dropped()` and `gaps()` count the messages published, those dropped (invalid, unknown name or symbol,
late) and those lost; `heartbeats()` the heartbeats received, sent by a publisher that has nothing else to send. A
TcpSubscriber connects again `reconnect` after a loss; `connected()` and `connections()` tell its state. A
UdpSubscriber reads several publishers on one group: their numbers are kept apart by their address.

## Conflation and recovery

Both are opt-in: for data where the latest value of each message name and symbol is what counts, such as prices, a
subscriber that missed messages can get these latest values instead of every message it missed. Without them,
nothing is kept and nothing costs more.

**TCP conflation** (`conflate: true` on the TcpPublisher). The I/O thread keeps the latest message of each name and
symbol (one copy per message, on the I/O thread only). When `conflateAfter` bytes wait for a subscriber, the publisher
stops adding messages to its buffer and only notes which names and symbols changed. When the subscriber has taken all
but a quarter of `conflateAfter`, it gets the latest message of each name and symbol that changed, marked as
conflated, then every message again:

```
INFO  out  subscriber 10.0.0.7:51022 is 1048712 bytes behind: it gets the latest values when it catches up
INFO  out  subscriber 10.0.0.7:51022 caught up: 3 latest values, then from message 13002
```

The subscriber counts no gap for them: `conflated()` counts the latest values it published, and `conflations()` of
the publisher the times a subscriber fell behind. A subscriber that doesn't read at all stays connected: its buffer
stops growing once it is `conflateAfter` bytes behind.

**UDP recovery** (`recovery` on the UdpPublisher, `recover: true` on the UdpSubscriber). The publisher keeps the latest
messages the same way and listens on TCP at `recovery`; its Hello tells the subscribers the port. A subscriber that
finds a gap connects to that port, at the publisher's address, and receives the latest message of every name and
symbol, then the connection closes. Live messages keep coming meanwhile, so the subscriber publishes a message only if
it is newer than the last one it published for that name and symbol: the latest value wins, whichever way it came, and
a symbol never goes back to an older value. `recoveries()` counts the recoveries of both nodes. A failed recovery is
tried again after 1 second, one that gives nothing for 5 seconds is abandoned.

```
INFO  in   udp subscriber in: messages of publisher out lost up to 1579: gets the latest values from 10.0.0.5:9002
INFO  in   udp subscriber in: latest values of publisher out received, up to message 3002
INFO  out  subscriber 10.0.0.9:64143 recovered: 648 bytes of latest values, up to message 3002
```

**Snapshot at connect** (`snapshot: true` on a subscriber). A subscriber gets the messages published after it
connected; with `snapshot`, it also gets the latest message of every name and symbol published before, so it starts
with a value for each. It is independent of `recover`: one covers what was published before the subscriber came, the
other what it lost after. Live messages keep coming during the snapshot, and the newest value wins, as in a recovery.

- **TcpSubscriber**: after each connect it sends a Snapshot frame; the TcpPublisher answers with the latest values if
  it keeps them (`snapshot: true` or `conflate: true`), and logs a warning otherwise. The subscriber warns when no
  snapshot came within 5 seconds.
- **UdpSubscriber**: at the first Hello of each session of a publisher (with `quic`: at each connect) it gets the latest
  values over the publisher's recovery, which must be on (`recovery`); without it, the subscriber logs a warning and
  goes on without them.

`snapshots()` of a subscriber counts the snapshots it received, apart from `recoveries()`; `snapshots()` of a
TcpPublisher the ones it sent.

**In parts.** A snapshot or a recovery is encoded in parts of 64 KiB, the next one when the subscriber has taken all
but 64 KiB of what was sent: the I/O thread never stops for the whole table, and the live messages of the other
subscribers go out between two parts. With 100k symbols (17.6 MB of latest values), the thread stopped for 11 ms at
once; it now stops for about 20 µs per part (p99 50-150 µs) on an i9-9980HK
(`samples/benchmark_results/2026-12-22-snapshot-i9-9980HK-macos.txt`, `snapshot_benchmark`). The run of latest values
ends with the number of the last message published when it started, not when it ended: a message lost during the
snapshot is a gap after it, which a subscriber with `recover` gets back.

Conflation gives the latest value of each name and symbol, not the messages between: a subscriber that needs every
message (orders, trades) needs neither, and sees the gaps in `gaps()`.

## TLS

Opt-in on TCP: `tls` on both nodes encrypts the stream, and the subscriber checks the publisher's certificate. With
`clientCa`, the publisher checks the subscribers' certificates too (mutual TLS): only a subscriber with a certificate
that one of these authorities signed gets the messages.

```yaml
  - type: TcpPublisher
    params:
      listen: 0.0.0.0:9000
      tls:
        cert: quotes.pem               # the certificate chain of the publisher (PEM), relative to the config file
        key: quotes-key.pem            # its private key
        clientCa: subscribers-ca.pem   # optional: subscribers need a certificate signed by one of these
      handshakeTimeout: 5s             # optional: a subscriber without a handshake by then is disconnected (5s)
  - type: TcpSubscriber
    params:
      connect: feedhost:9000
      tls: true                        # the publisher's certificate checked with the system's authorities, or:
      # tls:
      #   ca: quotes-ca.pem            #   the authorities of the publisher's certificate
      #   cert: strategy.pem           #   the subscriber's certificate, for clientCa
      #   key: strategy-key.pem
      #   serverName: feed.example     #   the name the certificate must have (default: the host of connect)
```

The certificate must be for the host of `connect` (a name or an IP address), and within its dates: an expired one,
or one not valid yet, is refused. The handshake agrees on the protocol `nn-engine` (ALPN), so a client of another
protocol is refused too. A failed handshake is logged on both sides with its reason, and counted by the publisher's
`refusedClients()`; the subscriber connects again after `reconnect`:

```
WARNING  in   tcp subscriber in: disconnected from feedhost:9000: TLS handshake failed: ... certificate verify failed: certificate has expired
WARNING  out  subscriber 10.0.0.7:51022 disconnected: TLS handshake failed: ... tls alert certificate expired
INFO     in   tcp subscriber in: connected to feedhost:9000, TLSv1.3 TLS_AES_256_GCM_SHA384, certificate CN=feedhost
```

A subscriber counts as connected (`connected()`, `connections()`) when the first frames arrive through TLS: with TLS
1.3, the publisher checks the subscriber's certificate after the subscriber's part of the handshake. Until its
handshake ends, the messages for a subscriber wait in its buffer, within `maxClientBuffer`.

OpenSSL encrypts on the I/O thread, in `flush()`, and decrypts there in the subscriber: the publishing threads pay
nothing more, and the `send` and `publish` stages of `latency` include it. Multicast can't be encrypted per
subscriber: the UDP nodes encrypt with [QUIC](#quic), one connection per subscriber.

What it costs, measured with `samples/net_benchmark.cpp` (a TcpPublisher to a TcpSubscriber on loopback, one message
of 32 bytes at a time, from before `publish()` to its handler; 3 rounds of 100000; i9-9980HK, macOS, a busy machine:
indicative; raw results in `samples/benchmark_results/2026-12-22-net-tls-i9-9980HK-macos.txt`):

| I/O threads | p50 plain | p50 TLS | p99 plain | p99 TLS | throughput plain | throughput TLS |
|---|---|---|---|---|---|---|
| busy | 7.2-7.6 µs | 12.0-12.3 µs | 56-64 µs | 72-87 µs | 13-14 M msg/s | 9.5-10.5 M msg/s |
| libuv | 18.2-18.3 µs | 19.6-20.4 µs | 62-70 µs | 75-78 µs | 13.4-14.2 M msg/s | 9.3-11 M msg/s |

Of the 4.7 µs that TLS adds with busy threads, 1.5 µs are the publisher's (`send`: the encryption and the write), and
the rest is the subscriber's read and decryption. Reading ahead (one `read()` per record instead of two) changes
nothing measurable.

## QUIC

Opt-in on UDP: `quic` on both nodes sends the messages over QUIC (ngtcp2 with OpenSSL, TLS 1.3), encrypted, in DATAGRAM
frames (RFC 9221) that are lost rather than sent again, as plain UDP datagrams are. The publisher listens on
`address` and each subscriber connects to it: one connection per subscriber, so no multicast. The certificates are
those of [TLS](#tls), with the same checks and logs, and the protocol `nn-engine` (ALPN).

```yaml
  - type: UdpPublisher
    params:
      address: 0.0.0.0:9001            # where it listens (port 0: any free one)
      quic: {cert: quotes.pem, key: quotes-key.pem, clientCa: subscribers-ca.pem}  # clientCa optional
      recovery: true                   # optional: the latest values on a stream of the connection (false)
      sendBuffer: 4194304              # optional: SO_SNDBUF of the socket
      messages: [Quotes]
  - type: UdpSubscriber
    params:
      address: feedhost:9001           # the publisher's
      quic: {ca: quotes-ca.pem}        # or true, or {ca, cert, key, serverName}, as tls of a TcpSubscriber
      reconnect: 1s                    # optional: wait before connecting again after a loss (1s)
      recover: true                    # optional: after a gap, get the latest values on a stream (false)
      snapshot: true                   # optional: the latest values at each connect, on a stream (false)
      receiveBuffer: 8388608           # optional: SO_RCVBUF of the socket
      messages: {Quotes: md.Quote}
```

`interface`, `ttl` and `maxDatagram` don't apply: the connection sets the size of its datagrams (about 1.3 KB, the
path's 1452 bytes less QUIC's headers). A frame larger than that (a message, or a symbol's record) goes in Part
frames, one per datagram, one after the other; the subscriber puts them together. A Part lost loses the frame: a
message is a gap, as one lost datagram. A message of 128 KB is about 100 datagrams, so the larger a message, the more
likely its loss on a lossy network. A subscriber older than the Part frames counts them in `invalidDatagrams()`.
The publisher's `clients()` counts the
subscribers connected and `refusedClients()` the handshakes that failed; the subscriber's `connected()`,
`connections()` and `packetsSent()` tell its state. A subscriber counts as connected at its first frames, as with TLS.

What QUIC adds to UDP:

- **Congestion control** (CUBIC): the publisher sends what the connection's window allows; the frames beyond it wait,
  up to 1 MiB per subscriber; beyond it, all that waits is dropped and counted by `lostDatagrams()` (in datagrams),
  and the names and symbols are sent again. A new connection starts with a window of 14 KB that grows with the acknowledgements, so the first burst
  of a connection loses messages.
- **Acknowledgements**: once connected, a subscriber acknowledges at most once a millisecond, far within QUIC's
  `max_ack_delay` (25 ms), not after each datagram: the datagrams are never sent again, the acknowledgements only feed
  the congestion control. One per datagram would cost a system call more on each side per message.
- **Timers**: one per node, at the earliest expiry of its connections (handshake, idle, acknowledgements). A
  connection without packets for 5 s is closed; the publisher sends a heartbeat every second, so only a lost
  subscriber is.
- **Recovery** goes on a stream of the same connection, encrypted: no second port.

What it costs, measured with `samples/net_benchmark.cpp` (one message of 32 bytes at a time on loopback, from before
`publish()` to its handler; rounds 2 and 3 of 100000, at `-O2` and `-O3 -flto`; i9-9980HK, macOS, a busy machine:
indicative; raw results in `samples/benchmark_results/2026-12-22-net-quic-i9-9980HK-macos.txt`):

| I/O threads | p50 UDP | p50 QUIC | p99 UDP | p99 QUIC | throughput UDP | throughput QUIC |
|---|---|---|---|---|---|---|
| busy | 9.0-9.7 µs | 14.6-16.3 µs | 30-43 µs | 60-66 µs | 4.6-4.9 M msg/s | 2.0-2.2 M msg/s |
| libuv | 18.7-20.6 µs | 30.1-32.4 µs | 36-59 µs | 82-85 µs | 4.5-4.8 M msg/s | 1.7-2.2 M msg/s |

`-O3 -flto` changes nothing measurable. A profile (macOS `sample`) showed both I/O threads in system calls rather than
in the encryption: the acknowledgements the subscriber wrote and the publisher read. Acknowledging each datagram,
as ngtcp2 does on loopback (its delay is an eighth of the round trip), gave 21.5-25.5 µs and 40-52 µs, and lost
69-100% of a burst: the publisher's thread was busy reading the acknowledgements while its window filled.

## Symbols

With `symbols`, a publisher sends the record of a symbol before the first message of it, on each connection (UDP:
again at each announcement). The subscriber finds the same symbol in its own table of that type, or adds it, and maps
the publisher's index to its own: the two processes don't need the same symbols in the same order. A new symbol gets
the arrays the publisher sent, up to the local capacities; a symbol it already had keeps its own. Without `symbols`,
the indexes go as they are, for processes that load the same table.

An index is the same symbol for the whole session of the publisher (its table only grows), so the subscriber looks up
a symbol once: the Symbol frames of the next announcements cost it no lookup in its table, only their reading.
`announce_benchmark` (built with the samples) measures both sides: at 100k main symbols an announcement is 11.2 MB,
about 3.5 ms of encoding for the publisher and 1.5 ms of reading for the subscriber (12 ms when it looked up every
symbol), on an Intel i9-9980HK.

An announcement goes in slices of 64 KiB, each with the Hello and the Names, so the live messages go between them:

- **UDP**: the first slice at the announcement, the others evenly over the first half of the interval (a timer of
  the I/O thread, at least 1 ms apart, running only during an announcement). A subscriber that starts meanwhile has
  its symbols by the end of the announcement.
- **QUIC**: the next slice once the subscriber's connection took the last one: the congestion window paces them. A
  subscriber more than 1 MiB behind loses what waits, and gets a new announcement, in slices too.

With 100k symbols, the live messages waited up to 31 to 35 ms once a second for the whole announcement; in slices,
up to 0.5 ms (p99 0.22 ms), on the same machine with `announce_latency_benchmark`
(`samples/benchmark_results/2026-12-22-announce-slices-i9-9980HK-macos.txt`). What is left is the send of a slice.

## Threads: libuv or busy

The I/O thread of a node is its `thread`, a [thread of the engine](threads.md#threads), whose options are in the
`threads` section of the config:

```yaml
threads:
  - { name: out, io: libuv }           # the default
  - { name: net, io: busy, cpu: 5 }
```

`io: libuv` (default): the I/O thread waits for its sockets, and a publishing thread wakes it up when it sleeps. The
wakeup is a write to a pipe, paid only when the I/O thread sleeps; while it works, `wake()` costs a fence and a load.
`io: busy`: the I/O thread never waits and polls its sockets and ring in a loop, for the lowest latency, on a core of
its own (`cpu`). New connections and closed ones are checked every millisecond, so the loop calls the system for the
data only. The node's sockets are non-blocking sockets of its own, which the thread's pollers read, not libuv's: the
loop of the thread stays free for the timers and the other nodes on it.

## System calls and buffers

Each step of the I/O thread takes every message waiting in the ring and sends them together: one `send()` per TCP
subscriber, or the datagrams of the batch. On Linux the UdpPublisher sends them with one `sendmmsg()` and the
UdpSubscriber reads up to 16 datagrams with one `recvmmsg()`; macOS has neither and makes one call per datagram. TCP
sockets have `TCP_NODELAY`, and a TcpSubscriber reads up to 1 MiB per `recv()`, then handles every whole frame in
place. `sendBuffer` and `receiveBuffer` set the system's buffers (`SO_SNDBUF`, `SO_RCVBUF`): larger ones take a
burst without a lost datagram or a full TCP window. Linux limits them to `net.core.wmem_max` and `rmem_max`
(212992 bytes by default): raise these with `sysctl` for larger buffers.

Batches change the throughput only, a message alone takes one call either way. UDP on loopback, Linux in Docker
(`net_benchmark`, medians of 6 rounds, a busy machine: indicative; raw results in
`samples/benchmark_results/2026-12-22-net-udp-batches-i9-9980HK.txt`):

| I/O threads | one call per datagram | `sendmmsg` + `recvmmsg` | p50 latency, both |
|---|---|---|---|
| busy | 91 ns/msg | 84 ns/msg | 10.8 µs |
| libuv | 100 ns/msg | 95 ns/msg | 131 µs (the VM's wakeups; 19 µs on macOS) |

`sendmmsg` alone is as fast, but the subscriber then falls behind and loses up to 11% of the messages of a burst:
`recvmmsg` keeps up with it. `-DNNATIVE_NO_SENDMMSG` and `-DNNATIVE_NO_RECVMMSG` build the one-call-per-datagram
versions, to measure them.

## Many TCP subscribers

A TcpPublisher encodes each message for each subscriber, then writes it to each socket in turn: the last subscriber
waits for the writes before its own. Each subscriber adds about 4.8 us (TCP) or 7 us (TLS) to the latency of the
last one: p50 18 us with 1 subscriber, 90 us with 16 (TLS: 22 and 130 us). The encoding is 9 to 20 ns of these
microseconds, so one encoding shared by the subscribers would save 0.2% of the latency, and at most 8 to 25% of the
throughput with 16 subscribers, so it is not done (`samples/fanout_benchmark.cpp`, i9-9980HK, macOS, a busy machine:
indicative; raw results in `samples/benchmark_results/2026-12-22-tcp-fanout-i9-9980HK-macos.txt`). For many
subscribers, a UdpPublisher on a multicast group sends each message once; several TcpPublishers on their own threads,
each with a part of the subscribers, would write in parallel (not measured).

## Wire

The frames are defined in `include/native/engine/Wire.hpp`: records as they are in memory (little endian), each with a
header of 16 bytes, padded to 8 bytes so the records stay aligned. A TCP connection is a stream of frames; a UDP
datagram holds whole frames.

| Frame | Content |
|---|---|
| Hello | the session (random, new at each start) and the publisher's name: first on a connection, and at each UDP announcement |
| Name | a message name and its type, version and sizes, with the publisher's number for it |
| Symbol | a symbol: the publisher's index and its record |
| Message | the number of the name, the index of the symbol, the record with its arrays compacted; numbered 1, 2, 3... |
| Heartbeat | the number of the last message |
| Snapshot | header only: sent by a TcpSubscriber with `snapshot`, it asks for the latest values |
| Part | a piece of a frame larger than a datagram (the frame's number, its size, the offset), alone in a datagram |

The header has a flag `Conflated`: on a Message, it is the latest of its name and symbol, with the number it had, not
checked for gaps; on a Heartbeat, it ends a run of them, and the subscriber has the latest values up to its number.
The Hello also carries the port of the UDP recovery (0 for none).

A reader refuses a frame with a size that isn't a multiple of 8, under 16 bytes or above 64 MiB, or an unknown kind:
a TcpSubscriber then disconnects, a UdpSubscriber counts the datagram in `invalidDatagrams()`.
