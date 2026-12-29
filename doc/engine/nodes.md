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
    subscribeMsg<TradeMsg, StockSym, &BookNode::onTrade>("Trades");
    _book = registerMsg<BookMsg, StockSym>("Book");
  }
  void onTrade(StockSym::Id stock, const TradeMsg &trade) { /* ... _book.publish(stock, book) */ }

private:
  uint64_t _depth = 0;
  MsgPublisher<BookMsg, StockSym> _book;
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
  _book = registerMsg<BookMsg, StockSym>(publishName("book"));                             // required in the config
  subscribeMsg<TradeMsg, StockSym, &BookNode::onTrade>(subscribeName("trades", "Trades")); // with a default name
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

`registerMsg<T, S>(name, capacities)` returns the node's `MsgPublisher<T, S>` for a message name, and
`subscribeMsg<T, S, &Node::method>(name)` calls a method of the node for each message (`subscribeMsg<T, S>(name, f)`
calls a function object). `S` is the [symbol type](symbols.md) of the messages, see below. Both go through
`Engine::addMessage`: the first node of a name creates the name, whether it publishes or subscribes, and the next nodes
share it. A node that publishes a vector message gives the capacities it needs, e.g.
`registerMsg<BookMsg, StockSym>("Book", {64, 256})`, and the name gets the largest.

The dispatcher of the name keeps the node as one of its publishers or subscribers, with the version it uses:
`dispatcher.publishers()`, `dispatcher.subscribers()`. `engine.describeMessages()` shows the graph:

```
Book (md.Book v2): published by bookUS, bookEU; subscribed by risk v1
Trades (md.Trade v1): published by feed; subscribed by bookUS, bookEU
```

## Symbols of a message

A message comes with the `SymbolId` of the symbol it is about, an index in a [symbol table](symbols.md). Each publisher
and subscriber names the symbol type, so that the IDs mean the same symbols for all: `registerMsg<BookMsg, StockSym>`.
`NoSymbol` is for a message about no symbol, whose `SymbolId` is `UndefinedSymbol` or a number of its own:
`registerMsg<StatusMsg, NoSymbol>`.

The compiler checks the symbols a node publishes: `MsgPublisher<BookMsg, StockSym>::publish()` takes a `BookMsg` and a
`StockSym::Id`, the ID of a symbol of that table ([symbol ID fields](symbols.md)). A `SymbolId`, the ID of another
table, or of a level of this one (`MainSymbol::Id`), doesn't compile: a `SymbolId` from `getIndex()` is made an ID
explicitly, `StockSym::Id(stocks.getIndex(stock))`. About `NoSymbol`, `publish()` takes any number, or none for
`UndefinedSymbol`. It costs what the `Publisher` it derives from costs: the same instructions
([benchmarks](../benchmarks.md#typed-publishers)). Kept as a `Publisher`, it takes any `SymbolId` and any struct, as
before. A handler takes the symbol as a `SymbolId`, or as `S::Id`: `void onTrade(StockSym::Id stock, const TradeMsg
&trade)`, for `subscribeMsg` and for the readers of a [Disruptor node](threads.md).

The start checks each message name, after `init`, and fails with every name whose nodes don't fit together:

- The symbol types of a name are levels of one hierarchy, any version: a publisher of `StockSym` and a subscriber of
  `MainSymbol`, its parent, fit; `StockSym` and `OrderSym`, neither the parent of the other, don't. A level or a
  version is only how a node reads the symbols: an ID is the same symbol in all of them.
- The most derived type has one table, its own or the only table derived from it. A type that has a table of its own,
  and a node that holds a table (from its config), name that one: with the tables `main` and `equity.Stock`, a
  subscriber of `MainSymbol` reads `main`, and doesn't fit a publisher of `StockSym`.
- A name is about symbols or about none: `NoSymbol` and a symbol type don't fit.

```
the publishers, subscribers and readers of these messages name symbols that don't fit together, one table (any of its
levels and versions) or NoSymbol:
  Book: equity.Stock for publisher feed; equity.Order for subscriber risk
  Status: none for publisher venue; main for reader dashboard
```

Readers name their symbols too: `reader.subscribeMsg<QuoteMsg, StockSym, &Strategy::onQuote>("Quotes")` on a
[Disruptor](threads.md), `addLvcSubscriber<StockSym>(this, "Quotes")` on an LVC. The nodes of the config that carry or
bridge many names take the table of their `symbols` param, and also the names about no symbol, whose messages share a
key (Disruptor kinds, LVC, network, shared memory, PostgreSQL, MsgPrinter, the HTTP plugins); without `symbols` they
take any. An entry of `messages` in the config can name the type too, `{name: Book, type: md.Book, symbols:
equity.Stock}`, or `symbols: none`.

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
    dispatcher.subscribe(dispatcher.info(), MsgSymbols::any(), &forward, this, this);
  }
}
```

## Phases

The engine calls each phase on every node before the next phase, in the order of the config. A node with a `thread`
gets its phases on that [thread of the engine](threads.md#threads) (`engineThread()`), the others on the thread that
calls `start()` and `stop()`; the engine waits for each phase before the next node's:

- `start()`: `init` (subscribe, get publishers, read params), then the checks that every message name has a publisher
  and that its symbols fit together, the dispatchers start, `preStartReceive`, `startReceive`, `preStartPublish`,
  `startPublish`.
- `stop()`, in the reverse order of the nodes: `preStopPublish`, `stopPublish`, `preStopReceive`, `stopReceive`.

So every node receives before any node publishes, and no node publishes once one stops receiving. Subscribers and
publishers are added in the constructor of the node or in `init`: once the engine started, `registerMsg` and
`subscribeMsg` throw, and the start fails. A node that uses a newer version of a message or symbol type than the config
fails the start too, and so does a subscriber newer than a publisher of the process ([versions](messages.md#versions)).
The phases are not on the hot path: they are virtual functions, and all do nothing by default.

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

Once started, a node that can't go on calls `engine().fail(*this, why)`, from any thread: the engine keeps the first
error (`failure()`: `node NAME: why`), logs it, and calls the callback that its owner gave to `onFail()` before the
start, once. The engine doesn't stop itself, since `stop()` waits for the threads, the node's own among them: its owner
does, as the main does ([config](config.md#the-main)). Meanwhile the engine runs, and the node goes on as it can.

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
