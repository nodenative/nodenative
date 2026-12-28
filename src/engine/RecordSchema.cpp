#include "RecordSchema.hpp"

#include "native/engine/Config.hpp"
#include "native/engine/RecordText.hpp"
#include "native/engine/Symbol.hpp"

#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace native::engine {

RecordSchema::RecordSchema(const RecordInfo &info,
                           const ConfigValue &columns,
                           const SymbolTables &tables,
                           std::string_view what,
                           const std::string &location,
                           std::string symbolColumn)
    : _symbolColumn(std::move(symbolColumn)), _tables(&tables) {
  std::vector<detail::RecordColumn> fields = detail::recordColumns(info);
  std::vector<std::string> sources; // the field of each, before renameColumns() names its column
  for (const detail::RecordColumn &field : fields) {
    sources.push_back(field.name);
  }
  std::vector<Column> paths;
  renameColumns(fields, columns, what, location, _symbolColumn,
                [&](const std::string &path, const std::string &column) {
                  FieldPath value(info, path, tables);
                  const ColumnType type = typeOf(value.field(), value.many());
                  paths.push_back({column, path, std::move(value), type, true});
                });
  for (size_t i = 0; i < fields.size(); ++i) {
    try {
      FieldPath value(fields[i], tables);
      const ColumnType type = typeOf(value.field(), false);
      _columns.push_back({fields[i].name, sources[i], std::move(value), type});
    } catch (const std::invalid_argument &e) {
      throw ConfigError(location, std::string(what) + ": the column " + e.what());
    }
  }
  std::ranges::move(paths, std::back_inserter(_columns));
}

ColumnType RecordSchema::typeOf(const Field &field, bool many) {
  if (many) {
    return ColumnType::String;
  }
  switch (field.type) {
  case FieldType::Bool:
    return ColumnType::Bool;
  case FieldType::Int:
    return ColumnType::Int;
  case FieldType::UInt:
    return ColumnType::UInt;
  case FieldType::Float:
    return ColumnType::Float;
  case FieldType::Timestamp:
    return ColumnType::Timestamp;
  case FieldType::Duration:
    return ColumnType::Duration;
  case FieldType::String:
  case FieldType::SymbolIdOf:
  case FieldType::Record:
    break;
  }
  return ColumnType::String;
}

bool RecordSchema::takes(ColumnType to, const Field &field, bool many) {
  if (to == ColumnType::String || to == typeOf(field, many)) {
    return true;
  }
  if (many) {
    return false;
  }
  switch (to) {
  case ColumnType::Float:
    return field.type == FieldType::Bool || field.type == FieldType::Int || field.type == FieldType::UInt;
  case ColumnType::Int:
    return field.type == FieldType::Bool || (field.type == FieldType::UInt && field.size <= 4) ||
           field.type == FieldType::Timestamp || field.type == FieldType::Duration;
  case ColumnType::UInt:
    return field.type == FieldType::Bool || field.type == FieldType::SymbolIdOf;
  default:
    return false;
  }
}

std::string RecordSchema::describe(const Column &column) {
  return (column.added ? "" : "the field ") + column.source + " (" + detail::fieldTypeName(column.path.field()) +
         (column.path.many() ? "[]" : "") + ")";
}

void RecordSchema::setType(size_t column, ColumnType type) {
  Column &c = _columns.at(column);
  if (!takes(type, c.path.field(), c.path.many())) {
    throw std::invalid_argument("the column " + c.name + " (" + std::string(columnTypeName(type)) + ") can't take " +
                                describe(c));
  }
  c.type = type;
}

Table RecordSchema::table(std::string name) const {
  Table table(std::move(name));
  if (!_symbolColumn.empty()) {
    table.addColumn(_symbolColumn, ColumnType::String);
  }
  for (const Column &column : _columns) {
    table.addColumn(column.name, column.type);
  }
  return table;
}

void RecordSchema::append(Table &table, std::span<const Row> rows) const {
  const size_t first = table.addRows(rows.size());
  size_t c = 0;
  if (!_symbolColumn.empty()) {
    for (size_t r = 0; r < rows.size(); ++r) {
      if (!rows[r].symbol.empty()) {
        table.setText(first + r, 0, rows[r].symbol);
      }
    }
    c = 1;
  }
  for (const Column &column : _columns) {
    if (column.path.direct()) {
      const uint32_t offset = column.path.offset();
      for (size_t r = 0; r < rows.size(); ++r) {
        set(table, first + r, c, column, static_cast<const std::byte *>(rows[r].record) + offset);
      }
    } else if (!column.path.many()) {
      for (size_t r = 0; r < rows.size(); ++r) {
        column.path.walk(
            rows[r].record, rows[r].size,
            [&](const std::byte *p) {
              if (p != nullptr) {
                set(table, first + r, c, column, p);
              }
            },
            [](uint32_t) {});
      }
    } else {
      for (size_t r = 0; r < rows.size(); ++r) {
        bool started = false; // a NULL before the array makes the cell null
        column.path.walk(
            rows[r].record, rows[r].size,
            [&](const std::byte *p) {
              if (!started) {
                return;
              }
              if (_text.size() > 1) {
                _text += ',';
              }
              if (p == nullptr) {
                _text += "null";
              } else {
                detail::appendJsonValue(_text, column.path.field(), p, _tables);
              }
            },
            [&](uint32_t) {
              started = true;
              _text = "[";
            });
        if (started) {
          _text += ']';
          table.setText(first + r, c, _text);
        }
      }
    }
    ++c;
  }
}

namespace {

/// The values of RecordSchema::convert() into a cell of a Table
struct TableSink {
  Table &table;
  size_t row;
  size_t c;
  void boolean(bool value) { table.setBool(row, c, value); }
  void integer(int64_t value) { table.setInt(row, c, value); }
  void unsignedInteger(uint64_t value) { table.setUInt(row, c, value); }
  void number(double value) { table.setFloat(row, c, value); }
  void text(std::string_view value) { table.setText(row, c, value); }
  void timestamp(int64_t nanos) { table.setTimestamp(row, c, util::NanoTimestamp(util::NanoDuration(nanos))); }
  void duration(int64_t nanos) { table.setDuration(row, c, util::NanoDuration(nanos)); }
  void symbol(const SymbolStore &names, SymbolId id) { table.setText(row, c, symbolText(names, id)); }
};

/// Into a Cell
struct CellSink {
  RecordSchema::Cell &cell;
  void boolean(bool value) {
    cell.kind = RecordSchema::Cell::Kind::Bool;
    cell.boolean = value;
  }
  void integer(int64_t value) {
    cell.kind = RecordSchema::Cell::Kind::Int;
    cell.integer = value;
  }
  void unsignedInteger(uint64_t value) {
    cell.kind = RecordSchema::Cell::Kind::UInt;
    cell.unsignedInteger = value;
  }
  void number(double value) {
    cell.kind = RecordSchema::Cell::Kind::Float;
    cell.number = value;
  }
  void text(std::string_view value) {
    cell.kind = RecordSchema::Cell::Kind::Text;
    cell.text = value;
  }
  void timestamp(int64_t nanos) {
    cell.kind = RecordSchema::Cell::Kind::Timestamp;
    cell.integer = nanos;
  }
  void duration(int64_t nanos) {
    cell.kind = RecordSchema::Cell::Kind::Duration;
    cell.integer = nanos;
  }
  void symbol(const SymbolStore &names, SymbolId id) {
    cell.kind = RecordSchema::Cell::Kind::Symbol;
    cell.symbol = id;
    cell.names = &names;
  }
};

} // namespace

template <class Sink> void RecordSchema::convert(Sink &sink, const Column &column, const std::byte *p) const {
  const Field &field = column.path.field();
  switch (field.type) {
  case FieldType::Bool: {
    const bool value = *p != std::byte{0};
    switch (column.type) {
    case ColumnType::Bool:
      return sink.boolean(value);
    case ColumnType::Int:
      return sink.integer(value);
    case ColumnType::UInt:
      return sink.unsignedInteger(value);
    case ColumnType::Float:
      return sink.number(value);
    default:
      break;
    }
    break;
  }
  case FieldType::Int: {
    const int64_t value = detail::loadInt(p, field.size);
    if (column.type == ColumnType::Int) {
      return sink.integer(value);
    }
    if (column.type == ColumnType::Float) {
      return sink.number(double(value));
    }
    break;
  }
  case FieldType::UInt: {
    const uint64_t value = detail::loadUInt(p, field.size);
    if (column.type == ColumnType::UInt) {
      return sink.unsignedInteger(value);
    }
    if (column.type == ColumnType::Int) {
      return sink.integer(int64_t(value)); // up to 4 bytes (takes())
    }
    if (column.type == ColumnType::Float) {
      return sink.number(double(value));
    }
    break;
  }
  case FieldType::Float:
    if (column.type == ColumnType::Float) {
      return sink.number(detail::loadFloat(p, field.size));
    }
    break;
  case FieldType::String: {
    const auto *text = reinterpret_cast<const char *>(p);
    return sink.text(std::string_view(text, size_t(std::find(text, text + field.size, '\0') - text)));
  }
  case FieldType::Timestamp:
  case FieldType::Duration: {
    const int64_t nanos = detail::loadInt(p, 8);
    if (column.type == ColumnType::Timestamp) {
      return sink.timestamp(nanos);
    }
    if (column.type == ColumnType::Duration) {
      return sink.duration(nanos);
    }
    if (column.type == ColumnType::Int) {
      return sink.integer(nanos);
    }
    break;
  }
  case FieldType::SymbolIdOf: {
    const SymbolId id = detail::loadUInt(p, 8);
    const SymbolStore *names = column.path.names();
    if (id == UndefinedSymbol || id >= names->size()) {
      return; // null: no symbol, or none of its table
    }
    if (column.type == ColumnType::UInt) {
      return sink.unsignedInteger(id);
    }
    return sink.symbol(*names, id);
  }
  case FieldType::Record:
    return;
  }
  _text.clear(); // a String column: the text of the value
  detail::appendTextValue(_text, field, p);
  sink.text(_text);
}

void RecordSchema::set(Table &table, size_t row, size_t c, const Column &column, const std::byte *p) const {
  TableSink sink{table, row, c};
  convert(sink, column, p);
}

RecordSchema::Cell RecordSchema::cell(size_t c, const void *record, uint64_t size) const {
  const Column &column = _columns[c];
  Cell cell;
  CellSink sink{cell};
  if (column.path.direct()) {
    convert(sink, column, static_cast<const std::byte *>(record) + column.path.offset());
  } else if (!column.path.many()) {
    column.path.walk(
        record, size,
        [&](const std::byte *p) {
          if (p != nullptr) {
            convert(sink, column, p);
          }
        },
        [](uint32_t) {});
  } else {
    bool started = false; // a NULL before the array makes the cell null
    std::string array;
    column.path.walk(
        record, size,
        [&](const std::byte *p) {
          if (!started) {
            return;
          }
          if (array.size() > 1) {
            array += ',';
          }
          if (p == nullptr) {
            array += "null";
          } else {
            detail::appendJsonValue(array, column.path.field(), p, _tables);
          }
        },
        [&](uint32_t) {
          started = true;
          array = "[";
        });
    if (started) {
      _text = std::move(array) + "]";
      sink.text(_text);
    }
  }
  return cell;
}

} // namespace native::engine
