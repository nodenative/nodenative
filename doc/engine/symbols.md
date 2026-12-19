# Symbols

A symbol is a [record](records.md) kept for the whole run, e.g. an instrument or a venue: `NN_SYM` or `NN_VSYM` first
in the struct, a name ending with `Sym`. It has `hash()` and `operator==` on the fields that tell symbols apart:

```cpp
struct VenueSym {
  NN_SYM(AppSym::Venue, 1)
  char name[16];

  uint64_t hash() const { return native::engine::hashText(name); }
  bool operator==(const VenueSym &other) const { return std::strncmp(name, other.name, sizeof(name)) == 0; }
};
NN_REGISTER_SYMBOL(VenueSym)
```

`hash()` and `operator==` look at the same fields, in every version. A vector symbol writes its own `operator==`: the
descriptors differ between the table and the struct given to `getIndex()`.

## Tables

The config activates a symbol type with a capacity, the number of symbols, and for a vector symbol `maxDims`, the
capacities of the arrays of each symbol:

```cpp
const uint32_t maxDims[] = {100, 20, 40};      // listings, sessions, aliases
engine.addSymbolTable("equity.Stock", 5000, maxDims);
```

The engine allocates the table once: capacity slots of `requiredSize(maxDims)` bytes, and a hash index.

## getIndex

```cpp
SymbolTable<VenueSym> venues = engine.getSymbolTable<VenueSym>();
SymbolId bloomberg = venues.getIndex(VenueSym{.name = "bloomberg"});   // a new ID the first time
venues.getIndex(VenueSym{.name = "bloomberg"});                       // then always the same
const VenueSym &venue = venues.at(bloomberg);
SymbolId nyse = venues.find(VenueSym{.name = "nyse"});                 // UndefinedSymbol if not there
```

- `getIndex()` copies the fields into the table and places the arrays with the capacities of the config; fill them
  with `at(id)`. It doesn't allocate.
- `SymbolId` is a `uint64_t` counted from 0. `UndefinedSymbol` (`std::numeric_limits<uint64_t>::max()`) means no
  symbol; `getIndex()` returns it when the table is full.
- A symbol field added to a message in a new version is 0 for older senders, which is a real symbol: give such a field
  its own "set" flag.
- A table is not thread safe yet: one thread creates the symbols.

## Versions

A table has the newest version of the type registered in the process. `getSymbolTable<T>()` accepts an older `T`: it
reads the symbols as they are, and `getIndex()` leaves the newer fields 0. A `T` newer than the table is refused.

Symbols synchronized between processes with different versions (shared memory, network) will use the same conversion
as messages.
