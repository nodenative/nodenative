# Symbols

A symbol is a [record](records.md) kept for the whole run, e.g. an instrument or a venue: `NN_SYM` or `NN_VSYM` first
in the struct. It has `hash()` and `operator==` on the fields that tell symbols apart.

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
- `SymbolId` is a `uint64_t` counted from 0. `UndefinedSymbol` (`std::numeric_limits<uint64_t>::max()`) means no
  symbol; `getIndex()` returns it when the table is full.
- A symbol field added to a message in a new version is 0 for older senders, which is a real symbol: give such a field
  its own "set" flag.
- Any thread can add symbols and look them up. Looking up a symbol that is there (`find()`, or `getIndex()` of a known
  one) takes no lock: the index never grows and never loses an entry, and an entry gets its ID only after its symbol
  is written. Adding a new symbol takes a `SpinMutex` that only the threads adding symbols wait for. A thread that
  gets an ID from another can read the symbol with `at()`. Fill the arrays of a new symbol on the thread that added
  it, before it gives the ID to others.

## Versions

A table has the version of the config (`version:`), or the newest registered in the process.
`getSymbolTable<T>()` accepts an older `T`, of the type or of a parent: it reads the symbols as they are, and
`getIndex()` leaves the newer fields 0. A `T` newer than the table is refused with `std::logic_error`, which fails the
start when a node asks in its constructor or `init()`.

Symbols synchronized between processes with different versions (shared memory, network) will use the same conversion
as messages.
