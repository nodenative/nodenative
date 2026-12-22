# Latency

Nodes measure the latency of a stage of their hot path, on their own thread, and the LatencyMonitor node collects the
measures every interval on a thread of its own, then logs them or publishes them as messages. The thread that measures
only reads the clock and counts the latency in a histogram of its own ([`util::LatencyReporter`](../util.md#latency)):
no lock, no allocation, no atomic read-modify-write, no wait for the monitor.

## Measuring a node

`latency` in the params of a node turns it on: `true` logs, `{publish: true}` publishes, `{log: true, publish: true}`
does both. The map may also give the buckets of the node's histogram, which are by default those of the `latency`
section: `bucketCount` buckets of `bucketSize` (a power of 2 nanoseconds) from `startOffset`. Latencies below
`startOffset` are counted as lower outliers, those after the last bucket as upper outliers. Without it, a node doesn't read the clock: a publisher puts its frames into the ring as before, and the I/O
threads test one pointer per message.

```yaml
latency:                        # optional, the defaults
  interval: 10s                 # how often the monitor logs and publishes, 1ms at least
  thread: latency               # the monitor's thread: libuv by default, the threads section may set it
  message: Latency              # the name of the LatencyMsg it publishes
  startOffset: 0ns              # the buckets of the nodes: from startOffset,
  bucketSize: 32ns              # of a power of 2 nanoseconds,
  bucketCount: 4096             # 4096 of them: up to 131us

nodes:
  - type: TcpPublisher
    name: quotesOut
    thread: out
    params:
      listen: 0.0.0.0:9000
      messages: [Quotes]
      latency: true                         # logged
  - type: UdpSubscriber
    name: quotesIn
    thread: in
    params:
      address: 239.1.1.1:9001
      messages: {Quotes: md.Quote}
      latency: {log: true, publish: true, startOffset: 1us, bucketSize: 8ns, bucketCount: 1024}
```

| Node | Stage | From | To |
|---|---|---|---|
| TcpPublisher, UdpPublisher | `send` | the `publish()` of the message, on the thread of its publisher | the end of the flush that sent it, on the I/O thread: written to the sockets, or to the buffer of a slow TCP subscriber |
| TcpSubscriber, UdpSubscriber | `publish` | the read from the socket that completed the message | the end of its `publish()`: the handlers on the I/O thread, or its entry into a Disruptor |
| ShmSubscriber | `publish` | the read of the message from the ring of the other instance | the end of its `publish()` |

The `send` stage includes the wait in the ring of the publisher and the wake-up of its I/O thread: about 13 µs for a
libuv thread here ([latency of the engine](README.md#latency)), none for a busy one. Messages of a UDP recovery are not measured.

The engine adds the monitor at the start, as the last node, named `latency`, when a node measures or the config has
the `latency` section. Every interval it logs one line for each stage that measured something:

```
INFO  latency  quotesOut send in 10s: 120000 measures (0 below the buckets, 12 above), min 3.9us, p1 4us, p5 4.3us, p10 6.1us, p25 6.4us, p50 6.7us, p75 7.7us, p90 8.3us, p95 8.6us, p99 8.8us, p99.9 9.2us, max 25us, mean 6.9us
```

and, for the stages with `publish`, a `LatencyMsg` (type `nn.Latency`, built in) with the same values, without symbol:

| Field | |
|---|---|
| `time` | the end of the interval (`NanoTimestamp`) |
| `interval` | since the previous message of the stage, or the start |
| `count` | measures in the interval |
| `lowerOutliers`, `upperOutliers` | of them, below `startOffset` and from the end of the last bucket on |
| `min`, `p1`, `p5`, `p10`, `p25`, `p50`, `p75`, `p90`, `p95`, `p99`, `p999`, `max`, `mean` | `NanoDuration` |
| `node`, `stage` | text, the node cut to 47 characters |

A node subscribes to it like to any message, and a TcpPublisher or an HTTP stream (MsgSubscriber) can send it to
another process. At the stop, the monitor collects once more, so a short run also reports what it measured.

The monitor asks each histogram, and the thread of each node hands it over at its next measure: it switches to a
second histogram that the monitor cleared. A node that measures nothing for a while answers on a timer that the monitor
runs on the node's thread (every quarter of the interval, at most 50 ms), and the monitor waits up to half the interval
(at most 200 ms) for the answers. A thread that doesn't answer in time is reported at the next interval, with the
measures of both: none is lost. A node without a thread (the one that starts the engine) answers only when it measures
again.

## The clock

The measures are in ticks of `util::cpuTicks()`: `rdtsc` on x86-64, `cntvct_el0` on arm64. It is the fastest clock:
6 ns per read on an i9-9980HK, against 37 ns for `steady_clock` (see [util](../util.md#latency)). A record converts
the ticks to nanoseconds with a multiply, by the rate of the counter, which the monitor logs at the start:

```
INFO  latency  latencies of 2 stages every 10s; clock rdtsc at 2.400000 GHz
```

The ticks of one stage may come from two cores (the `send` stage starts on the publishing thread and ends on the I/O
thread). The x86-64 CPUs of the last 15 years have an invariant time stamp counter that the cores share; the monitor
logs a warning on one that doesn't. Apple Silicon counts at 24 MHz: there, a measure is a multiple of 42 ns.

## Measuring in code

A node of the application measures its own stages with `Engine::addLatency()`, in its constructor (or in `init()`
when the monitor exists), and records on one thread:

```cpp
#include <native/engine/Node.hpp>

class OrderNode : public NodeBase {
public:
  OrderNode(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _latency(&engine.addLatency(*this, "order", {.log = true})) {}

  void onQuote(SymbolId symbol, const QuoteMsg &quote) {
    const uint64_t start = util::cpuTicks();
    ... // the stage
    _latency->recordSince(start);
  }

private:
  util::LatencyReporter *_latency; // the engine's: lives as long as the engine
};
```

A stage has 1 to 15 characters, once per node. `engine.latencies()` lists the reporters with their node, stage and
options. The buckets are those of the options, not of the `latency` section: give `.buckets =
engine.latencyConfig().buckets` for the section's.
