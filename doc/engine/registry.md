# Registry and engine

## Registry

`Registry::instance()` holds the C++ types the engine can create from a config. Types register before `main()`, with a
macro in their `.cpp`, and the registry is only read after:

```cpp
NN_REGISTER_MSG(BookMsg)
NN_REGISTER_SYM(VenueSym)
NN_REGISTER_NODE(BookNode)           // see nodes.md
```

Done: message, symbol and node types. Planned: interpolation providers.

- Several versions of a type can be registered; the engine uses the newest.
- Conflicts are collected, and the engine refuses to start with them: one ID with two types, one type with two IDs,
  a newer version that doesn't only add fields at the end.
- `Engine` takes a `Registry&`, by default the singleton, so tests use their own.

Registrations are static objects. In a static library the linker drops the object files that nothing references, and
their registrations with them. Link such a library whole: `$<LINK_LIBRARY:WHOLE_ARCHIVE,mylib>` (CMake 3.24).

## Engine

The engine creates the instances of registered types:

```cpp
Engine engine;                                             // Registry::instance()
engine.addSymbolTable("equity.Stock", 5000, maxDims);
engine.addMessage("Book", "md.Book", capacities);
SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
Dispatcher &book = engine.getDispatcher<BookMsg>("Book");
engine.addNode(nodeEntry);                                 // a ConfigValue: type, name, params...
engine.start();                                            // the phases of the nodes, see nodes.md
engine.stop();
```

Errors at startup are exceptions (`std::invalid_argument`, `std::logic_error`): an unknown type, a name added twice,
wrong capacities, a type activated twice. Errors in a node entry are `ConfigError`s, with the file and line.

Planned: the engine reads the [config](config.md), checks it against the registry, creates the symbol tables, the
message names and the nodes on their threads, each thread with its loop, then runs until `stop()`, SIGINT or SIGTERM.
Each error will give the file and line.
