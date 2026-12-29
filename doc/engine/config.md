# Config

The engine reads its config at startup: which symbol tables, message names and nodes exist, and how to log. A working
example is [samples/engine](../../samples/engine): its nodes, and the same config in YAML and in JSON with comments.

## Formats

| File | Format | Parser |
|---|---|---|
| `.yaml`, `.yml` | YAML 1.2 | [yaml-cpp](https://github.com/jbeder/yaml-cpp) |
| `.json`, `.jsonc` | JSON with `//` and `/* */` comments and commas at the end | [rapidjson](https://github.com/Tencent/rapidjson) |

Both give the same tree (`ConfigValue`), with the file, line and column of each value, so every error says where:

```
engine.yaml:12:11: unknown node type PrinterNod
engine.jsonc:3:39: unknown key tread in a node: name, type, thread, enabled, params, publish, subscribe
```

- Types follow YAML 1.2, not 1.1: only `true` and `false` are booleans (`no`, `off`, `yes` stay text), numbers must
  match exactly (also `0x1F`, `0o17`, `.inf`), quoted values are text. A key twice is an error.
- The engine checks what it reads, without a schema: unknown keys, wrong types, missing or wrong capacities, unknown
  types and versions.
- Durations are text with a unit: `100ms`, `1.5s`, `2m` (minutes), `1d`, `1w`, `1M` (months), `1Y`; also `ns`, `us`,
  `h`. `ConfigValue::asDuration()` reads them (see [util](../util.md#time)).

```yaml
# yaml-language-server: $schema=engine.schema.json
vars:
  venue: ${env:VENUE:-XLON}
shm: true                            # optional: symbol tables in shared memory, named by -i, see shm.md
duckdb:                              # optional: statements run in the engine's DuckDB, see duckdb.md
  setup: [SET threads = 2]
tables:                              # optional: reference data, see tables.md
  - { name: venues, csv: ref/venues.csv }
symbols:
  - type: equity.Stock               # a base or a derived symbol type
    capacity: 5000                   # number of symbols
    maxDims: [100, 20, 40]           # capacities of the arrays of each symbol, or by name: { listings: 100, ... }
    version: 2                       # optional: no node may use a newer one
  - { type: venue, capacity: 64, table: venues }  # optional table: a symbol per row
messages:
  - { name: TradingStatus,    type: bool, symbols: none }  # optional symbols: checked with the nodes, see nodes.md
  - { name: ConnectionStatus, type: bool }
  - { name: Book, type: md.Book, version: 1, capacity: { levels: 64, trades: 256 }, symbols: equity.Stock }
logging:                             # see ../logging.md
  level: info
  levels: { book: debug }            # a node's logger has its name
  file: logs/engine.log              # none: standard output
  maxFileSize: 104857600             # a new file at this size
  backendCpu: 3                      # CPU of the thread that writes the log
threads:                             # optional: options of the threads of the nodes, see threads.md
  - { name: book, io: busy, cpu: 2, interval: 0s }
latency: { interval: 10s }           # optional: the LatencyMonitor node, see latency.md
nodes:
  - name: book-${arg:instance}
    type: OrderBookNode
    thread: book                     # optional: the thread it runs on, see threads below
    publish: { book: Book }          # role of the node: message name
    subscribe: { status: TradingStatus }
    params:                          # the node's own
      instrument: 42
      limits: { maxOrders: 1000 }
  - name: risk
    type: RiskNode
    enabled: false
```

`Engine::configure(config)` takes the shared memory (`shm`), then runs the setup of DuckDB, then reads the tables, then
creates the symbol tables, then the message names, then the threads, then the nodes, then the LatencyMonitor node if a
node measures latencies (see [latency](latency.md)). Each `thread` name of a node gets a [thread of the
engine](threads.md#threads); an entry of `threads` that no node names is an error. `vars` and `logging` are read
before the engine exists, by the main (below).

## JSON Schema

[engine.schema.json](engine.schema.json) describes the sections of the engine; the params of the nodes are their own.
`--schema FILE` checks the config against a schema (rapidjson's validator, drafts 4 to 7), which can also be YAML. An
application can extend it with the params of its nodes. Editors complete the config with it: the comment on the first
line is for the VS Code YAML extension, and a JSON config can have a `"$schema"` key.

```
engine.yaml:2:23: doesn't match the schema at /nodes/0/tread: Object has an additional member 'tread' that is not allowed by the schema.
```

## Interpolation

Values can contain `${provider:key}`, replaced after the file is read:

| Value | Replaced by |
|---|---|
| `${env:NAME}` | an environment variable |
| `${arg:instance}`, `${arg:config}` | `-i NAME`, and the path of the config |
| `${var:name}` | the `vars` section of the config, or `--var name=value`, which wins |

- A value that is only `${...}` gets its type after the replacement: `port: ${env:PORT}` is an integer. With text
  around it, it is text: `name: node-${arg:instance}`.
- `${env:PORT:-8080}` has a default, `${env:X:-}` an empty one (null). `$${` is a `${` that is not replaced.
- A key without value nor default is an error with its location: `engine.yaml:12:11: no value for ${arg:instance}`.
- The values of `vars` can use `env` and `arg`, not other vars.
- Providers are extensible: `Interpolation::add("name", function)`. Keys of maps are not replaced.

## The main

nodenative is a library with an optional `main()`. An application either links the standard main and adds its nodes,
messages and symbols, which register themselves:

```cmake
add_executable(myengine nodes.cpp)                                  # NN_REGISTER_NODE, NN_REGISTER_MSG, ...
target_link_libraries(myengine PRIVATE nodenative_engine_main)      # main() and nodenative
# nodes in a static library: link it whole, or the linker drops their registrations
target_link_libraries(myengine PRIVATE $<LINK_LIBRARY:WHOLE_ARCHIVE,mynodes>)
```

or writes its own `main()`, and calls `native::engine::runMain(argc, argv)` after its own setup, or uses the pieces:
`loadMainConfig()`, `setupLog()`, `Engine::configure()`, `start()`, `stop()`.

```
myengine -c engine.yaml -i east-1
myengine --config=engine.jsonc --instance east-1 --var venue=XPAR --schema engine.schema.json --check
```

| Argument | |
|---|---|
| `-c`, `--config FILE` | the config: `.yaml`, `.yml`, `.json` or `.jsonc` |
| `-i`, `--instance NAME` | `${arg:instance}`, and the name of the [shared memory](shm.md) |
| `--var NAME=VALUE` | `${var:NAME}`, over the `vars` section |
| `--schema FILE` | a JSON Schema that the config must match |
| `--check` | start the engine and stop it: tests a config |
| `--hash-password` | write the hash of the password read from the input, for a [table of users](http.md#users-and-roles); no config |
| `--new-token` | write a random token and its hash, for [TokenAuth](http.md#tokenauth); no config |
| `-h`, `--help` | the usage |

The main reads the config, sets up the log, creates the engine with the registry, starts it, and stops it on SIGINT or
SIGTERM (Windows: Ctrl+C, Ctrl+Break, or the close of its console). It returns 0, 1 after an error (written to stderr
and to the log), or 2 for a wrong command line. A node that can't go on calls `Engine::fail()` (from any thread), e.g. a
subscriber with `unknownSymbols: fail` ([network](network.md#unknown-symbols)): the main stops the engine as for
SIGTERM, writes the error and returns 1. A background job of a non-interactive shell ignores SIGINT, as usual:
stop it with SIGTERM.
