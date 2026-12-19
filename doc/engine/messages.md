# Messages

A message is a [record](records.md) that nodes send to each other: `NN_MSG` or `NN_VMSG` first in the struct, a name
ending with `Msg`.

## Message names

Messages have names. Several names can have the same type: `TradingStatus` and `ConnectionStatus` are both a
`BoolMsg`. One name has one type. Each name has its own `Dispatcher`, which has the type (`id()`, `type()`), the newest
version the registry knows, and the capacities of its arrays:

```cpp
engine.addMessage("TradingStatus", "bool");            // from the config, by the type's text
engine.addMessage<BoolMsg>("ConnectionStatus");        // or with the type
const uint32_t capacities[] = {64, 256};               // levels, trades
engine.addMessage("Book", "md.Book", capacities);
```

The first `addMessage` of a name creates its dispatcher, the next ones return it: the config and every node that
publishes or subscribes the name share it. Another type for the same name is an error. Each call can give capacities,
and each array gets the largest, so a name holds what its largest publisher needs. `start()` refuses an array without
capacity, and `Engine::start()` a name without publisher. The capacities limit the messages of the name: a message with more elements is refused
(`PublishResult::Invalid`).

## Publish and subscribe

A message is published with the symbol it is about, or `UndefinedSymbol`:

```cpp
struct BookNode {
  void onBook(SymbolId symbol, const BookMsg &book);
};

Dispatcher &book = engine.getDispatcher<BookMsg>("Book");
book.subscribe<BookMsg, &BookNode::onBook>(node);
engine.start();

MsgBuffer<BookMsg> msg(64, 256);
// ... fill it
book.publish(aapl, *msg);
```

- Subscribers and publishers are added before `start()`, which checks the versions and allocates everything. A node
  adds them in its constructor or `init()`: once the engine started, it fails the start.
- A name has the version of the config, or the newest registered. A publisher or subscriber of a newer version is
  refused: the config says which version is exchanged, e.g. with other processes, and a newer node would read fields
  that nobody sets. Older ones are fine.
  `publish()` doesn't allocate.
- A subscriber of the same thread is called directly, before `publish()` returns.
- A handler is a function pointer and a context. `subscribe<T, &Node::method>(node)` and `subscribe<T>(callable)`
  generate it.
- The dispatcher keeps its publishers and subscribers, with the node of each and its version: `publishers()`,
  `subscribers()`, `describe()`. A node subscribes and publishes with `subscribeMsg` and `registerMsg`, which give the
  dispatcher the node (see [Nodes](nodes.md)).
- `publish()` returns a `PublishResult`: `Ok`, `WrongType` (a struct that is not the dispatcher's version), `Invalid`,
  `TooDeep` or `NotStarted`. It doesn't throw.

## Versions

A dispatcher publishes in the version it was created with. A node built with another version gets a `Publisher`:

```cpp
Publisher old = book.publisher<BookV0Msg>();
old.publish(aapl, *oldMsg);
```

Each subscriber gets the message in its own version:

- the publisher's version is the same or newer: the pointer as it is, without copy;
- older: a copy with the new fields 0, in memory allocated by `start()`. A handler that publishes again gets its own
  memory, up to 4 levels deep.

## Cost

Intel i9-9980HK, one subscriber:

| | Time | Allocations |
|---|---|---|
| `publish(symbol, msg)` | 5.4 ns | 0 |
| a v1 message to a v2 subscriber (copy) | 13.6 ns | 0 |
| a book with 10 levels to a v1 and a v2 subscriber | 91 ns | 0 |

## Between threads (next)

A subscriber on another thread will get a copy through a ring buffer per pair of threads, allocated at startup from the
capacities of the name. The arrays are compacted in the copy. The other thread is woken only when its ring goes from
empty to not empty.
