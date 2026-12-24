# Between threads

A [dispatcher](messages.md) calls its subscribers on the thread that publishes. Nodes on other threads (the `thread` of
a node in the config) receive messages through a node of the engine that carries them across: a **Disruptor** node, a
lock-free ring where every subscriber sees every message, a **ThrottleDisruptor** node, which forwards at most one
message per interval and symbol, a **ConflatedDisruptor** node, which delivers the latest message of each symbol and
skips the ones a newer message replaced, or an **LVC** node (last value cache), which keeps the latest message of each
symbol for readers that look it up. They are built on the channels of [util](../util.md), which work without the engine too.

## Threads

The engine runs a thread for each `thread` name of the nodes. The `threads` section of the config sets its options; a
name without an entry gets the defaults:

```yaml
threads:
  - name: feed
    io: busy          # optional: libuv (default) or busy
    cpu: 3            # optional: the core the thread is pinned to
    interval: 0s      # optional: see below (default 1ms)
  - { name: strategy, cpu: 4, spin: 50us }   # libuv: spins 50 µs after its last work, then sleeps
nodes:
  - { type: Feed, name: feed, thread: feed }
  - { type: Strategy, name: strategy, thread: strategy }
  - { type: Report, name: report }   # no thread: it runs on the thread that starts the engine
```

Each thread (`EngineThread`, `include/native/engine/EngineThread.hpp`) runs a [Loop](../architecture.md#event-loop),
for the timers, sockets and servers of its nodes, and the **pollers** of its nodes: functions that return whether they
did something, such as reading a ring (`DisruptorSubscriber::poll()`) or non-blocking sockets.

- `io: libuv`: the thread waits for the events of its loop, and runs the pollers after them. A publisher wakes it up
  (`wake()`): a Disruptor node wakes the sleeping threads of its subscribers after each message, which then get it
  about 4 µs later on macOS (40-50 µs at p99) instead of 0.2 µs (see [benchmarks](../benchmarks.md#between-threads)).
  A message that comes while the thread still runs its rounds costs no wakeup. While the thread works,
  `wake()` costs a fence and a load; only a sleeping thread costs a wakeup of its loop. A poller added with `periodic`
  also runs every `interval` (1ms at least, the timer of libuv counts milliseconds), for work no event announces, such
  as the ring of another process.
- `spin` (libuv, default 0): after a round with work, the thread runs its rounds this long before it sleeps: its
  pollers in every round, its loop every 10 µs. A message that comes meanwhile costs no wakeup, and its publisher's `wake()` only a fence and a load. Messages
  that come in bursts, or closer than `spin`, then get the latency of a busy thread; the thread uses a core while it
  spins, so its load grows with the rate of the messages: at most `spin` after each one.
- `io: busy`: the thread never waits. It runs the pollers in every round, and its loop (timers, sockets, tasks posted
  from other threads) every `interval`; `0s` runs the loop in every round too. Give it a core of its own (`cpu`).

The engine starts the threads before `init`, and runs every [phase](nodes.md#phases) of a node on its thread, in the
order of the nodes: when `init` of a node on `feed` returns, the next node's `init` runs on its own thread. A phase that
throws fails the start as on one thread. The threads stop after the last stop phase: each one closes what is left on
its loop, waits a few seconds at most for the handles of its nodes, and warns with the ones still open. A node reaches
its thread with `engineThread()` (nullptr without `thread`):

| `EngineThread` | |
|---|---|
| `addPoller(f, periodic)`, `removePoller(id)` | on the thread (in a phase), or before the start |
| `startTimer(period, f)` | a timer of the loop, in both modes; close it in a stop phase |
| `loop()` | the loop, for sockets, servers and timers; other threads `post()` to it |
| `call(f)` | runs f on the thread and waits; its exception is thrown to the caller |
| `wake()` | from any thread: the pollers run soon |
| `onThread()` | the caller is the thread |

A node that reads a Disruptor node may not be on a thread that publishes into it: a full ring would wait for the
thread that empties it. The start fails with `node strategy reads disruptor toStrategy on thread feed, which publishes
into it`. A ConflatedDisruptor node never waits, so it is allowed there.

## Disruptor node

```yaml
nodes:
  - type: Disruptor
    name: toStrategy
    params:
      capacity: 1024                   # slots in the ring, rounded up to a power of 2
      messages: [Orders, "/Book.*/"]   # message names, or regular expressions between slashes
      fullDisruptorReport: true        # optional: log when a publisher finds the ring full (default false)
      fullDisruptorInterval: 10m       # optional: at most one such log per interval (default 10m, 0s: every time)
      shm: false                       # optional: true puts the ring in shared memory, see shm.md
  - type: Feed
    name: feed
    thread: feed
  - type: Strategy
    name: strategy
    thread: strategy
```

The node listens to the new message names ([`onRegisterMsg`](nodes.md#new-message-names)). When a name that matches
`messages` gets its first publisher, the node subscribes to it, so each message published goes into the ring, on the
thread of its publisher. A regular expression must match the whole name: `/Book.*/` matches `Book` and `BookUS`, not
`MyBook`.

A node on another thread gets a subscriber in its constructor or `init()` (in `init()` if the Disruptor node comes
later in the config), subscribes to the names it wants, and polls it on its thread with a poller:

```cpp
#include <native/engine/DisruptorNode.hpp>

class Strategy : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, "toStrategy");
    _bus.subscribeMsg<OrderMsg, StockSym, &Strategy::onOrder>("Orders");
    _bus.subscribeMsg<BookMsg, StockSym, &Strategy::onBook>("BookUS");
  }
  void startReceive() override {
    _poller = engineThread()->addPoller([this] { return _bus.poll() > 0; });
  }
  void stopReceive() override { engineThread()->removePoller(_poller); }
  void onOrder(SymbolId symbol, const OrderMsg &order);
  void onBook(SymbolId symbol, const BookMsg &book);

private:
  DisruptorSubscriber _bus;
  uint64_t _poller = 0;
};
```

`poll(batch)` takes a batch of up to `batch` messages from the ring, calls the handlers of the names the subscriber
subscribed to, skips the others, and returns how many it took. `poll()` (a batch of 0) takes all the pending messages,
at most one ring of them. A handler gets the message in the version of the message
name, with its arrays compacted (capacity = count): a subscriber may use an older version, as with a dispatcher. The
subscriber is move only; its destructor removes it from the ring, which then doesn't wait for it.

### Start

The Disruptor node sets the ring up in `preStartReceive`, once every node ran `init()`. The start fails if:

- no message name with a publisher matches `messages`: `disruptor toStrategy carries no message: no message name with
  a publisher matches Orders, /Book.*/`,
- no node got a subscriber: `disruptor toStrategy has no subscriber: nodes get one with
  Engine::addDisruptorSubscriber()`,
- a subscriber subscribes to a name the node doesn't carry, as another type, or in a newer version,
- a message name is published on two threads.

The size of a slot is that of the largest message the node carries, with the capacities of its arrays, plus 8 bytes
for the symbol. Each thread that publishes gets a publisher of the ring, and the ring chooses its algorithm from their
number (see [Disruptor](../util.md#disruptor)): with one publishing thread there is no CAS. With several publishing
threads, each one claims its own slot with a CAS and publishes it on its own: a publisher never waits for another one,
only a subscriber waits for a slot claimed before and not published yet.

### Full ring

A publisher waits (spins) while the ring is full: the slowest subscriber sets the pace. With `fullDisruptorReport:
true`, a publisher that finds the ring full first counts it and, at most once per `fullDisruptorInterval`, logs a
warning with the subscriber it waits for, then waits:

```
WARNING  toStrategy  disruptor toStrategy is full: message Orders waits for subscriber risk; full 3 times since the last report
```

Without the report, the node subscribes to its message names with another function, which has no report code: the
option costs nothing when it is off. `fullCount()` and `fullReports()` count the full rings and the warnings.

The log of the node shows what it carries:

```
INFO  toStrategy  disruptor toStrategy: messages Orders, BookUS; publishers feed; subscribers strategy, 1024 slots of 168 bytes
```

## ThrottleDisruptor node

```yaml
symbols:
  - type: main
    capacity: 10000
nodes:
  - type: ThrottleDisruptor
    name: throttled
    params:
      capacity: 1024
      symbols: main          # the symbol type: the capacity of its table is the number of symbols tracked
      messages:              # message name or /regular expression/: the interval
        Quotes: 100ms
        "/Book.*/": 1s
```

A Disruptor node that forwards at most one message per interval for each message name and symbol, and drops the
others. The first entry of `messages` that matches a name gives its interval (see the [durations](config.md#formats)).
Subscribers are those of a Disruptor node: `Engine::addDisruptorSubscriber()`.

The interval is measured with the field `NanoTimestamp time` of the messages, not with a clock, so a replay gives the
same result. A message passes if its time is at least the interval after the time of the last message that passed, for
the same name and symbol; a message older than that one is dropped. A message name whose type has no `time` field
can't be throttled: the throttle refuses it when it gets its first publisher, which fails the `registerMsg()` of that
publisher and the start:

```
node feed, init: node throttled, onRegisterMsg Orders: message Orders of type trading.Order version 1 (24 bytes) has
no field `NanoTimestamp time`: throttle disruptor throttled needs it to measure the interval
```

The throttle runs on the thread of the publisher, before the ring, so a dropped message takes no slot. It keeps the
time of the last message that passed for each symbol of the table; messages of symbols outside the table share one more
slot. `dropped(name)` counts the messages it dropped. `fullDisruptorReport` and `fullDisruptorInterval` work as for a
[Disruptor node](#full-ring).

## ConflatedDisruptor node

```yaml
nodes:
  - type: ConflatedDisruptor
    name: prices
    params:
      symbols: main                    # the symbol type: the capacity of its table is the number of symbols
      messages: [Quotes, "/Book.*/"]
      copies: 2                        # of each message, 1 to 4 (default 2), as in an LVC node
      shm: false                       # optional: true puts the cells in shared memory, see shm.md
```

A subscriber gets the latest message of each message name and symbol: when a newer message replaces one it didn't read
yet, it gets only the newer one. It never gets the same message twice, and the messages of a symbol never go back.
The messages need no `time` field. Subscribers are those of a Disruptor node (`Engine::addDisruptorSubscriber()`,
`subscribeMsg`, `poll(batch)`), so a node can move from a Disruptor to a ConflatedDisruptor by changing the config.

The latest message of each name and symbol is in a cell of a [last value cache](../util.md#lastvaluecache). Each
subscriber has its own queue of keys (name, symbol) and a flag per key. A publisher replaces the message in its cell,
then, for each subscriber of the name, sets the flag and queues the key only if the flag was not set: a key is at most
once in a queue, so a queue never fills, and the publisher never waits, however slow a subscriber is. The subscriber
takes a key out of the queue, then clears its flag, and reads the cell: a handler may publish into the node on its own
thread, and the queue still holds each key once at most. Keys come in the order their symbols got a message that the
subscriber hasn't read yet, and the cell gives its latest message: across symbols, messages may come out of the order
they were published in, and the last one published is not always the last one handled. Nothing is locked: one thread
publishes a message name, so the cells need no lock, and the flags are atomic exchanges.

Messages of symbols outside the table share one cell per name. The start fails as for a Disruptor node: no message name
matches, or no subscriber (unless it is in [shared memory](shm.md#conflated-rings), where other processes read it).
The node has no `capacity` (a queue holds every key) and no `fullDisruptorReport` (it is never full). Its log:

```
INFO  prices  conflated disruptor prices (main, 10000 symbols, 2 copies): messages Quotes; subscribers strategy, risk
```

## LVC node

```yaml
symbols:
  - type: main
    capacity: 10000
nodes:
  - type: LVC
    name: prices
    params:
      symbols: main                  # the symbol type: the capacity of its table is the number of cells
      messages: [Quotes, "/Status.*/"]
      copies: 2                      # copies of each cell, 1 to 4 (default 2)
      shm: false                     # true: the cells in shared memory, see shm.md
      # from: { instance: md, node: prices }  # or read the LVC node of another instance, see shm.md
```

Like the Disruptor node, the LVC node subscribes to the message names that match `messages` when they get their first
publisher. Each message published replaces the cell of its symbol, on the thread of its publisher. A message for a
symbol outside the table is dropped.

A node reads one message name with a subscriber, which it gets in its constructor or `init()`. The engine finds the
LVC node whose `messages` match the name:

```cpp
#include <native/engine/LvcNode.hpp>

void init() override { _quotes = engine().addLvcSubscriber<StockSym>(this, "Quotes"); }

void onTimer() {
  QuoteMsg quote;
  LvcReadStatus status;
  uint64_t version = _quotes.get(symbol, quote, &status);
  if (status == LvcReadStatus::Unset) {
    return; // no quote for this symbol yet
  }
  if (version != _lastVersion) { ... }   // or _quotes.version(symbol), without copying
}
```

`get()` copies the latest message of the symbol into `quote` and returns its version, which increases with each
message of the symbol: 0, and status `Unset`, when nothing was published. A vector message is read with
`read(symbol, buffer, capacity)` into a buffer of `valueSize()` bytes, aligned to 8: the record in the version of the
message name, its arrays compacted.

A reader never waits for a publisher and never writes shared memory, so readers don't slow each other or the
publishers. The publisher may write the cell while the reader copies it, so the copy is checked: the reader reads the
version of the cell copy before and after it copies, and copies again if it changed. The message is only valid once
`get()` returns, never during the copy. With 2 or more copies, a publisher writes the copy that readers are not
reading, so a reader copies again only when more than `copies - 1` messages of the symbol come during one copy.

The copy goes 8 bytes at a time with atomic loads instead of `std::memcpy`: on x86 they are the same plain loads, on
arm64 `ldar`. A `memcpy` of memory that another thread writes is a data race for the C++ memory model, which the
compiler may break and ThreadSanitizer reports; the atomic copy gives the same result without it.

The start fails if no message name with a publisher matches `messages`, if no node reads from the LVC node (unless it
is in [shared memory](shm.md), `shm: true`, where other processes read it), or if a node reads a name it doesn't keep.
A cell holds the largest message, with the capacities of its arrays. With publishers on several threads, each cell has
a `SpinMutex` that they take while they write; with one, nothing is locked. The log shows what it keeps:

```
INFO  prices  lvc prices (symbols main, 10000 cells, 2 copies): Quotes published by feed, read by strategy, risk
```

### Cycle cache

A calculation that runs in cycles (a round of a busy loop, one run of a timer) may read a symbol in several places. An
`LvcCycleCache` made of the subscriber gives it one message per symbol and cycle, and one read of the LVC:

```cpp
void init() override { _quotes = LvcCycleCache(engine().addLvcSubscriber<StockSym>(this, "Quotes")); }

void onCycle() {
  auto cycle = _quotes.begin();                           // the cycle ends with this guard
  const QuoteMsg &eur = cycle.get<QuoteMsg>(eurusd);      // reads the LVC
  ...
  const QuoteMsg &again = cycle.get<QuoteMsg>(eurusd);    // the same message, from this thread's memory
  if (cycle.changed(gbpusd)) { ... }                      // newer than in the last cycle that read it
}
```

It works as the [LvcCycleCache of a LastValueCache](../util.md#lvccyclecache): the first read of a symbol in a cycle
copies its message only if its version changed since the cycle cache last read it, and the next reads return that
copy. `get<T>()` takes the types that `get()` takes and returns zeros (status `Unset`) for a symbol without a message;
`get(symbol)` returns the record of a vector message, its arrays compacted, with its size and version. A second
`begin()` while a cycle is open throws, as does a `begin()` before the start. One thread uses it; it holds a copy of
each symbol, `capacity * (32 + valueSize rounded up to 8)` bytes.

With `from` it reads the cells of the run of the other instance that ran at `begin()`. When that instance runs again,
its versions start from 1 again: the next cycle copies every symbol again, and `changed()` is true for each symbol
that has a message. A cycle that reads each of 16 symbols 4 times takes about 160-185 ns, against 490-1050 ns for
direct `get()` calls ([benchmarks](../benchmarks.md#engine-cycle-cache)).

## Status

Done: the threads of the engine, and the Disruptor, ThrottleDisruptor, ConflatedDisruptor and LVC nodes, in shared
memory too (the Disruptor, ConflatedDisruptor and LVC nodes).
