#pragma once

// The columns that the records of a type give to a table of another format: PostgreSQL, DuckDB, a CSV, kdb+.
// Internal: not installed with the headers.

#include "FieldPath.hpp"
#include "native/engine/Table.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

class ConfigValue;

/// The columns of a table that the records of a type fill: the column of the name of their symbol, if it has one, then
/// a column for each value of the record (recordColumns(): "price", "inner.x", "levels.2"), renamed by the config's map
/// `columns: {field: column}`, then a column for each path that the map names ({riskFlow.maxQty: max_qty}, FieldPath).
///
/// In a Table (table(), append()), a column has the type of its values (typeOf()) unless setType() changes it.
class RecordSchema {
public:
  struct Column {
    std::string name;   ///< of the column
    std::string source; ///< its field or its path in the config, for the errors: "price", "riskFlow.maxQty"
    FieldPath path;
    ColumnType type;    ///< in a Table
    bool added = false; ///< a path that the config adds, not a value of the record
  };

  /// columns: the map of the config, if given (else location, of the config's entry, is the place of its errors).
  /// what: the records, for the errors: "message Order". symbolColumn: the column of the symbol's name, empty for
  /// none. Throws ConfigError for a column or a path that the records don't have, or a SymbolIdOf whose symbols have
  /// no table.
  RecordSchema(const RecordInfo &info,
               const ConfigValue &columns,
               const SymbolTables &tables,
               std::string_view what,
               const std::string &location,
               std::string symbolColumn = {});

  /// Empty for none
  const std::string &symbolColumn() const { return _symbolColumn; }
  /// Without the symbol's
  const std::vector<Column> &columns() const { return _columns; }

  /// The type of the values of a field in a Table: the field's own, String for a SymbolIdOf (the name of its symbol)
  /// and with [] (many: a JSON array, [1,2])
  static ColumnType typeOf(const Field &field, bool many);
  /// Whether a column of type `to` takes the values of a field: the type of typeOf(); a String any (their text, as in
  /// a CSV); a Float a number or a bool; an Int a bool, an Int, a UInt of up to 4 bytes, a time or a duration
  /// (nanoseconds); a UInt a bool, a UInt, the ID of a symbol
  static bool takes(ColumnType to, const Field &field, bool many);
  /// What a column takes, for the errors: "the field price (int64_t)", or a path, "legs[].qty (int64_t[])"
  static std::string describe(const Column &column);
  /// Changes the type of a column (an index of columns()) in a Table: throws std::invalid_argument "why" for a type
  /// that doesn't take its values (takes())
  void setType(size_t column, ColumnType type);

  /// A record to append to a table: the name of its symbol, null if empty; the record, size bytes, its arrays included
  struct Row {
    std::string_view symbol;
    const void *record;
    uint64_t size;
  };

  /// An empty table of these columns, that of the symbol's name first (String)
  Table table(std::string name) const;
  /// Appends a row for each record to a table of table(): the symbol's name, then the value of each column, null where
  /// its path is NULL. The rows are added at once, then their cells column by column. From one thread at a time
  /// (FieldPath).
  void append(Table &table, std::span<const Row> rows) const;
  /// One record
  void append(Table &table, std::string_view symbol, const void *record, uint64_t size) const {
    const Row row{symbol, record, size};
    append(table, std::span<const Row>(&row, 1));
  }

  /// The value of a column of one record, in the type of the column, for a writer that builds no Table (kdb+): what
  /// append() puts in its cell. A SymbolIdOf in a String column is a Symbol: its ID and its table, for a writer that
  /// keeps the texts of the names.
  struct Cell {
    enum class Kind : uint8_t { Null, Bool, Int, UInt, Float, Text, Symbol, Timestamp, Duration };
    Kind kind = Kind::Null;
    union {
      bool boolean;
      int64_t integer = 0; ///< Int, and the nanoseconds of a Timestamp or a Duration
      uint64_t unsignedInteger;
      double number;
    };
    std::string_view text;              ///< valid until the next call
    SymbolId symbol = UndefinedSymbol;  ///< Symbol
    const SymbolStore *names = nullptr; ///< Symbol: the table of the ID
  };
  /// column: an index of columns(). From one thread at a time.
  Cell cell(size_t column, const void *record, uint64_t size) const;

private:
  void set(Table &table, size_t row, size_t c, const Column &column, const std::byte *p) const;
  /// A value of a field into a sink of the column's type (a cell of a Table, a Cell)
  template <class Sink> void convert(Sink &sink, const Column &column, const std::byte *p) const;

  std::string _symbolColumn;
  std::vector<Column> _columns;
  const SymbolTables *_tables; // for the names of the symbols in a JSON array
  mutable std::string _text;   // a text, or a JSON array, before the table copies it
};

} // namespace native::engine
