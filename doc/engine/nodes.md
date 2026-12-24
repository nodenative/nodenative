# Nodes

A node is a part of an application: a feed handler, an order book, a risk check. The engine creates the nodes the
config lists, and nodes talk to each other only with [messages](messages.md).

## Writing a node

A node derives from `NodeBase` and is registered with `NN_REGISTER_NODE` in its `.cpp`:

```cpp
#include <native/engine/Node.hpp>

class BookNode : public native::engine::NodeBase {
public:
  using NodeBase::NodeBase; // BookNode(Engine &engine, const NodeConfig &config)

  void init() override {
    _depth = params()["depth"].asUnsigned(1000); // from 0 to 1000
    subscribeMsg<TradeMsg, &BookNode::onTrade>("Trades");
    _book = registerMsg<BookMsg>("Book");
  }
  void onTrade(SymbolId symbol, const TradeMsg &trade) { /* ... _book.publish(symbol, book) */ }

private:
  uint64_t _depth = 0;
  Publisher _book;
};

NN_REGISTER_NODE(BookNode)
```

`NN_REGISTER_NODE(T)` registers the type under the text of `T`, the `type` of the config. Without a factory the engine
creates the node with its constructor `T(Engine&, const NodeConfig&)`. A factory can do more, e.g. choose a class from
the params:

```cpp
std::unique_ptr<NodeBase> createBookNode(Engine &engine, const NodeConfig &config);
NN_REGISTER_NODE(BookNode, &createBookNode)
```

## Several nodes of one type

Each node has a name, unique in the engine. Without `name` in the config the name is the type, so a second node of a
type needs a name:

```yaml
nodes:
  - { name: bookUS, type: BookNode, params: { depth: 64 } }
  - { name: bookEU, type: BookNode, params: { depth: 20 } }
  - { type: RiskNode, enabled: false }   # not created; its type is still checked
```

`NodeBase` gives `name()`, `type()`, `thread()`, `params()`, `config()` (the whole entry), `engine()` and `logger()`, a
[logger](../logging.md) with the node's name: `NN_LOG_INFO(logger(), "{} levels", count)`. The
`ConfigValue` getters (`asString()`, `asUnsigned(max)`...) throw a `ConfigError` with the file and line of the value.

## Message names by role

A node type doesn't write the names of its messages: it asks the config for the name of each of its roles, so that
nodes of one type can publish and subscribe different names:

```cpp
void init() override {
  _book = registerMsg<BookMsg>(publishName("book"));                           // required in the config
  subscribeMsg<TradeMsg, &BookNode::onTrade>(subscribeName("trades", "Trades")); // with a default name
}
```

```yaml
nodes:
  - { name: bookUS, type: BookNode, publish: { book: BookUS }, subscribe: { trades: TradesUS } }
  - { name: bookEU, type: BookNode, publish: { book: BookEU } }   # trades: Trades, the default
```

A role without a name in the config takes the default; without a default, the start fails with the node, the role and
where to give it. A role of the config that the node never asks for (a typo) fails the start too.

## Publishers and subscribers

`registerMsg<T>(name, capacities)` returns the node's `Publisher` for a message name, and
`subscribeMsg<T, &Node::method>(name)` calls a method of the node for each message (`subscribeMsg<T>(name, f)` calls a
function object). Both go through `Engine::addMessage`: the first node of a name creates the name, whether it publishes
or subscribes, and the next nodes share it. A node that publishes a vector message gives the capacities it needs, e.g.
`registerMsg<BookMsg>("Book", {64, 256})`, and the name gets the largest.

The dispatcher of the name keeps the node as one of its publishers or subscribers, with the version it uses:
`dispatcher.publishers()`, `dispatcher.subscribers()`. `engine.describeMessages()` shows the graph:

```
Book (md.Book v2): published by bookUS, bookEU; subscribed by risk v1
Trades (md.Trade v1): published by feed; subscribed by bookUS, bookEU
```

## New message names

When a message name gets its first publisher (`registerMsg`), the engine calls `onRegisterMsg(Dispatcher &)` on every
node, the publisher included, in the order the names were registered. A node created later hears of the names
registered before it right after its constructor, so every node hears of every name once, whatever the order of the
config. A node may subscribe to the name there, or register other names. It runs on the thread of the node that
registers the name, during its phase: the engine waits for each phase, so the state of the node needs no lock. A
[Disruptor node](threads.md) uses it to subscribe to the names it carries:

```cpp
void onRegisterMsg(Dispatcher &dispatcher) override {
  if (_filter.matches(dispatcher.name())) {
    dispatcher.subscribe(dispatcher.info(), &forward, this, this);
  }
}
```

## Phases

The engine calls each phase on every node before the next phase, in the order of the config. A node with a `thread`
gets its phases on that [thread of the engine](threads.md#threads) (`engineThread()`), the others on the thread that
calls `start()` and `stop()`; the engine waits for each phase before the next node's:

- `start()`: `init` (subscribe, get publishers, read params), then the check that every message name has a publisher,
  the dispatchers start, `preStartReceive`, `startReceive`, `preStartPublish`, `startPublish`.
- `stop()`, in the reverse order of the nodes: `preStopPublish`, `stopPublish`, `preStopReceive`, `stopReceive`.

So every node receives before any node publishes, and no node publishes once one stops receiving. Subscribers and
publishers are added in the constructor of the node or in `init`: once the engine started, `registerMsg` and
`subscribeMsg` throw, and the start fails. A node that uses a newer version of a message or symbol type than the config
fails the start too. The phases are not on the hot path: they
are virtual functions, and all do nothing by default.

After `init`, a message name without publisher fails the start, with every such name and its subscribers:

```
no publisher for these messages:
  TradingStatus (bool v1): subscribed by risk
```

If a phase throws, `start()` stops the nodes and throws a `std::runtime_error` such as `node bookUS, init: message Book
has type md.Book, not md.Trade`, with the error of the node nested. Each node then gets the stop phases of the sides
(receive, publish) whose `preStart` phase it was called with, so a stop phase must accept a side that only partly
started. `stop()` runs every stop phase even if one throws, then throws the first error; the destructor of the engine
stops it too.

## MsgPrinter: logging messages

A `MsgPrinter` node logs every message of the names that match `messages`, one line each, in the
[text form](records.md#fields-and-text-forms) of its type (`NN_FIELDS`):

```yaml
nodes:
  - type: MsgPrinter
    name: watch
    params:
      messages: [VenueStatus, "/Book.*/"]  # message names, or regular expressions between slashes
      format: pretty                       # optional: pretty (default) or json
      symbols: main                        # optional: the symbol table of the messages, to log symbols by name
```

```
INFO  watch  msg printer watch: VenueStatus, BookUS (pretty)
INFO  watch  VenueStatus XLON: sample.Status{up: 1}
INFO  watch  BookUS AAPL: md.Book{instrumentId: 0, seq: 9, levels: [{price: 100, qty: 5}], trades: []}
```

It subscribes to the names when they get their first publisher ([`onRegisterMsg`](#new-message-names)), so the order
of the config doesn't matter, and the start fails if no name matches. The symbol is the name of a `MainSymbol` (or of
a type derived from it), the JSON of the fields that tell apart the symbols of another type (its identity level, which
doesn't change), `#index` without `symbols` or outside the table, and `-` without symbol. A type without `NN_FIELDS`
is logged with its size only, and a warning at the start.

The message is formatted on the thread that publishes it, which allocates: a node to debug and watch, not for the hot
path. The level of the node's logger turns it off, e.g. `logging: { levels: { watch: warning } }`
(see [logging](../logging.md)): then nothing is formatted.

## Status

Done: `NodeBase`, `NN_REGISTER_NODE`, names, params, phases on the thread of each node, errors. Planned: the `publish`
and `subscribe` lists of the config, which the engine will check against what the node does in `init`.
