# Config

Planned. The engine reads its config at startup.

## Format

YAML, with an optional JSON Schema. JSON works too: YAML 1.2 is a superset of JSON, so the same parser reads `.yaml`,
`.yml` and `.json`.

```yaml
# yaml-language-server: $schema=engine.schema.json
threads: 2
symbols:
  - type: equity.Stock               # a base or a derived symbol type
    capacity: 5000                   # number of symbols
    maxDims: [100, 20, 40]           # capacities of the arrays of each symbol
    version: 2                       # optional: no node may use a newer one
messages:
  - { name: TradingStatus,    type: bool }
  - { name: ConnectionStatus, type: bool }
  - { name: Book, type: md.Book, version: 1, capacity: { levels: 64, trades: 256 } }
logging:                             # see ../logging.md
  level: info
  levels: { book: debug }            # a node's logger has its name
  file: logs/engine.log              # none: standard output
  maxFileSize: 104857600             # a new file at this size
  backendCpu: 3                      # CPU of the thread that writes the log
nodes:
  - name: book
    type: OrderBookNode
    thread: 0
    publish: { book: Book }          # role of the node: message name
    subscribe: { status: TradingStatus }
    params:
      instrument: 42
      limits: { maxOrders: 1000 }
  - name: risk
    type: RiskNode
    thread: 1
    enabled: false
```

- Parser: [rapidyaml](https://github.com/biojppm/rapidyaml), which keeps the line and column of each value.
- Types follow YAML 1.2, not 1.1: only `true` and `false` are booleans (`no`, `off`, `yes` stay text), numbers must
  match exactly, quoted values are text.
- With a JSON Schema the config is also checked by rapidjson's validator, and editors complete it (the comment on the
  first line is for the VS Code YAML extension).
- Without a schema the engine still checks what it reads: unknown keys, wrong types, missing capacities.
- Every error gives the file and line.

## Interpolation

Values can contain `${provider:key}`. Each provider is registered, so more kinds can be added:

| Value | Replaced by |
|---|---|
| `${env:NAME}` | an environment variable |
| `${arg:instance}` | a command line argument |
| `${var:name}` | a dynamic variable |

A value that is only `${...}` gets its type after the replacement: `port: ${env:PORT}` is a number. With text around it,
it is text: `name: node-${arg:instance}`. Proposed: a default `${env:PORT:-8080}`, `$${` for a literal `${`, and an
error with file and line for a missing value without default.

## Command line

An optional target, like `gtest_main`, gives the application a `main()` that builds the engine:

```cmake
target_link_libraries(myapp PRIVATE nodenative nodenative_engine_main)
```

```
myapp -c engine.yaml -i east-1
myapp --config engine.yaml --instance east-1 --check     # only check, print the resolved config
```

The same code is `native::engine::main(argc, argv)` for an application with its own `main()`.
