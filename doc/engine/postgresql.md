# PostgreSQL

Two nodes connect the engine to PostgreSQL, with `-DNNATIVE_POSTGRESQL=ON` (libpq: `brew install postgresql@17`,
`apt install libpq-dev`):

| Node | Does |
|---|---|
| **PgPublisher** | writes the messages of its names into tables, by `COPY`: every message (`append`), or the latest of each symbol (`latest`) |
| **PgSubscriber** | publishes the rows of tables, then each change of them, read by logical replication (`pgoutput`) |

```
engine                                                       PostgreSQL
Trades ──> PgPublisher ── BEGIN; COPY ...; COMMIT ─────────> trades
           (ring, thread "db")                                positions ──┐
                                                                          │ logical replication
Positions <── PgSubscriber <── snapshot, then changes ────────────────────┘
              (thread "in")
```

## Tables

A table has a column per value of the record, named as in a [CSV](records.md#fields-and-text-forms) (`price`, `inner.x`,
`levels.0`), and a column `symbol` of type `text`: the name of the message's symbol. Both nodes take, for each table,
`symbol` (another name for that column) and `columns` (other names for the columns of some fields, an element of an
array as `levels.2` or `levels[2]`), both optional:

```yaml
Fills: { table: fills, symbol: ticker, columns: { price: px, inner.x: ix } }  # px is the field price
```

A field may not take the column of the symbol: a record with a field `symbol` needs `columns` or `symbol`. A field
that the type doesn't have, or two fields of one column, fail the start. The record must have `NN_FIELDS`. The arrays
of a vector record have no columns of their own: the publisher writes their elements through
[paths](#paths-symbols-and-arrays), the subscriber refuses the type. The types:

| Field | Column |
|---|---|
| `bool` | `boolean` |
| `int8_t`, `int16_t`, `int32_t`, `int64_t` | `smallint`, `smallint`, `integer`, `bigint` |
| `uint8_t`, `uint16_t`, `uint32_t`, `uint64_t` | `smallint`, `integer`, `bigint`, `numeric(20,0)` |
| `float`, `double` | `real`, `double precision` (NaN and the infinities too) |
| strings (`FixedString`, `char[N]`) | `text` |
| `NanoTimestamp` | `timestamptz` (PostgreSQL keeps microseconds) |
| `NanoDuration` | `interval` (without months or years) |

The publisher creates the tables that don't exist (`create: true`), and checks that those that exist have the columns.
The subscriber reads the columns the table has: a field without its column gets its default (the member initializer of
the field, else 0; 0 in a symbol), a column without its field is ignored. But a column that `symbol` or `columns` names
must be there: the subscriber checks it at the start.

### Columns of other types

A table that exists may have other types. Both nodes read them at the start, and the type of each column picks how
its values go in or come out. A column that can't take its value fails the start:
`table fills: the column price (boolean) can't take the field price (int64_t) of message Fills`.

| Field | The publisher writes into | The subscriber reads from |
|---|---|---|
| `bool` | `boolean`; 0 or 1 into the numbers | `boolean`; integers, `numeric`: 0 or 1 |
| integers | integers, `numeric`, `real`, `double precision` | integers, `numeric`; `boolean`: 1 or 0 |
| `float`, `double` | `real`, `double precision`, `numeric` | the numbers; `boolean`: 1 or 0 |
| strings | any column, which reads the text | any column: its text |
| `NanoTimestamp` | `timestamptz`, `timestamp`, `date`; nanoseconds into `bigint`, `numeric` | the same, and integers |
| `NanoDuration` | `interval`; nanoseconds into `bigint`, `numeric` | the same, and integers |
| `SymbolIdOf` | its name into a text or an enum; its ID into integers, `numeric` | the same |

- Any value goes into a text column (`text`, `varchar`...) as its text, and into `json` or `jsonb` as
  [JSON](records.md#fields-and-text-forms): a time as its text, NaN as `"nan"`, a `SymbolIdOf` as its name. A string
  goes into JSON as it is: its text is the JSON. The subscriber reads a text column as a CSV does, and JSON into a
  `bool` or a number.
- A value beyond the range of a smaller column (an `int64_t` into an `integer`) is refused by the server, as a `CHECK`:
  its transaction is rolled back, its rows counted in `failed()`. The subscriber drops a row whose text doesn't fit
  its field (a `numeric` with decimals for an integer, a text longer than the string) and counts it in `dropped()`.
- Nanoseconds in a `bigint` keep a time exactly; `timestamptz` keeps microseconds.

## Publisher

```yaml
threads:
  db: {}                               # the node's own thread: it writes, the publishers don't wait
nodes:
  - type: PgPublisher
    name: toDb
    thread: db                         # required
    params:
      connection: "host=db dbname=desk user=engine"   # a conninfo of libpq, or a postgresql:// URI
      messages:
        Executions: {mode: append}                     # table: the message name in lower case
        Positions: {table: md.positions, mode: latest} # a schema may be given
        Fills: {table: fills, symbol: ticker, columns: {price: px}}  # other names of columns (symbol, the fields')
      symbols: main                    # optional: the symbol table that names the symbols (main)
      create: true                     # optional: creates the tables that don't exist (true)
      maxPending: 1000000              # optional: rows of append that wait for the database; the rest are dropped
      reconnect: 1s                    # optional: wait before connecting again (1s)
      capacity: 4096                   # optional: slots of the ring
```

The password comes from `PGPASSWORD` or `~/.pgpass`, as for `psql`; the node adds `application_name` ("nodenative" and
its name) and `connect_timeout=10`, which the conninfo can change.

The node is a [Disruptor node](threads.md#disruptor-node): a message goes into a ring on the thread of its publisher,
and the node's thread takes it out. That thread writes in one transaction what came since the last one, a `COPY` per
table; while a transaction runs, the next one gathers. Batches grow when the database is slow, and a publisher never
waits for it, only for a full ring.

- **append** writes every message: a row each.
- **latest** keeps one row per symbol: the batch's latest message of each symbol goes by `COPY` into a temporary table,
  then `INSERT ... ON CONFLICT (symbol) DO UPDATE`. The table needs a unique index on the symbol's column alone (the
  node makes it the primary key when it creates the table).
- **A `SymbolIdOf` field** ([symbols](symbols.md#a-symbol-in-a-field-symbolidof)) is a `text` column with the name of
  the symbol, NULL for `UndefinedSymbol`.
- **A table of symbols**: a [SymbolPublisher](symbols.md#changes-of-a-table-symbolpublisher) node publishes each
  symbol of a table when it is added, and again when a level of it is filled; `latest`, with the table in `symbols`,
  keeps a row for each: `messages: {Flows: {mode: latest}}`, `symbols: risk.Flow`.

Before the engine runs, the node connects and checks its tables: a database that can't be reached, or a table without
a column, fails the start. Then libpq is non-blocking on the node's thread. A transaction that the server refuses (a
`CHECK` constraint, a trigger) is rolled back, logged, and its rows counted in `failed()`; the next one goes on. A lost
connection is logged; the node connects again every `reconnect`, and writes again the transaction it lost, so a row of
`append` may be written twice. Meanwhile rows of `append` wait, up to `maxPending`, and `latest` keeps only the latest
value of each symbol. On stop, the node writes what is left, for up to 5 seconds.

Counters: `written()` (rows committed), `transactions()`, `dropped()`, `failed()`, `disconnections()`.

### Paths: symbols and arrays

`columns` may also name a value that isn't a column of the message: a path through its arrays and the symbols that
its `SymbolIdOf` fields name, which becomes a column of its own, after those of the message, in the order of the map.
The paths, and what is NULL, are those of the [tables](tables.md#records-into-a-table-columns-and-paths), for every
format.

```yaml
Orders:
  columns:
    riskFlow.maxQty: max_qty           # a field of the symbol that the SymbolIdOf riskFlow names
    legs[1].stock: second_stock        # the name of a symbol
    legs[].qty: qtys                   # all the elements: an array of PostgreSQL, bigint[]
    legs[].stock: stocks               # text[]
```

- `[]` gives all the elements of an array in a column of the type of the value with `[]`: `{1,2}`. A column that
  exists may be an array of another type that takes the elements ([above](#columns-of-other-types): `bigint[]` for
  the IDs of `SymbolIdOf` elements), a text (the array's text) or `json`/`jsonb` (a JSON array, `[1, 2]`).
- A NULL element of an array is NULL in PostgreSQL's array too; a NULL before the `[]` makes the whole value NULL.

## Subscriber

```yaml
nodes:
  - type: PgSubscriber
    name: fromDb
    thread: in                         # required: the thread that publishes the rows
    params:
      connection: "host=db dbname=desk user=engine"
      tables:
        positions: {message: Positions, type: PositionMsg}   # the message name it publishes, its record type
        md.limits: {message: Limits, type: LimitMsg, symbol: account}  # the column with the symbol's name (symbol)
        books: {message: Books, type: BookMsg, columns: {qty: quantity}}  # other names of the fields' columns
      symbols: main                    # optional: where the symbols are found, or added (main)
      unknownSymbols: ignore           # optional: a symbol the table doesn't have: add (default), ignore or fail
      publication: nn_fromdb           # optional: nn_ and the node's name in lower case
      reconnect: 1s                    # optional (1s)
      status: 10s                      # optional: how often it tells the server how far it read (10s)
      binary: true                     # optional: the values in binary, not as text (true)
```

The server needs `wal_level = logical`, and the user the `REPLICATION` attribute. The node creates the publication of
its tables when it doesn't exist (the user must then own the tables), and checks that an existing one has them.

At the start the node opens two connections. On the replication one it creates a temporary slot (gone when the
connection closes), with an exported snapshot; on the other it reads each table in that snapshot, row by row, and
publishes every row. Then it streams the changes committed after the snapshot, from the slot: no change is lost or
seen twice between the two. Inserts and updates publish the new row; deletes and truncates are counted in
`deleted()`, not published. After a lost connection it does it all again: a new slot, the tables read again, so the
subscribers get the latest rows and then the changes.

A table can hold symbols: the type of its rows may be a symbol type, and a
[SymbolSubscriber](symbols.md#symbols-from-messages-symbolsubscriber) adds them to a table. A field of a symbol's parent
reads the column of its short name when there is no column of its full name: `name` for `h.name`, as tables do.

A row whose symbol isn't in the symbol table adds the symbol. A row with a value that doesn't fit its field (300 for an
`int8_t`, a text longer than the string) is dropped, counted in `dropped()`, and its error logged once. A `SymbolIdOf`
field takes a symbol of its table: by its name from a text column, never added (a row with an unknown one is dropped),
by its ID from an integer column; NULL is `UndefinedSymbol`, where the other fields get their defaults.

With `unknownSymbols: ignore`, a row whose symbol, or the name in a `SymbolIdOf` column, isn't in its table is dropped
and counted in `unknownSymbols()`, not in `dropped()`, and the symbol isn't added. `fail` fails the engine at the first,
as over the [network](network.md#unknown-symbols).

Counters: `received()` (rows published), `dropped()`, `unknownSymbols()`, `deleted()`, `snapshots()`, `streaming()`
(true once the snapshot is read), `disconnections()`, `binarySnapshot()` and `binaryStream()` (the snapshot's rows
and the changes came in binary values).

### Binary values

The node asks for the values in binary, PostgreSQL's own forms (those of its `send` functions): the rows of the
snapshot always, the changes from PostgreSQL 14 (the option `binary` of pgoutput). There is no text of a number or a
time to parse, and the server doesn't write one: a row of 15 columns costs the node 4.5 times less to read than from
its text, and a snapshot is read 1.5 times faster ([benchmarks](../benchmarks.md#pgsubscriber)). `binary: false` reads
every value as text.

A value gives the same field as its text, and the same error, but for a time or an interval out of range, whose error
doesn't show it. Each column of a field gets a reader at the start, from its type (a domain's base type):

| Column | Fields |
|---|---|
| the texts (`text`, `varchar`, `char`, `name`, an enum, `json`) and `jsonb` | any: their bytes are their text |
| `smallint`, `integer`, `bigint`, `numeric` | any (a `numeric` with decimals into a float without its text when it has up to 16 digits) |
| `boolean` | numbers |
| `real`, `double precision` | floats (a `real` into a `double` as its text gives it: 0.1, not 0.10000000149) |
| `timestamp`, `timestamptz`, `date` | times |
| `interval` | durations |

Another column of a field, a type without a reader (a `uuid`, an array...) or a value that its field would read from
its text otherwise (a `boolean` into a string is `t`, a `real` into an integer...), makes its table read as text: the
snapshot of that table, and the changes of all tables, since the option is for the whole stream. The node logs the first
such column at the start.

Limits:

- A value that an update didn't change and that PostgreSQL keeps out of line (TOAST: a text of more than about 2 KB)
  isn't sent by the server: its field gets its default.
- The connection resolves the host name with libpq, which blocks the thread: give an address, or `hostaddr`.
- No `latency` param yet.

## Tests

`postgresql_test` (ctest `PostgreSql`) starts its own server with `initdb` and `pg_ctl` on a free port (found with
`pg_config --bindir`, Homebrew or `/usr/lib/postgresql/*/bin`), and skips the tests that need one when there is none.
As root, it runs the server as the user `postgres`.
