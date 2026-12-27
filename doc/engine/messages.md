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
book.subscribe<BookMsg, StockSym, &BookNode::onBook>(node);
engine.start();

MsgBuffer<BookMsg> msg(64, 256);
// ... fill it
book.publish(aapl, *msg);
```

- Subscribers and publishers are added before `start()`, which checks the versions and the symbols, and allocates
  everything. A node adds them in its constructor or `init()`: once the engine started, it fails the start.
- Each names the symbol type of the messages (`StockSym`), or `NoSymbol` for messages about no symbol: they must name
  one table, any of its levels and versions, or all `NoSymbol` ([Symbols of a message](nodes.md#symbols-of-a-message)).
- A name has the version of the config, or the newest registered. A publisher or subscriber of a newer version is
  refused: the config says which version is exchanged, e.g. with other processes, and a newer node would read fields
  that nobody sets. Older ones are fine.
  `publish()` doesn't allocate.
- A subscriber of the same thread is called directly, before `publish()` returns.
- A handler is a function pointer and a context. `subscribe<T, S, &Node::method>(node)` and `subscribe<T, S>(callable)`
  generate it. The method or the callable takes the symbol as a `SymbolId`, or as `S::Id` (`StockSym::Id`): the thunk
  makes the one it takes. `subscribe<T, S>(callable)` keeps a pointer to the callable, not a copy: it must outlive the
  dispatcher. See [Why not std::function](#why-not-stdfunction).
- The dispatcher keeps its publishers and subscribers, with the node of each and its version: `publishers()`,
  `subscribers()`, `describe()`. A node subscribes and publishes with `subscribeMsg` and `registerMsg`, which give the
  dispatcher the node (see [Nodes](nodes.md)).
- `publish()` returns a `PublishResult`: `Ok`, `WrongType` (a struct that is not the dispatcher's version), `Invalid`,
  `TooDeep` or `NotStarted`. It doesn't throw.
- `book.publisher<BookMsg, StockSym>()` gives a `MsgPublisher<BookMsg, StockSym>`, whose `publish()` takes a `BookMsg`
  and a `StockSym::Id`, checked by the compiler ([Symbols of a message](nodes.md#symbols-of-a-message)).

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
- The call is faster: 1.2 to 2.1 ns against 1.7 to 3.0 ns, for 1, 4 and 16 subscribers, at `-O2` and `-O3 -flto`
  ([benchmarks](../benchmarks.md#the-call-of-a-subscriber)).

The cost: `subscribe<T, S>(callable)` doesn't own the callable. Keep it in the node, which lives as long as the engine.

## Versions

A dispatcher publishes in the version it was created with. A node built with another version gets a `Publisher`:

```cpp
Publisher old = book.publisher<BookV0Msg, StockSym>();
old.publish(aapl, *oldMsg);
```

Each subscriber gets the message in its own version:

- the publisher's version is the same or newer: the pointer as it is, without copy;
- older: a copy whose new fields get their defaults, in memory allocated by `start()`, then the `upgrade()` of the
  subscriber's struct if it has one. A handler that publishes again gets its own memory, up to 4 levels deep.

A subscriber may not be newer than a publisher of its process: when both are built with their structs (the templates
`registerMsg<T, S>`, `subscribeMsg<T, S, ...>`), the start fails, since the publisher would never set the new fields:

```
message Orders: subscriber risk reads trading.Order version 2 (32 bytes), newer than publisher feed, trading.Order
version 1 (24 bytes): nothing would set its new fields
```

Older messages come from other processes, through the nodes that bridge them (network, shared memory and PostgreSQL
subscribers, MsgPublisher), and the nodes that carry messages for others (Disruptor, LVC, network and PostgreSQL
publishers, MsgPrinter) take them in the version of the name. These use the forms with a `MsgInfo`, and get the older
messages converted. The version of the name is the newest one the process knows: the slots of a ring and the cells of an
LVC have its size, so the readers of a Disruptor or an LVC of the process are never newer than what they read. An LVC
with `from:` reads the cells of another instance: older ones are converted at each read ([shm](shm.md)).

A field that the older version doesn't have gets its default: the member initializer of the newer struct, 0 for a field
without one, and `UndefinedSymbol` for a [symbol ID field](symbols.md). The fields of the elements of an array too.
`RecordInfo::defaults` keeps a `T{}` for this, which the conversion copies the new fields from. `upgrade()` is optional,
for what a default can't say, such as a field computed from the older ones. It runs after the copy, with the version
of the message, the arrays in place:

```cpp
struct OrderV2Msg {
  NN_MSG("trading.Order", 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags = DefaultFlags; // new in version 2: a converted version 1 message gets DefaultFlags
  uint32_t _pad1;
  int64_t notional; // new in version 2
  void upgrade(uint32_t fromVersion) { notional = price * int64_t(qty); } // a version 1 message, converted
};
```

The defaults are those of the reader's version, as `upgrade()` is. A message that the engine makes has them too
(`MsgBuffer`, `push()`, JSON, rows: [records](records.md#versions)). A symbol has none: the fields that its table
hasn't filled yet stay 0 ([filling the levels](symbols.md#filling-the-levels)).

## Cost

One `publish(symbol, msg)` to one subscriber takes 3.5 ns (`-O3 -flto`), a v1 message to a v2 subscriber 13.5 ns (a
copy, with the defaults of the new fields), 13.8 ns with `upgrade()`, and a book with 10 levels to a v1 and a v2
subscriber 81 ns. None allocates ([benchmarks](../benchmarks.md#publish)).

## Between threads (next)

A subscriber on another thread will get a copy through a ring buffer per pair of threads, allocated at startup from the
capacities of the name. The arrays are compacted in the copy. The other thread is woken only when its ring goes from
empty to not empty.
