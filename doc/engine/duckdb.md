# DuckDB

With `-DNNATIVE_DUCKDB=ON`, the engine has a database of [DuckDB](https://duckdb.org): it holds the engine's
[tables](tables.md#duckdb-sql-and-parquet), and `sql` tables, `Engine::query()` and the
[Table plugin](http.md#table) of the HTTP server read it. A node writes messages into it:

| Node | Does |
|---|---|
| **DuckDbPublisher** | writes the messages of its names into tables of DuckDB: every message (`append`), or the latest of each symbol (`latest`) |

```
engine                                                     DuckDB: the engine's database
Trades ──> DuckDbPublisher ── appender, by chunks ───────> trades       <── Engine::query(), the Table plugin
           (ring, thread "duck")                           positions
                                                           store.trades     (file: store.duckdb, attached)
```

## Publisher

```yaml
threads:
  - { name: duck }                     # the node's own thread: it writes, the publishers don't wait
nodes:
  - type: DuckDbPublisher
    name: toDuck
    thread: duck                       # required
    params:
      messages:
        Executions: {mode: append}                     # table: the message name in lower case
        Positions: {table: md.positions, mode: latest} # a schema may be given
        Fills: {table: fills, symbol: ticker, columns: {price: px, riskFlow.maxQty: max_qty}}
      file: data/store.duckdb          # optional: the tables in this file, else in the engine's database
      symbols: main                    # optional: the symbol table that names the symbols (main)
      create: true                     # optional: creates the tables that don't exist (true)
      capacity: 4096                   # optional: slots of the ring
```

`messages` takes what [PgPublisher](postgresql.md#publisher) takes: `table`, `mode`, `symbol` (the name of the column
of the symbol's name, `symbol` by default) and `columns`, which renames fields and adds
[paths](tables.md#records-into-a-table-columns-and-paths): fields of the symbols that a `SymbolIdOf` names, elements of
arrays, also of the arrays of a vector message. The columns are those of `RecordSchema`: the symbol's name, then a
column per value of the record (`price`, `inner.x`, `levels.0`), then a column per path. The node creates a table with
the types of the values:

| Value | Column |
|---|---|
| `bool` | `BOOLEAN` |
| signed integers | `BIGINT` |
| unsigned integers | `UBIGINT` |
| `float`, `double` | `DOUBLE` |
| strings, the name of a `SymbolIdOf`, `[]` (a JSON array: `[10,20]`) | `VARCHAR` |
| `NanoTimestamp` | `TIMESTAMP_NS` |
| `NanoDuration` | `INTERVAL` (DuckDB keeps microseconds) |
| the symbol's name | `VARCHAR`, NULL without a symbol; the primary key with `latest` |

A table that exists may have its columns in another order, more columns (they get their default), and other types, which
DuckDB casts to: an integer into a `SMALLINT` or a `HUGEINT`, a number into a `DECIMAL` or a `FLOAT`, a time into a
`TIMESTAMP` or a `DATE`, a text into an `ENUM` that has it, any value into a `VARCHAR` as its text. The start fails,
with its place in the config, for a column that is missing, for a type that can't take its value (as in
[tables](tables.md#records-into-a-table-columns-and-paths), `the column id (INTEGER) can't take the field id (uint64_t)
of message Trades`; a list, a struct or a blob takes none), for a symbol column that isn't a `VARCHAR`, and for a table
of `latest` without a primary key, a unique constraint or a unique index of the symbol's column alone.

The node is a [Disruptor node](threads.md#disruptor-node): a message goes into a ring on the thread of its publisher,
and the node's thread takes it out. That thread takes what is in the ring, puts the rows of each table into a batch,
by the columns of `RecordSchema`, hands the batch to an appender of DuckDB by chunks of 2048 rows (a column of numbers
is one copy per chunk), and commits it. While it writes, the next batch gathers in the ring: batches grow when DuckDB
is slow, and a publisher only waits for a full ring.

- **append** writes every message: a row each.
- **latest** writes the batch's latest message of each symbol with `INSERT ... ON CONFLICT (symbol) DO UPDATE`: an
  appender of DuckDB that runs that query over its rows. A message without a symbol has no row: it is counted in
  `dropped()`.
- **Each table** commits its batch on its own: a batch of two tables is two commits.
- **A batch that DuckDB refuses** (a value beyond the range of its column, a constraint, a text that isn't UTF-8) is
  not written at all, logged once until another error, and its rows counted in `failed()`; the next batch goes on.
- **`file`** is attached to the engine's database under the name of the file without its extension, and created if
  it doesn't exist: `SELECT * FROM store.trades`. Its tables last; a process that runs again appends to them. DuckDB
  lets one process write a file: another one can't open it while the engine runs.
- **At the stop**, the node writes what is still in the ring.

Counters: `written()` (rows committed), `commits()`, `failed()`, `dropped()`.

The tables are there for the queries of the engine: `Engine::query()` from any thread, and the
[Table plugin](http.md#table) with a query of SQL (`{sql: "SELECT * FROM positions WHERE symbol = $1", params: [name]}`)
read what the node committed. A `sql` table of the config is read at the start, before any message.

A commit costs DuckDB about 0.8 ms on a laptop whatever the size of the batch, 3 ms with `latest`: each one runs a
statement that DuckDB plans again. A message alone is in its table 1 ms after its publish; a batch of 4096 rows takes
0.6 µs per row with `append`, 1.6 µs with `latest` ([benchmarks](../benchmarks.md#duckdb-publisher)). DuckDB is for
the history and the queries, not for the path of the messages: the node is on a thread of its own, and its batches
grow under load.

## Status

Done: the DuckDbPublisher, `append` and `latest`, into the engine's database or a file. Next: files of other formats,
written by `COPY` and rolled (Parquet, CSV, JSON); DuckDB built by default, with the Windows library; then kdb+.
