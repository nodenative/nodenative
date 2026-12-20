# Between threads

A [dispatcher](messages.md) calls its subscribers on the thread that publishes. Nodes on other threads (the `thread` of
a node in the config) receive messages through a node of the engine that carries them across: a **Disruptor** node, a
lock-free ring where every subscriber sees every message, a **ThrottleDisruptor** node, which forwards at most one
message per interval and symbol, or an **LVC** node (last value cache), which keeps the latest
message of each symbol. They are built on the channels of [util](../util.md), which work without the engine too.

## Disruptor node

```yaml
nodes:
  - type: Disruptor
    name: toStrategy
    params:
      capacity: 1024                   # slots in the ring
      messages: [Orders, "/Book.*/"]   # message names, or regular expressions between slashes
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
later in the config), subscribes to the names it wants, and polls it on its thread:

```cpp
#include <native/engine/DisruptorNode.hpp>

class Strategy : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _bus = engine().addDisruptorSubscriber(this, "toStrategy");
    _bus.subscribeMsg<OrderMsg, &Strategy::onOrder>("Orders");
    _bus.subscribeMsg<BookMsg, &Strategy::onBook>("BookUS");
  }
  void run() { _bus.poll(); }   // in the loop of its thread
  void onOrder(SymbolId symbol, const OrderMsg &order);
  void onBook(SymbolId symbol, const BookMsg &book);

private:
  DisruptorSubscriber _bus;
};
```

`poll(limit)` takes the messages that are in the ring, at most `limit`, calls the handlers of the names the subscriber
subscribed to, skips the others, and returns how many it took. A handler gets the message in the version of the message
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
number (see [Disruptor](../util.md#disruptor)): with one publishing thread there is no CAS, and with one subscriber too,
the ring is an `SpscRing`. A publisher waits (spins) while the ring is full: the slowest subscriber sets the pace.

The log of the node shows what it carries:

```
INFO  toStrategy  disruptor toStrategy: messages Orders, BookUS; publishers feed; subscribers strategy, 1024 slots of 168 bytes, as an SPSC ring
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
slot. `dropped(name)` counts the messages it dropped.

A ConflatedDisruptor, which keeps the latest message of an interval instead of the first, is planned.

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
```

Like the Disruptor node, the LVC node subscribes to the message names that match `messages` when they get their first
publisher. Each message published replaces the cell of its symbol, on the thread of its publisher. A message for a
symbol outside the table is dropped.

A node reads one message name with a subscriber, which it gets in its constructor or `init()`. The engine finds the
LVC node whose `messages` match the name:

```cpp
#include <native/engine/LvcNode.hpp>

void init() override { _quotes = engine().addLvcSubscriber(this, "Quotes"); }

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

The start fails if no message name with a publisher matches `messages`, if no node reads from the LVC node, or if a
node reads a name it doesn't keep. A cell holds the largest message, with the capacities of its arrays. With publishers
on several threads, each cell has a `SpinMutex` that they take while they write; with one, nothing is locked. The log
shows what it keeps:

```
INFO  prices  lvc prices (symbols main, 10000 cells, 2 copies): Quotes published by feed, read by strategy, risk
```

## Status

Done: the Disruptor, ThrottleDisruptor and LVC nodes. Next: the ConflatedDisruptor, and threads that the engine runs
for the `thread` of the nodes (until then, the application runs the threads and calls `poll()` or `get()`).
