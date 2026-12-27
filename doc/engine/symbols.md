# Symbols

A symbol is a [record](records.md) kept for the whole run, e.g. an instrument or a venue: `NN_SYM` or `NN_VSYM` first
in the struct. It has `hash()` and `operator==` on the fields that tell symbols apart. A message carries the ID of its
symbol, and its publishers and subscribers name the symbol type: `registerMsg<BookMsg, StockSym>` (see
[Symbols of a message](nodes.md#symbols-of-a-message)).

## Base and derived symbols

A symbol type adds attributes to its parent, which is its first field, named `h`. A base symbol has no `h`.
nodenative has a base, `MainSymbol`: a name of up to 64 characters, which tells symbols apart. Applications derive their
symbols from it, or write other bases, and derive on several levels:

```cpp
struct StockSym {
  NN_SYM("equity.Stock", 1)
  native::engine::MainSymbol h;         // the parent, first
  uint32_t currency;
  uint32_t lotSize;
};

struct OptionSym {
  NN_SYM("equity.Option", 1)
  StockSym h;                            // a third level
  int64_t strike;
};
NN_REGISTER_SYM(OptionSym)             // also registers StockSym and MainSymbol
```

- The parent is a field and not a base class. A struct with a base class is still trivially copyable, but not standard
  layout when both have fields: then C++ doesn't promise that the base is at offset 0, nor `offsetof()`. With `h` first,
  a pointer to an `OptionSym` is a pointer to its `StockSym` and to its `MainSymbol`.
- A type without `hash()` and `operator==` has those of its parent: here, the name. A type that has them looks at the
  same fields in every version.
- `MainSymbol::of("AAPL")` throws `std::length_error` for a name of more than 64 characters; `setName()` returns false.
  A name of 64 characters has no 0 at the end: read it with `nameView()`.
- Only one type of a hierarchy declares arrays (`NN_VSYM`, after `h`); its derived types have them through `h`. A vector
  symbol with its own `operator==` must not compare the descriptors: they differ between the table and the struct given
  to `getIndex()`.
- A parent's layout is fixed for its derived types: the versions of a derived type all have the same version of the
  parent, because a larger parent would move their fields. A parent's new version needs new derived types; the registry
  refuses the conflict.

```cpp
struct VenueSym {                        // a base of the application
  NN_SYM("venue", 1)
  char mic[8];

  uint64_t hash() const { return native::engine::hashText(mic); }
  bool operator==(const VenueSym &other) const { return std::strncmp(mic, other.mic, sizeof(mic)) == 0; }
};
```

## Tables

The config activates a symbol type with a capacity, the number of symbols, and for a vector symbol `maxDims`, the
capacities of the arrays of each symbol:

```cpp
const uint32_t maxDims[] = {100, 20, 40};      // listings, sessions, aliases
engine.addSymbolTable("equity.Stock", 5000, maxDims);
```

The engine allocates the table once: capacity slots of `requiredSize(maxDims)` bytes, and a hash index.

The config activates a base or a derived type. A table can be seen as its type or as any of its parents:

```cpp
engine.addSymbolTable("equity.Option", 5000);
SymbolTable<OptionSym> options = engine.getSymbolTable<OptionSym>();
SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();   // the same table: a node that only needs names
```

`getSymbolTable<MainSymbol>()` takes the table of `MainSymbol` itself if the config has one, otherwise the only table
derived from it; two derived tables are an error that asks for their types. A view by a parent that tells symbols apart
with other fields than the table's type is refused: its `getIndex()` would not find the table's symbols.

The config can fill a symbol table from a table of reference data, a symbol per row (`table: venues`), see
[tables.md](tables.md).

## getIndex

```cpp
SymbolId aapl = options.getIndex(OptionSym{.h = {.h = MainSymbol::of("AAPL 150C")}, .strike = 150});
names.getIndex(MainSymbol::of("AAPL 150C"));                          // the same ID: the same name
const OptionSym &option = options.at(aapl);
SymbolId other = names.find(MainSymbol::of("MSFT"));                  // UndefinedSymbol if not there
```

- `getIndex()` copies the fields into the table and places the arrays with the capacities of the config; fill them
  with `at(id)`. A view by a parent leaves the fields of the derived types 0. It doesn't allocate.
- The fields of each level are filled once, by the first `getIndex()` that has them (see below).
- `SymbolId` is a `uint64_t` counted from 0. `UndefinedSymbol` (`std::numeric_limits<uint64_t>::max()`) means no
  symbol; `getIndex()` returns it when the table is full.
- A symbol field added to a message in a new version is 0 for older senders, which is a real symbol: give such a field
  its own "set" flag.
- Any thread can add symbols and look them up. Looking up a symbol that is there (`find()`, or `getIndex()` of a known
  one) takes no lock: the index never grows and never loses an entry, and an entry gets its ID only after its symbol
  is written. Adding a new symbol takes a `SpinMutex` that only the threads adding symbols wait for. A thread that
  gets an ID from another can read the symbol with `at()`. Fill the arrays of a new symbol on the thread that added
  it, before it gives the ID to others.

## Filling the levels

Nodes know a symbol at different levels: a feed that only has names adds `AAPL 150C` through the `MainSymbol` view, a
node that knows stocks gives its currency and lot size, an option pricer its strike. They get the same ID, and each
fills the fields of its level:

```cpp
SymbolId id = names.getIndex(MainSymbol::of("AAPL 150C"));            // the feed: the name only
stocks.filled(id);                                                    // false: currency and lotSize are 0
stocks.getIndex(StockSym{.h = MainSymbol::of("AAPL 150C"), .currency = 840, .lotSize = 100});   // the same id
options.getIndex(OptionSym{.h = {.h = MainSymbol::of("AAPL 150C")}, .strike = 150});            // the same id
options.at(id).h.currency;                                            // 840: the stock's fields stay
```

- A parent is the first field `h`, and a version adds fields at the end: each level, and each newer version, is a
  longer start of the struct. The table keeps for each symbol the bytes that keys filled (`store().filled(id)`).
  `getIndex()` with a longer key fills the rest, once: a later key with other values keeps the first ones. The arrays
  are not filled this way: the thread that added the symbol fills them.
- Two nodes that disagree on a symbol learn it: a key with other values for fields already filled logs a warning,
  once per symbol and key size, on the logger `symbols`, and counts in `store().kept()`:
  `symbol AAPL of equity.Option: a key of equity.Stock has other values for currency, filled already: the first values
  stay`. Only the fields after the type of the identity are compared: put attributes in a derived level, not in the
  type that tells symbols apart. A key that is only the identity (a name) has nothing to compare and pays nothing.
  Padding and the bytes after the end of a text are not values, but build keys value-initialized (`StockSym{...}`): a
  key whose padding differs is compared field by field at each `getIndex()`. A symbol from another process is
  compared the same way. A key of a derived level pays a compare of its bytes after the identity, a few ns: see
  [benchmarks](../benchmarks.md#symbol-tables).
- `filled(id)` of a view is true when the fields of its type are filled. Until then they read 0, and the first
  `getIndex()` of their level may write them while another thread reads them through `at(id)`: a data race. Read them
  once `filled(id)` is true, or after a `getIndex()` of the view on the same thread, or take a copy with `read(id)`:
  the levels filled, the others 0, from any thread at any time. The copy has no arrays (read them with `at(id)`).
  Write a level's fields with `getIndex()` of that level, not through `at(id)`: the first `getIndex()` of the level
  writes over them.
- `getIndex()` of a known symbol with a key no longer than every symbol filled looks no further: a table whose nodes
  all add at one level pays nothing. Otherwise it loads the filled size of the symbol, and a fill takes the
  `SpinMutex` of the adds. `find()` fills nothing.
- A symbol that comes from another process (network, shared memory) fills what its record has: the fields of an older
  version are not filled, and a later key fills them.

## Versions

A table has the version of the config (`version:`), or the newest registered in the process.
`getSymbolTable<T>()` accepts an older `T`, of the type or of a parent: it reads the symbols as they are, and
`getIndex()` leaves the newer fields 0. A `T` newer than the table is refused with `std::logic_error`, which fails the
start when a node asks in its constructor or `init()`.

## A symbol in a field: SymbolIdOf

A message can name a symbol of another table without carrying its fields: an order names the parameters it was sent
with, kept once in their own table.

```cpp
struct RiskFlowSym {
  NN_SYM("risk.Flow", 1)
  native::engine::MainSymbol h;
  int64_t maxQty;
  char book[16];
  NN_FIELDS(RiskFlowSym, h, maxQty, book)
};
struct OrderRequestMsg {
  NN_MSG("trading.OrderRequest", 1)
  uint64_t orderId;
  RiskFlowSym::Id riskFlow;
  NN_FIELDS(OrderRequestMsg, orderId, riskFlow)
};

request.riskFlow = flows.getIndex(flow);
if (const RiskFlowSym *flow = flows.get(request.riskFlow.id)) { ... }   // nullptr for UndefinedSymbol
```

- `RiskFlowSym::Id` is `SymbolIdOf<RiskFlowSym>`, which `NN_FIELDS` declares: 8 bytes, the ID of the symbol. It is made
  from a `SymbolId` (`RiskFlowSym::Id(id)`) or assigned one, and compared with another of its type, but doesn't convert
  to a `SymbolId`: read `id`. `field = {}` sets it back to the default, `UndefinedSymbol`; a record made from bytes has
  their value, as its other fields. A field that a message made by the engine doesn't set gets its default,
  `UndefinedSymbol`, not the ID 0 of another symbol: a field that an older version of the message doesn't have, when
  it is converted ([versions](messages.md#versions)), or a key that a JSON text doesn't have. A symbol has no defaults,
  its fields are 0 until its table fills them: a row of a table or of PostgreSQL gives `UndefinedSymbol` for a null
  cell, a JSON text 0 for a key it doesn't have. Its `upgrade()` may set it: from the network and
  shared memory, it sees the local IDs in the fields that the older version has. A symbol that names its own table
  writes `SymbolIdOf<T>`, since `T::Id` is declared after its fields.
- The symbol is in the table of `T`, or in the only table of a type derived from `T`, as for `getSymbolTable<T>()`. Its
  fields are filled once ([filling the levels](#filling-the-levels)): other parameters are another symbol, and the
  messages sent before keep naming the first one.
- In the text forms (`RecordText.hpp`: JSON, CSV, pretty print) it is the text of the symbol, its name (or its ID, in a
  table told apart by another type than `MainSymbol`), when they have the tables of the engine, `engine.symbolTables()`.
  The HTTP plugins, MsgPrinter, PgSubscriber and the symbols of the config's tables pass them. Read back, a name is
  looked up, never added; a number is an ID. Without the tables, `ToJson()` and the others write the ID.
  `UndefinedSymbol` is `null` in JSON, an empty cell in a CSV, NULL in PostgreSQL.
- PgPublisher writes the name, and the fields of the symbol that its `columns` name, such as `riskFlow.maxQty` or
  `riskFlow.limits[].qty` ([PostgreSQL](postgresql.md#paths-symbols-and-arrays)).
- An ID is one of its process. Network nodes with `symbols` send the symbols that the fields name, and the subscriber
  writes its own IDs there, in the messages and in the symbols that name symbols
  ([network](network.md#symbol-id-fields)).
  So does a ShmSubscriber with `symbols` ([shared memory](shm.md#subscribing-from-another-instance)), and an LVC with
  `from` at each read that copies a message, without adding symbols
  ([shared memory](shm.md#reading-the-lvc-of-another-instance)).

## Changes of a table: SymbolPublisher

A `SymbolPublisher` node publishes the symbols of a table as messages, for the nodes that keep them elsewhere: a
PgPublisher with `mode: latest` keeps a table of the database with a row for each symbol
([PostgreSQL](postgresql.md#publisher)), an HttpServer's MsgSubscriber shows them in a browser, a TcpPublisher sends
them to another process.

```yaml
nodes:
  - type: SymbolPublisher
    name: flowChanges
    thread: symbols                   # required: it reads the changes of the table and publishes on it
    params:
      symbols: risk.Flow              # the table, by its type or the type of a level
      message: Flows                  # the message name
```

- The message has the type of the table (its version), and is about the symbol itself: its `SymbolId` is the
  symbol's, so nodes that keep the latest message of each symbol keep one per symbol.
- Each symbol comes when it is added, then again each time more of its levels are filled; first the symbols in the
  table at the start. The latest message of a symbol has everything filled; the fields not filled yet are 0.
- The arrays are empty in the message: the thread that adds a symbol fills them after the symbol has its ID, so another
  thread can't read them.
- Nothing wakes the node's thread for a change: on a libuv thread a change comes within its `interval` (1 ms by
  default), on a busy thread at its next round. The threads that add and fill symbols don't wait for it.

The table keeps a log of its changes: the ID of each symbol added or filled, in a ring of the last 4096
(`SymbolStore::ChangeLogSize`), written under the lock that adds and fills take anyway. Lookups don't see it. A reader,
`SymbolChanges`, takes no lock:

```cpp
SymbolChanges changes(store);                        // on one thread: first the symbols in the table now
std::array<SymbolChange, 256> out;
for (const SymbolChange &change : std::span(out).first(changes.poll(out))) {
  store.read(change.id, buffer, size);               // what is filled, without racing with a fill
}
```

- `poll()` gives a symbol once per change it sees: two fills between polls come as one, with the larger filled size.
- A change writes its entry, then the symbol or its fill, then the count of changes, after which readers read the
  entry. A reader that falls more than the ring behind, or that reads an entry while a later change takes its place,
  reads the whole table again (`rescans()`): it gets each symbol that changed meanwhile, as it is now. Only how many
  steps a symbol took is lost.

## Symbols from messages: SymbolSubscriber

A `SymbolSubscriber` node does the reverse: it adds the symbols of a message name to a table. They come from an outside
source: the rows of a database table that a [PgSubscriber](postgresql.md#subscriber) publishes, JSON posted to an
HttpServer's MsgPublisher, or the SymbolPublisher of another process.

```yaml
nodes:
  - type: SymbolSubscriber
    name: flows
    params:
      symbols: risk.Flow              # the table it fills, by its type or the type of a level
      message: Flows                  # the message name, whose type is a level or version of the table's type
```

- A message whose type is a symbol type is a symbol. Each one is added like a `getIndex()` of its struct, with the
  arrays of a new symbol, or fills the levels its symbol didn't fill. The `SymbolId` of the message is not read.
  Wherever the config names a message type (`messages:` of the network subscribers and of MsgPublisher, `tables:` of
  the PgSubscriber), it may name a symbol type.
- A level whose fields are all 0, after the identity, is taken as not filled. The SymbolPublisher writes 0 in the
  levels a symbol didn't fill, and a PgSubscriber writes 0 for NULLs: a later message fills them. A level not filled
  reads as 0 anyway.
- The fields of a symbol are filled once. A message with other values for fields its symbol filled changes nothing,
  not even the levels the symbol didn't fill: it is counted in `dropped()`, and logged once per symbol and level, like
  a `getIndex()` with other values. Values that change belong in messages, kept by an [LVC node](threads.md#lvc-node).
- A message comes on the thread that publishes it, which adds the symbol: the node needs no thread.
- The message name needs a publisher, and a symbol type of the table's hierarchy that tells symbols apart the same
  way: otherwise the start fails.
- Counters: `received()`, `dropped()`, and `refused()` for the messages of a new symbol when the table was full.

The store's `internRecordIfSame()` adds them: `internRecord()`, but a record that differs from what its symbol filled
changes nothing, and says so. `getIndex()` and `internRecord()` are not slower for it: their instructions are the same.

## Between processes

A process reads the symbols of another (network subscribers, ShmSubscriber, an LVC with `from`) into its own table,
which can be of another version or another level of the hierarchy: an option table here, a stock table there. Every
level and every version is a start of the struct, so the table takes the start that both have, the struct of the most
detailed type of both hierarchies, in the smaller of the two versions:

| The other's table | This table | Filled here |
|---|---|---|
| `OptionSym` | `StockSym` | the stock's fields, the strike is dropped |
| `StockSym` | `OptionSym` | the stock's fields; the strike is 0 until a `getIndex()` here fills it |
| `OptionSym` | `FutureSym` | the name: siblings have their parent in common |

- Only what the other filled comes, and what it fills later follows ([filling the levels](#filling-the-levels)).
- The arrays come with the struct of the type that declares them, or of a type derived from it: a parent's has none.
- Both must tell symbols apart with the same type (one key for all levels): a table of `TickerSym`, which looks at the
  exchange too, doesn't read a table of `MainSymbol`, nor the other way round. The start of the node fails (shared
  memory), or the subscriber logs an error and drops the messages with symbols (network).
- The other process gives the levels of its type: in the Hello of its connections (network), in the segment of its
  table (shared memory). From an older build, its type alone: read if it is the type of this table or one of its
  parents.
