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
  generate it. `subscribe<T>(callable)` keeps a pointer to the callable, not a copy: it must outlive the dispatcher.
  See [Why not std::function](#why-not-stdfunction).
- The dispatcher keeps its publishers and subscribers, with the node of each and its version: `publishers()`,
  `subscribers()`, `describe()`. A node subscribes and publishes with `subscribeMsg` and `registerMsg`, which give the
  dispatcher the node (see [Nodes](nodes.md)).
- `publish()` returns a `PublishResult`: `Ok`, `WrongType` (a struct that is not the dispatcher's version), `Invalid`,
  `TooDeep` or `NotStarted`. It doesn't throw.

## Why not std::function

A subscription is `{Handler handler; void *context;}`, where `Handler` is
`void (*)(void *context, SymbolId symbol, const void *msg)`. The `subscribe` templates generate the function, a thunk
that casts the context and the message and calls the method or the callable. `std::function` would do the same job. The function pointer is chosen because:

- It takes 16 bytes. `std::function` takes 32 (libstdc++) or 48 (libc++): a cache line holds 4 subscriptions instead
  of 1 or 2, and `publish()` reads them all.
- It never allocates. `std::function` copies the callable, on the heap when it is larger than its buffer (16 bytes in
  libstdc++, 24 in libc++), e.g. a lambda that captures three pointers.
- It is plain data: copied with the subscription table, without a destructor or a call through a manager.
- The call never throws. An empty `std::function` throws `bad_function_call`, so its call has that check and that
  path.
- It is the same on every standard library: size and cost don't change with the platform.
- The call is faster. [`samples/handler_benchmark.cpp`](../../samples/handler_benchmark.cpp) calls 1, 4 and 16
  subscribers like `publish()` does, on an i9-9980HK:

| | Subscription | `std::function` |
|---|---|---|
| Size | 16 bytes | 48 (libc++), 32 (libstdc++) |
| Allocations, a callable of 40 bytes | 0 | 1 |
| Call, macOS, clang, libc++ (`-O2` and `-O3 -flto`) | 1.2 to 2.1 ns | 1.7 to 3.0 ns |
| Call, Linux, GCC 14, libstdc++ (in Docker, indicative) | 1.2 to 2.0 ns | 1.6 to 2.9 ns |

The pointer is faster by 0.2 to 0.9 ns per call in every case but one: with GCC, a method and 16 subscribers, the
place of the loop in the code decides which one wins (2.0 against 1.6 ns at `-O2`; 1.22 against 1.33 ns with
`-falign-loops=64`). Raw results: `samples/benchmark_results/2026-12-22-handler-i9-9980HK-macos.txt`.

The cost: `subscribe<T>(callable)` doesn't own the callable. Keep it in the node, which lives as long as the engine.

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
