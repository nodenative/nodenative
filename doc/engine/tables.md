# Tables of reference data

Reference data is what an application reads at its start and doesn't change while it runs: venues, instruments, fees,
limits. The config loads it into tables, before the symbol tables and the nodes. A symbol table can take its symbols
from a table, and nodes read the tables from any thread.

```yaml
tables:
  - { name: venues, csv: ref/venues.csv }               # relative to the config file
  - { name: fees, json: ref/fees.jsonl, types: { fee: float } }
  - { name: mics, csv: ref/mics.csv, columns: { name: MIC, country: ISO } }   # columns from elsewhere
  - name: limits
    rows:                                               # in the config
      - { symbol: AAPL, max: 100, window: 1s }
      - { symbol: MSFT, max: 50 }
symbols:
  - { type: venue, capacity: 64, table: venues }        # a symbol per row
```

Each entry has a `name` and one format key, whose value the reader of the format reads: a path, or the rows. `columns`
renames some columns, and `types` gives the type of some. The formats are in the registry: `csv`, `json`, `rows` and
`kdb` are built in, `parquet` and `sql` come with DuckDB, and an application adds others (below).

## Formats

| Key | Value | Options |
|---|---|---|
| `csv` | A file: a header with the names of the columns, then a row per line. RFC 4180: a quoted cell may have the delimiter, `""` for a quote, and line breaks. An empty cell is null. | `delimiter`: one character, default `,` |
| `json` | A file: an array of objects, or an object per line (JSON lines). A key is a column. An object inside gives the columns `key.inner`, an array `key.0`, `key.1`... `null` and missing keys are null. | |
| `rows` | A list of maps in the config, read like the objects of `json` | |
| `parquet` | A Parquet file, read by DuckDB | |
| `sql` | A query of DuckDB over the tables above it and files | |
| `kdb` | A query of q, run at the load: its answer, a table or a keyed table ([below](#kdb-a-query-of-q)) | `address`, `user`, `password`, `timeout` |

## Columns and their types

A table has named columns, each of one type, and rows. A cell may be null. The types are `bool`, `int` (int64_t),
`uint` (uint64_t, for the values above INT64_MAX), `float` (double), `string`, `timestamp` and `duration`.

A reader that doesn't know the types, such as `csv`, gives each column the type of its values (`TableBuilder`):

- Integers make an `int` column, or `uint` above INT64_MAX. With a number that is not an integer, the column is `float`.
- `true` and `false` make a `bool` column.
- Anything else makes a `string` column, where the numbers keep their text.
- A cell of a CSV is a number when it has the form of one, without a leading 0: `007` stays a text. A text of JSON or of
  the config (quoted in YAML) stays a text.

`columns: { field: column }`, optional, renames columns after the reader, for a file whose header someone else chose:
`{ price: px }` names the column `px` `price`, for the field `price` of the records that read it. The others keep
their name. The map applies at once, so `{ a: b, b: a }` swaps two names. A column that the table doesn't have, or
two columns of one name after it, fail the start. `types` and
`sql` see the new names.

`types: { column: type }` converts a column after the reader and `columns`: texts are parsed (`2025-12-20T10:00:00Z`, `1.5s`), and
numbers are converted when they fit. A cell that doesn't convert fails the start, with its row and column.

## Rows as records

`RowReader` reads the rows into records with `NN_FIELDS`. Each field comes from the column of its name, the name of its
column in a CSV: `price`, `inner.x`, `levels.0`. In a symbol, the fields of its parent `h` also go without `h.`: `name`
for `h.name`. The cell is converted to the type of the field: a text is parsed, and a number must fit. A null cell
leaves the default of the field, its member initializer, else 0 (0 in a symbol). Columns without a field are ignored; a
field without a column is an error. A `SymbolIdOf` field ([symbols](symbols.md#a-symbol-in-a-field-symbolidof)) takes
the name of a symbol, looked up in its table with the tables of the engine, `rows<T>(&engine.symbolTables())`, or a
number, its ID; a null cell is `UndefinedSymbol`.

```cpp
struct Limit {
  char symbol[8];
  int64_t max;
  native::util::NanoDuration window;
  NN_FIELDS(Limit, symbol, max, window)
};

void LimitsNode::init() {
  for (const Limit &limit : engine().table("limits").rows<Limit>()) { ... }
}
```

The tables don't change after the start, so any thread reads them without a lock. The cells are read with the getter of
the type of their column: `boolean()`, `integer()` (also the nanoseconds of a `timestamp` or `duration`),
`unsignedInteger()`, `number()`, `text()`, or `toText()` for any type.

### Kept by column

A table keeps its cells by column. A column is a vector of the type it keeps, and a bit per row for its null cells:

| Column | Keeps |
|---|---|
| `bool` | `bool`, 1 byte |
| `int`, `timestamp`, `duration` | `int64_t`: the nanoseconds of a `timestamp` or a `duration` |
| `uint` | `uint64_t` |
| `float` | `double` |
| `string` | `std::string_view`: the texts are in blocks of the column, of up to 64 KiB |

A text costs its bytes and the 16 of its view: no `std::string`, and no allocation of its own.

`cells<T>(column)` gives the cells of a column in the type it keeps, `nullCount(column)` its null cells, and
`validity(column)` their bits: 1 for a value, as in Arrow and DuckDB, and empty when the column has no null. A null
cell has 0, or `""`. A cell is read with a load that doesn't need the bytes to be aligned: a column may keep the buffer
it was read from and read its cells there, without a copy, such as the message of q of the format
[kdb](#kdb-a-query-of-q). A write to such a column copies its cells first.

```cpp
const Table &trades = engine.table("trades");
const ColumnCells<double> prices = trades.cells<double>(size_t(trades.find("price"))); // std::logic_error if not float
double sum = 0;
for (size_t row = 0; row < prices.size(); ++row) {
  sum += prices[row]; // 0 for a null cell
}
```

A reader of a format kept by column fills a table the same way: `addRows(count)`, then `setCells<T>(column, first,
values, valid)` copies a run of cells and their bits. DuckDB gives its results in chunks of 2048 rows: a column that
DuckDB keeps as the table does (`BOOLEAN`, `BIGINT`, `UBIGINT`, `DOUBLE`, `TIMESTAMP_NS`) is copied as it is, the
others are converted a chunk at a time. The cells of null rows are not read: DuckDB may leave anything there, such as
the memory of an earlier query in the rows of a `CASE` without `ELSE`. A table goes into DuckDB by chunks too, its texts
checked as UTF-8 ([benchmarks](../benchmarks.md#tables)).

## Symbols from a table

`table:` in a symbol table of the config adds a symbol for each row, with `RowReader`: `name` gives the name of a
`MainSymbol`. Two rows of one symbol, or more rows than the capacity, fail the start. Symbol types with arrays
(`NN_VSYM`) can't come from a table yet. In code, `addSymbols(store, table, tables)` does the same. A `SymbolIdOf` field
names a symbol of another table by its name, an option its underlying: that table comes first in `symbols:`, or the
start fails.

## Records into a table: columns and paths

The nodes that write records into the tables of other formats take their columns from the records' type
(`RecordSchema`): [PgPublisher](postgresql.md#publisher) and [DuckDbPublisher](duckdb.md#publisher), kdb+ next. First a
column of the symbol's name, if the node has one; then a column for each value of the record, as in a CSV (`price`,
`inner.x`, `levels.2`, without the arrays of a vector record); then a column for each path that `columns` adds.

`columns: { field: column }` renames the column of a field, as above, and may also name a value that isn't one: a path,
which becomes a column of its own, in the order of the map.

```yaml
columns:
  price: px                          # a field, renamed
  riskFlow.maxQty: max_qty           # a field of the symbol that the SymbolIdOf riskFlow names
  riskFlow.name: flow_name           # a field of its parent h, without "h."
  option.underlying.lotSize: lot     # through several symbols
  riskFlow.limits[0].qty: first_qty  # an element of an array of a vector symbol, or of a fixed array
  legs[1].stock: second_stock        # of the arrays of a vector message; a SymbolIdOf at the end: the name
  legs[].qty: qtys                   # all the elements of an array, in one value
```

- A `SymbolIdOf`, a field or at the end of a path, is the name of its symbol.
- `[]`, once in a path, gives all the elements of an array in one value: a JSON array in a table, `[1,2]`, and in
  PostgreSQL an array of its own.
- Null: an index past the elements of the array (those it has, for a vector record), a `SymbolIdOf` of
  `UndefinedSymbol` or of a symbol that its table doesn't have, a field of a level that its symbol hasn't filled yet.
  In an array, each such element is null; a null before the `[]` makes the whole value null.
- The symbols are read when the row is written, on the node's thread, without racing with a fill. The arrays of a
  symbol are read in its table: fill them before the symbol's ID is given to others, as [symbols](symbols.md) asks.
- Each symbol type of a `SymbolIdOf`, a field or on a path, needs a table in the engine. A path that the record
  doesn't have, or a symbol type without a table, fails the start: `columns: message Orders: riskFlow has no field
  maxQ`.
- YAML: quote a path with brackets in a flow map, `{'legs[].qty': qtys}`; block style takes it as it is.

In a table, a column has the type of its values: `bool`; `int` or `uint`, by the sign of the field; `float`;
`string` for a text, the name of a symbol, and `[]`; `timestamp`; `duration`. A column of another type takes them
converted: a `string` any value (its text, as in a CSV), a `float` a number or a bool, an `int` a bool, a time or a
duration (nanoseconds) or an unsigned integer of up to 4 bytes, a `uint` a bool or the ID of a symbol. Another type
can't take them: `the column big (int) can't take the field big (uint64_t)`.

## In code

```cpp
engine.addTable(parseCsv("venues", text));        // or TableBuilder, or a Table filled column by column
const Table &venues = engine.table("venues");      // throws if none; findTable() returns nullptr
```

`Engine::loadTable(entry)` reads an entry of the config. `parseCsv()`, `parseJsonRows()` and `tableFromConfig()` are the
readers of the built-in formats, from a text.

## DuckDB: SQL and Parquet

DuckDB is on by default (`-DNNATIVE_DUCKDB=OFF` to build without it), but not in a build with a sanitizer: the build
downloads the shared library of a release of [DuckDB](https://duckdb.org) (2.0.1), checked against its SHA-256, into
the build folder: about 25 MB for Linux, macOS or Windows, x86-64 or arm64. On Windows, `duckdb.dll` is copied next to
the programs of the build: a program finds it there. `-DNNATIVE_DUCKDB_DIR=folder` takes `duckdb.h` and the library
from a folder instead, for a build without a network. Without DuckDB, the `parquet` and `sql` tables and
`Engine::query()` fail with a message that says so.

Every table is also a table of DuckDB, with its name. A query reads them, the tables that a
[DuckDbPublisher](duckdb.md) writes messages into, what the [setup](duckdb.md#setup-and-extensions) of the database
made or attached (extensions, other databases, a q database), and files with the functions of DuckDB (`read_parquet`,
`read_csv`, `read_json`). Its relative paths are relative to the config file:

```yaml
tables:
  - { name: venues, csv: ref/venues.csv }
  - { name: ticks, parquet: ref/ticks.parquet }
  - name: listed                    # from the two tables above
    sql: >
      SELECT v.name, v.lotSize, t.tick FROM venues v JOIN ticks t ON t.venue = v.name
      WHERE v.country <> 'FR'
symbols:
  - { type: venue, capacity: 64, table: listed }
```

```cpp
const Table found = engine().query("SELECT name FROM venues WHERE country = 'GB'");   // in init(), for example
const std::string values[] = {"GB"};
const Table bound = engine().query("SELECT name FROM venues WHERE country = $1", {}, values);
```

- The values of `$1`, `$2`... are bound in a prepared statement, as texts that DuckDB casts to the types the query
  gives them: a value from a user can't change the query (the [Table plugin](http.md#table) of the HTTP server).
- The database is created at the first query, then gets each table added; a table added later replaces one of its
  name. A node's query is its own: its result has no name and is not added.
- The types of DuckDB become those of the columns: integers `int` (`UBIGINT` is `uint`); `FLOAT`, `DOUBLE`, `DECIMAL`
  and `HUGEINT` `float`; `VARCHAR` and `ENUM` `string`; `TIMESTAMP` (any precision) and `DATE` `timestamp`; `TIME` (since
  midnight) and `INTERVAL` `duration`. An interval of months has no fixed duration: an error. Lists, structs and blobs
  are refused: cast them in the query. Back in DuckDB, `timestamp` is `TIMESTAMP_NS` and `duration` an `INTERVAL`, in
  microseconds.
- DuckDB runs with one thread, and never downloads an extension: Parquet and JSON are in its library.
  `Engine::query()` runs one query at a time, from any thread. It is for the start and for tools, not for the path of
  messages.
- The sanitizers don't see into the library: the ASan and TSan builds of CI have no DuckDB.

## kdb+: a query of q

`kdb` runs a query on a q process at the load, over q's [IPC](kdb.md#messages), and makes a table of its answer: a
table, or a keyed table, whose columns are those of its keys, then those of its values.

```yaml
tables:
  - { name: fees, kdb: "select from fees where active", address: "localhost:5010", user: nn, password: secret }
```

| Option | |
|---|---|
| `address` | host:port of q, required |
| `user`, `password` | the login, if q asks for one (`-u` or `-U`) |
| `timeout` | of the connection, and of the answer: `10s` by default |

The table keeps the message of the answer, and its columns read their cells in it, without a copy: the texts, and the
longs, floats, timespans and booleans without a null. The other columns are copied into a vector of the type of the
column, their nulls null, their times moved from 2000 to 1970:

| q | Column |
|---|---|
| boolean (b) | `bool` |
| byte (x), short (h), int (i), long (j) | `int` |
| real (e), float (f) | `float` |
| timestamp (p), date (d), datetime (z) | `timestamp`: a time out of the years 1678 to 2261 fails the load |
| timespan (n), minute (u), second (v), time (t) | `duration` |
| symbol (s), char (c), a list of strings or chars | `string`: the empty symbol, the char `" "` and the empty string are null |

Another type (a guid, a month, a list of other things...) fails the load, with its row and its column, as an error of q
does. In place, a table loads faster than copied, but keeps the whole message: for a table of 8 columns, 27 ns a row
against 42 copied and 600 from a CSV, and 160 bytes a row against 137 ([benchmarks](../benchmarks.md#tables-from-kdb)).

## Adding a format

A format is a reader, registered with the key that names it in an entry, and the other keys of the entry it reads:

```cpp
native::engine::Table readXml(const native::engine::TableSource &source) {
  native::engine::TableBuilder builder(source.name);
  // source.path(): the value as a path, relative to the config file; source.entry["root"]: an option
  ...
  return builder.finish();
}
NN_REGISTER_TABLE_FORMAT(xml, &readXml, "root")   // { name: items, xml: ref/items.xml, root: items }
```

An error the reader throws fails the start, with the location of the entry in the config.

## Status

Done: tables, the `csv`, `json`, `rows` and `kdb` formats, formats of the registry, rows as records, symbol tables from
a table, records into a table (columns and paths), DuckDB (by default): the tables in DuckDB, `parquet` and `sql`
tables, `Engine::query()`, messages into DuckDB and its files ([DuckDbPublisher](duckdb.md)). Next: symbols with arrays
from a table (from a list column of DuckDB, or the JSON array of a CSV cell).
