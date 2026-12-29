#pragma once

#include "../util/NanoTime.hpp"
#include "Config.hpp"
#include "RecordText.hpp"

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

/// Tables of reference data: venues, instruments, fees, limits. The config loads them before the symbol tables and the
/// nodes, from a format of the registry (csv, json, rows inline, others added with NN_REGISTER_TABLE_FORMAT):
///
///   tables:
///     - { name: venues, csv: ref/venues.csv }
///     - { name: fees, json: ref/fees.json, types: { fee: float } }
///     - name: limits
///       rows: [{ symbol: AAPL, max: 100 }, { symbol: MSFT, max: 50 }]
///
/// A table has named columns of one type each, and rows; a cell may be null. It doesn't change once loaded: any thread
/// reads it. Nodes find it with Engine::table(), and read its rows as records with NN_FIELDS (RowReader, rows<T>()).
/// A symbol table of the config can take its symbols from one (table: venues).

namespace native::engine {

class Engine;
class SymbolStore;

enum class ColumnType : uint8_t {
  Bool,
  Int,       ///< int64_t
  UInt,      ///< uint64_t, for the values above INT64_MAX
  Float,     ///< double
  String,    ///< a text of any length
  Timestamp, ///< NanoTimestamp
  Duration,  ///< NanoDuration
};

/// "bool", "int", "uint", "float", "string", "timestamp", "duration"
std::string_view columnTypeName(ColumnType type);
/// The type of a name of columnTypeName(), false if none
bool parseColumnType(std::string_view name, ColumnType &type);

/// The cells of a column (Table::cells<T>()), in the type that the column keeps: bool for Bool, int64_t for Int,
/// Timestamp and Duration (nanoseconds), uint64_t for UInt, double for Float, std::string_view for String. A null cell
/// has 0, or "". A cell is read with a load that doesn't need the bytes to be aligned, so that a column can later keep
/// the bytes of a buffer it was read from, such as a kdb+ message.
template <typename T> class ColumnCells {
public:
  ColumnCells(const std::byte *data, size_t size) : _data(data), _size(size) {}
  size_t size() const { return _size; }
  T operator[](size_t row) const {
    T value;
    std::memcpy(&value, _data + row * sizeof(T), sizeof(T));
    return value;
  }
  /// The cells, sizeof(T) bytes each, one after the other: maybe not aligned
  const std::byte *data() const { return _data; }

private:
  const std::byte *_data;
  size_t _size;
};

/// A table of reference data, kept by column: a column is a vector of the type it keeps (see ColumnCells), and a bit
/// per row for the null cells. The texts of a column are in blocks of the column, its cells views of them. A column may
/// instead keep a buffer that its cells, or the bytes of its texts, are in: a kdb+ message, not copied.
class Table {
public:
  struct Column {
    std::string name;
    ColumnType type;
  };

  explicit Table(std::string name = {});
  Table(Table &&) noexcept;
  Table &operator=(Table &&) noexcept;
  ~Table();

  const std::string &name() const { return _name; }
  void setName(std::string name) { _name = std::move(name); }
  /// Rows
  size_t size() const { return _rows; }
  const std::vector<Column> &columns() const { return _columns; }
  /// The index of a column, -1 if none
  int find(std::string_view column) const;
  /// Gives columns other names, all at once: {a: b, b: a} swaps two. Throws std::invalid_argument when two columns
  /// would have one name, or for a column renamed twice.
  void rename(const std::vector<std::pair<size_t, std::string>> &names);

  // Cells, row < size(), column < columns().size(). The getter of the type of the column: a null cell gives 0, "".
  bool null(size_t row, size_t column) const;
  bool boolean(size_t row, size_t column) const { return value(row, column) != 0; }
  /// Int, and the nanoseconds of a Timestamp or Duration
  int64_t integer(size_t row, size_t column) const { return int64_t(value(row, column)); }
  uint64_t unsignedInteger(size_t row, size_t column) const { return value(row, column); }
  double number(size_t row, size_t column) const;
  std::string_view text(size_t row, size_t column) const;
  /// Its text form, as in a CSV: "" for null
  std::string toText(size_t row, size_t column) const;

  // Columns

  /// The cells of a column, of the type it keeps (see ColumnCells). Throws std::logic_error for another type.
  template <typename T> ColumnCells<T> cells(size_t column) const {
    return ColumnCells<T>(cellBytes(column, cellKindOf<T>()), _rows);
  }
  /// The null cells of a column
  size_t nullCount(size_t column) const;
  /// A bit per row, 1 for a cell with a value, as in Arrow and DuckDB: row r is the bit r % 64 of the word r / 64.
  /// Empty if no cell of the column is null.
  std::span<const uint64_t> validity(size_t column) const;

  /// Rows as records of T (NN_FIELDS), with RowReader: throws std::invalid_argument for a field without a column, or
  /// a cell that doesn't fit its field. Not for vector records. tables: for the text of the symbols of symbol ID fields
  template <typename T> std::vector<T> rows(const SymbolTables *tables = nullptr) const;

  // Building, for the readers of formats

  /// Adds a column, null in the rows already there. Throws std::invalid_argument for a name that is there.
  size_t addColumn(std::string name, ColumnType type);
  /// Adds a column whose size() cells are bytes of a buffer, kept with the table instead of copied: cells of the type
  /// that the column keeps (see ColumnCells; a bool is a byte 0 or 1), maybe not aligned, such as the vectors of a
  /// kdb+ message. valid: a bit per row as in validity(), where a null cell has 0; empty if all have a value. A write
  /// to the column copies its cells first. Throws std::logic_error for a String column (texts are views),
  /// std::invalid_argument for a name that is there or a validity of another size.
  size_t addColumn(std::string name,
                   ColumnType type,
                   std::shared_ptr<const void> buffer,
                   const std::byte *cells,
                   std::vector<uint64_t> valid = {});
  /// Adds a String column of size() texts, views of the bytes of a buffer kept with the table instead of copied: an
  /// empty one is null. Throws std::invalid_argument for a name that is there or another count of texts.
  size_t addColumn(std::string name, std::vector<std::string_view> texts, std::shared_ptr<const void> buffer);
  /// Adds a row of null cells: its index
  size_t addRow();
  /// Adds count rows of null cells: the index of the first
  size_t addRows(size_t count);
  /// Removes the rows, and keeps the columns and the memory of their cells, to be filled again: a batch
  void clearRows();
  /// Sets a cell to a value of the type of its column: throws std::logic_error for another type
  void setBool(size_t row, size_t column, bool value);
  void setInt(size_t row, size_t column, int64_t value);
  void setUInt(size_t row, size_t column, uint64_t value);
  void setFloat(size_t row, size_t column, double value);
  void setText(size_t row, size_t column, std::string_view value);
  void setTimestamp(size_t row, size_t column, util::NanoTimestamp value);
  void setDuration(size_t row, size_t column, util::NanoDuration value);
  /// Sets the cells of a column from the row first, for the readers of formats kept by column (DuckDB): values are of
  /// the type that the column keeps (see ColumnCells), copied, texts too. valid, if given, has a bit per value as in
  /// validity(): a cell without one is null; else all have one. Throws std::logic_error for another type,
  /// std::out_of_range for rows past the last one.
  template <typename T>
  void setCells(size_t column, size_t first, std::span<const T> values, const uint64_t *valid = nullptr) {
    setCellBytes(column, first, values.size(), values.data(), cellKindOf<T>(), valid);
  }
  /// Converts a column to another type: texts are parsed, numbers converted when they fit. Throws
  /// std::invalid_argument with the row and the column for a cell that doesn't convert.
  void convert(size_t column, ColumnType type);

private:
  struct Data;
  /// The types that the columns keep, in the order of the alternatives of Data::cells
  enum class CellKind : uint8_t { Bool, Int, UInt, Float, Text };
  template <typename T> static constexpr CellKind cellKindOf() {
    if constexpr (std::is_same_v<T, bool>) {
      return CellKind::Bool;
    } else if constexpr (std::is_same_v<T, int64_t>) {
      return CellKind::Int;
    } else if constexpr (std::is_same_v<T, uint64_t>) {
      return CellKind::UInt;
    } else if constexpr (std::is_same_v<T, double>) {
      return CellKind::Float;
    } else {
      static_assert(std::is_same_v<T, std::string_view>, "a column keeps bool, int64_t, uint64_t, double or texts");
      return CellKind::Text;
    }
  }
  uint64_t value(size_t row, size_t column) const;
  void set(size_t row, size_t column, ColumnType type, uint64_t bits);
  [[noreturn]] void wrongType(size_t column, std::string_view type) const;
  const std::byte *cellBytes(size_t column, CellKind kind) const;
  void
  setCellBytes(size_t column, size_t first, size_t count, const void *values, CellKind kind, const uint64_t *valid);

  std::string _name;
  std::vector<Column> _columns;
  std::vector<Data> _data; // by column
  size_t _rows = 0;
};

/// Builds a table from cells whose types are not known before: CSV texts, JSON values, the values of the config. Each
/// column takes the type of its values: integers Int (UInt above INT64_MAX), with a number that is not an integer
/// Float, true and false Bool, else String, where the other values keep their text. A text from a CSV is a number if
/// it has the form of one, without a leading 0 ("007" stays a text); a text of JSON or the config stays a text.
class TableBuilder {
public:
  explicit TableBuilder(std::string name);
  ~TableBuilder();
  /// The index of a column, added if new
  size_t column(std::string_view name);
  /// Starts a row: the cells not set are null
  void addRow();
  /// A cell of the row, from a CSV: "" is null
  void setCsv(size_t column, std::string_view text);
  void setText(size_t column, std::string_view text);
  void setBool(size_t column, bool value);
  void setInt(size_t column, int64_t value);
  void setUInt(size_t column, uint64_t value);
  void setFloat(size_t column, double value, std::string_view text = {});
  /// The values of the config: a map gives columns "key.inner", a list "key.0", "key.1"...
  void setConfig(const std::string &column, const ConfigValue &value);
  Table finish();

private:
  struct Cell;
  struct Pending;
  std::unique_ptr<Pending> _pending;
};

/// Reads the rows of a table as records of one type (NN_FIELDS): each field from the column of its name in a CSV
/// ("price", "inner.x", "values.2"). In a symbol, the fields of its parent h also go without "h.": "name". The cell is
/// converted to the type of the field: a text is parsed, a number must fit; a null cell leaves the default of the field
/// (RecordInfo::defaults: 0 in a symbol). A SymbolIdOf is the text of a symbol, looked up in its table of tables, or
/// its ID; UndefinedSymbol for a null cell.
class RowReader {
public:
  /// Throws std::invalid_argument for a field without a column, std::logic_error for a type without NN_FIELDS or a
  /// vector record
  RowReader(const Table &table, const RecordInfo &info, const SymbolTables *tables = nullptr);
  /// Gives the record its defaults (info.size bytes), then sets its fields. Throws std::invalid_argument "table venues,
  /// row 3, column tick: ..."
  void read(size_t row, void *record) const;

private:
  struct Binding {
    detail::RecordColumn target;
    size_t column;
  };
  const Table *_table;
  const RecordInfo *_info;
  const SymbolTables *_tables;
  std::vector<Binding> _bindings;
};

template <typename T> std::vector<T> Table::rows(const SymbolTables *tables) const {
  const RowReader reader(*this, RecordInfoOf<T>::get(), tables);
  std::vector<T> records(size());
  for (size_t row = 0; row < size(); ++row) {
    reader.read(row, &records[row]);
  }
  return records;
}

/// The optional map `columns: {field: column}` of a config, e.g. {price: px, inner.x: inner_x, levels[2]: l2}: renames
/// the columns of a record (recordColumns()) whose field the map names, an element as "levels.2" or "levels[2]"; the
/// others keep the name of their field. symbolColumn, if given, is the column of the symbol's name, which no field may
/// take. With others, the map may also name what isn't one of these columns: others(field, column) takes it as a column
/// of its own, or throws std::invalid_argument "why" (PgPublisher: a path, {riskFlow.maxQty: max_qty}). Throws
/// ConfigError, at location when the map isn't given, for a field that type doesn't have, an empty column, or two
/// fields of one column.
void renameColumns(std::vector<detail::RecordColumn> &columns,
                   const ConfigValue &map,
                   std::string_view type,
                   const std::string &location,
                   std::string_view symbolColumn = {},
                   const std::function<void(const std::string &field, const std::string &column)> &others = {});

/// Adds a symbol to the store for each row, with RowReader. Throws std::invalid_argument for two rows of one symbol,
/// or more rows than the room left. Returns the number of symbols added.
size_t addSymbols(SymbolStore &store, const Table &table, const SymbolTables *tables = nullptr);

/// Where a table of the config comes from, for the reader of its format
struct TableSource {
  const std::string &name; ///< of the table
  const std::string &format;
  const ConfigValue &entry; ///< of the config: its options
  const ConfigValue &value; ///< entry[format]: a path, or the rows
  Engine &engine;

  /// value as a path: relative to the folder of the config file
  std::string path() const;
  /// The folder of the config file, empty if unknown
  std::string dir() const;
};

/// SQL over the tables: DuckDB with -DNNATIVE_DUCKDB=ON (DuckDb.cpp), see doc/engine/tables.md. One object is used by
/// one thread at a time.
class TableDatabase {
public:
  virtual ~TableDatabase() = default;
  /// Adds a table, with its name; one of the name already there is replaced
  virtual void add(const Table &table) = 0;
  /// Runs a query, whose relative paths are relative to dir (empty: the current folder), and returns its result. The
  /// params are the values of its parameters $1, $2... as texts, which the database casts to the types the query
  /// gives them: values, never SQL. Throws std::invalid_argument with the error of the query.
  virtual Table query(std::string_view sql, const std::string &dir, std::span<const std::string> params = {}) = 0;
  /// Runs statements (SET, INSTALL and LOAD of an extension, ATTACH, CREATE...), whose relative paths are relative to
  /// dir, and drops their results, of any type. Throws std::invalid_argument with the error of a statement.
  virtual void execute(std::string_view sql, const std::string &dir) = 0;
};

/// Reads a table of a format: Registry::addTableFormat()
using TableFormatReader = Table (*)(const TableSource &source);

// The built-in formats, which throw std::invalid_argument "where:line: why"

/// csv: a header with the names of the columns, then a row per line (RFC 4180: quoted cells may have the delimiter, ""
/// for a quote, line breaks). An empty cell is null.
Table parseCsv(std::string name, std::string_view text, char delimiter = ',', const std::string &where = "csv");
/// json: an array of objects, or an object per line (JSON lines). A key is a column; an object inside gives columns
/// "key.inner", an array "key.0", "key.1"... null and missing keys are null.
Table parseJsonRows(std::string name, std::string_view text, const std::string &where = "json");
/// rows: a list of maps of the config, like the objects of json. Throws ConfigError.
Table tableFromConfig(std::string name, const ConfigValue &rows);

} // namespace native::engine
