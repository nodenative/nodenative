# Tables of reference data

Reference data is what an application reads at its start and doesn't change while it runs: venues, instruments, fees,
limits. The config loads it into tables, before the symbol tables and the nodes. A symbol table can take its symbols
from a table, and nodes read the tables from any thread.

```yaml
tables:
  - { name: venues, csv: ref/venues.csv }               # relative to the config file
  - { name: fees, json: ref/fees.jsonl, types: { fee: float } }
  - name: limits
    rows:                                               # in the config
      - { symbol: AAPL, max: 100, window: 1s }
      - { symbol: MSFT, max: 50 }
symbols:
  - { type: venue, capacity: 64, table: venues }        # a symbol per row
```

Each entry has a `name` and one format key, whose value the reader of the format reads: a path, or the rows. `types`
gives the type of some columns. The formats are in the registry: `csv`, `json` and `rows` are built in, and an
application adds others (below).

## Formats

| Key | Value | Options |
|---|---|---|
| `csv` | A file: a header with the names of the columns, then a row per line. RFC 4180: a quoted cell may have the delimiter, `""` for a quote, and line breaks. An empty cell is null. | `delimiter`: one character, default `,` |
| `json` | A file: an array of objects, or an object per line (JSON lines). A key is a column. An object inside gives the columns `key.inner`, an array `key.0`, `key.1`... `null` and missing keys are null. | |
| `rows` | A list of maps in the config, read like the objects of `json` | |

## Columns and their types

A table has named columns, each of one type, and rows. A cell may be null. The types are `bool`, `int` (int64_t),
`uint` (uint64_t, for the values above INT64_MAX), `float` (double), `string`, `timestamp` and `duration`.

A reader that doesn't know the types, such as `csv`, gives each column the type of its values (`TableBuilder`):

- Integers make an `int` column, or `uint` above INT64_MAX. With a number that is not an integer, the column is `float`.
- `true` and `false` make a `bool` column.
- Anything else makes a `string` column, where the numbers keep their text.
- A cell of a CSV is a number when it has the form of one, without a leading 0: `007` stays a text. A text of JSON or of
  the config (quoted in YAML) stays a text.

`types: { column: type }` converts a column after the reader: texts are parsed (`2025-12-20T10:00:00Z`, `1.5s`), and
numbers are converted when they fit. A cell that doesn't convert fails the start, with its row and column.

## Rows as records

`RowReader` reads the rows into records with `NN_FIELDS`. Each field comes from the column of its name, the name of its
column in a CSV: `price`, `inner.x`, `levels.0`. In a symbol, the fields of its parent `h` also go without `h.`:
`name` for `h.name`. The cell is converted to the type of the field: a text is parsed, and a number must fit. A null
cell leaves 0. Columns without a field are ignored; a field without a column is an error.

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

## Symbols from a table

`table:` in a symbol table of the config adds a symbol for each row, with `RowReader`: `name` gives the name of a
`MainSymbol`. Two rows of one symbol, or more rows than the capacity, fail the start. Symbol types with arrays
(`NN_VSYM`) can't come from a table yet. In code, `addSymbols(store, table)` does the same.

## In code

```cpp
engine.addTable(parseCsv("venues", text));        // or TableBuilder, or a Table filled column by column
const Table &venues = engine.table("venues");      // throws if none; findTable() returns nullptr
```

`Engine::loadTable(entry)` reads an entry of the config. `parseCsv()`, `parseJsonRows()` and `tableFromConfig()` are the
readers of the built-in formats, from a text.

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

Done: tables, the `csv`, `json` and `rows` formats, formats of the registry, rows as records, symbol tables from a table.
Next: DuckDB, optional (`-DNNATIVE_DUCKDB=ON`, a prebuilt library): every table is also a table of DuckDB, the
`parquet` format, and `sql` tables, from a query over the tables and files.
