# DuckDB

With DuckDB in the build ([by default](tables.md#duckdb-sql-and-parquet)), the engine has a database of
[DuckDB](https://duckdb.org): it holds the engine's [tables](tables.md#duckdb-sql-and-parquet), and `sql` tables,
`Engine::query()` and the [Table plugin](http.md#table) of the HTTP server read it. Its [setup](#setup-and-extensions)
loads extensions and attaches databases. A node writes messages into it:

| Node | Does |
|---|---|
| **DuckDbPublisher** | writes the messages of its names into tables of DuckDB: every message (`append`), or the latest of each symbol (`latest`); rolls them into [files](#files) of Parquet, CSV or JSON, or into a [q database](#kdb-a-q-database) |

```
engine                                                     DuckDB: the engine's database
Trades ──> DuckDbPublisher ── appender, by chunks ───────> trades       <── Engine::query(), the Table plugin
           (ring, thread "duck")                           positions
                                                           store.trades     (file: store.duckdb, attached)
                                                                 │ files: COPY, every period, rows or at the stop
                                                                 v
                                                           data/trades/2026-12-27/trades-100000.parquet
```

## Setup and extensions

`duckdb: setup` runs statements of SQL when the engine reads its config, in order, before the tables: settings,
extensions, other databases, tables and views that the `sql` tables read. Their results are dropped. Nothing else is
downloaded: the engine's DuckDB neither installs nor loads an extension by itself.

```yaml
duckdb:
  setup:
    - SET threads = 4
    - ATTACH '/data/static.duckdb' AS static (READ_ONLY)
    - CREATE TABLE fees AS SELECT * FROM read_csv('ref/fees.csv')
tables:
  - { name: venues, sql: "SELECT v.*, f.fee FROM static.venues v JOIN fees f USING (venue)" }
```

The readers of files (`read_csv`, `read_parquet`, `read_json`) take paths relative to the config file, as in the `sql`
tables (DuckDB's `file_search_path`). `ATTACH`, `COPY ... TO` and the extensions take them relative to the engine's
current folder: give them absolute paths.

A statement that fails stops the start with its place in the config: `engine.yaml:4:7: duckdb: setup: Catalog Error:
...`. The engine's tables are tables of DuckDB with their names: a view of the setup can't have the name of one.
`Engine::execute(sql, dir)` runs statements from the code, from any thread, as `Engine::query()`.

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
      files: {path: 'data/{table}/{date}/{table}-{time}.parquet', every: 1h}   # optional: see Files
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

## Files

`files` rolls the tables into files of Parquet, CSV or JSON, which other tools read without the engine:

```yaml
      files:
        path: data/{table}/{date}/{table}-{time}.parquet   # relative to the config file
        every: 1h            # a file at the end of each hour of UTC: any duration, 15m, 1d
        rows: 1000000        # and one when a table has that many rows since its last file
        format: parquet      # parquet, csv or json; by default the extension of path (.jsonl, .ndjson: json)
```

- **The rows wait in their table** between two files. `append` writes all of them into a file and empties its table,
  in one transaction. `latest` writes all its rows, the latest value of each symbol, and keeps them. A table writes a
  file only when rows were written into it since its last file: no empty file, no snapshot that didn't change.
- **The path** has `{table}` (required when the node writes several tables), `{date}` (`2026-12-27`) and `{time}`
  (`103000`): the start of the file, in UTC. With `every` it is the start of its period (the file of the hour 10 is
  `...-100000.parquet`), else the time of its first row. A file is written as `path.tmp`, then renamed: a reader that
  lists `*.parquet` never sees a part of one. If its name is taken, by a file of an earlier run or another file of
  the same period, it gets `-1`, `-2`... before its extension: no file is written over.
- **When**: at the end of each period of `every`, when a table has `rows` rows or more after a batch (a batch isn't
  split), and at the stop. Periods count from 1970-01-01 in UTC: `1h` ends at each hour, `1d` at midnight UTC. The node
  checks the clock 10 times a period, at most once a second. With neither `every` nor `rows`, the only file of a table
  is the one of the stop.
- **A file that fails** (a folder that can't be made, a full disk) is undone: the rows stay in the table, the error is
  logged once and counted in `fileErrors()`, and the next file takes them. With `file`, the tables are in the .duckdb
  file: rows that a run couldn't write go into the first file of the next run.
- **Types**: Parquet's `INTERVAL` has milliseconds and none below 0, so a duration goes into Parquet as its
  nanoseconds, a `BIGINT`. CSV and JSON have DuckDB's text of an interval (`00:00:01.5`). A `TIMESTAMP_NS` keeps its
  nanoseconds in all three. A JSON file has an object per line.
- **Its cost**: the node's thread writes the file, and the messages wait in the ring meanwhile. A row costs about
  0.43 µs into Parquet, 0.7 µs into CSV and 0.85 µs into JSON: 44 ms, 71 ms and 87 ms for 102,400 trades of 12
  columns ([benchmarks](../benchmarks.md#duckdb-publisher)). Give the ring the messages of a roll (`capacity`), or
  roll more often: at 100,000 messages a second, 4,400 messages gather while 100,000 rows go into Parquet.

`options` adds options of DuckDB's COPY to each file: `{compression: zstd, row_group_size: 100000}` for Parquet,
`{delimiter: ';', header: false}` for CSV. A text goes in quoted, a number or a boolean as it is; `format` is
`files: format`.

Counters: `files()`, `fileErrors()`. The files are read back with DuckDB too: a `sql` table or `Engine::query()` with
`SELECT * FROM read_parquet('data/trades/*/*.parquet')`.

### kdb: a q database

`format: kdb` writes the files of a q database, a table per message partitioned by date, through
[vgi-kdb-files](https://github.com/Query-farm/vgi-kdb-files): an extension of DuckDB by Query Farm, which reads and
writes the files of kdb+ without q. The [setup](#setup-and-extensions) loads it and attaches it as `kdb`:

```yaml
duckdb:
  setup:
    - INSTALL httpfs; LOAD httpfs            # the engine's DuckDB loads no extension by itself
    - SET allow_extension_repositories = 'allowed'
    - CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm WITH PREFIX 'https://duckdb-extensions.query.farm'
    - INSTALL vgi FROM query_farm
    - LOAD vgi FROM query_farm
    - ATTACH 'kdb' AS kdb (TYPE vgi, LOCATION 'github-auto://Query-farm/vgi-kdb-files@v0.4.1')
nodes:
  - type: DuckDbPublisher
    name: toHdb
    thread: duck
    params:
      messages:
        Trades: {symbol: sym}                  # q's name of the column of the symbols
        Positions: {mode: latest, symbol: sym}
      files: {path: /data/hdb, format: kdb, every: 1d, options: {compression_method: lz4}}
```

- **path** is the folder of the database, relative to the config file, which q loads (`\l /data/hdb`). A table of
  DuckDB is a table of it, with the same name: the rows of a file go into the partition of the date of its start
  (`/data/hdb/2026.12.29/trades`), and the column of the symbols is enumerated over the file `sym` of the database. A
  row without a symbol has a null one. A duration is a `timespan` of q, a time a `timestamp`, a text a string (a list
  of chars).
- **The first file of a table** in a run appends to it, and creates it if that fails (an error then has both); the
  next ones append. `table_name`, `partition_column` and `on_exists` are the node's. `options` gives the others of
  vgi-kdb-files: `compression_method` (`lz4`, `zstd`, `gzip`...), `symbol_columns` and `native_types` (`side:char`),
  which come after the node's, `sort_columns`. A table may not have a column `date`: it is the partition's.
- **`every: 1d`** writes each partition once, after midnight UTC. A shorter period appends to the partition of the day
  several times, and `latest` appends all its symbols each time. q wants every table in every partition: a day
  without a message of a table has no folder of it, which `.Q.chk` makes.
- **A file that fails** keeps its rows in the table, as for the other formats. vgi-kdb-files writes a table in a
  folder of its own, then renames it (an append exchanges the two folders): q never reads a part of one. A COPY
  publishes when it ends, before the node's commit, which a rollback doesn't undo: if the commit fails after it, the
  rows go into the next file too.
- **Where it runs**: the extension starts a worker, a program that DuckDB downloads from the release of `LOCATION`,
  checked against its SHA-256: for Linux x86-64 (glibc 2.38 or later) and macOS arm64, not Windows or an Intel Mac.
  In SQL, its paths are relative to the engine's current folder, not to the config file.

A `sql` table or `Engine::query()` reads the database: `SELECT * FROM kdb.main.kdb('/data/hdb', 'trades') WHERE date =
current_date - 1` (the newest partition gives the columns). The test `DuckDbPublisher.KdbOfVgi` writes and reads one
with the extension, on Linux x86-64: `NNATIVE_TEST_VGI=1 out/cmake/nodenative_test --gtest_filter='*KdbOfVgi'`. The
other tests of the format use a format of COPY of their own in its place.

## Status

Done: the DuckDbPublisher, `append` and `latest`, into the engine's database or a file, rolled into files of Parquet,
CSV or JSON, or into a q database through vgi-kdb-files; the setup of the engine's database, its extensions.
