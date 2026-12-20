# Between threads

A [dispatcher](messages.md) calls its subscribers on the thread that publishes. Nodes on other threads (the `thread` of
a node in the config) receive messages through a node of the engine that carries them across: a **Disruptor** node, a
lock-free ring where every subscriber sees every message. They are built on the channels of
[util](../util.md), which work without the engine too.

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

## Status

Done: the Disruptor node. Next: the last value cache node, the throttle, and threads that the engine runs for the
`thread` of the nodes (until then, the application runs the threads and calls `poll()`).
