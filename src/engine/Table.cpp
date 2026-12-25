#include "native/engine/Table.hpp"

#include "native/engine/Symbol.hpp"

#include <rapidjson/document.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>

namespace native::engine {

namespace {

constexpr std::string_view TypeNames[] = {"bool", "int", "uint", "float", "string", "timestamp", "duration"};

std::string numberText(double value) {
  char buffer[64];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return {buffer, result.ptr};
}

/// rapidjson reads a number exactly, whatever the locale (libc++ before 20 has no std::from_chars for double)
bool parseDouble(std::string_view text, double &value) {
  if (text == "nan" || text == "inf" || text == "-inf") {
    value = text == "nan"
                ? std::numeric_limits<double>::quiet_NaN()
                : (text[0] == '-' ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity());
    return true;
  }
  if (text.empty() || text.size() > 400) {
    return false;
  }
  rapidjson::Document number;
  number.Parse<rapidjson::kParseFullPrecisionFlag>(text.data(), text.size());
  if (number.HasParseError() || !number.IsNumber()) {
    return false;
  }
  value = number.GetDouble();
  return true;
}

template <typename T> bool parseWhole(std::string_view text, T &value) {
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  return !text.empty() && result.ec == std::errc() && result.ptr == text.data() + text.size();
}

/// The form of a number in JSON: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?
bool looksLikeNumber(std::string_view text, bool &integer) {
  size_t i = 0;
  const auto digits = [&] {
    const size_t start = i;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
      ++i;
    }
    return i - start;
  };
  if (i < text.size() && text[i] == '-') {
    ++i;
  }
  const size_t first = i;
  const size_t n = digits();
  if (n == 0 || (n > 1 && text[first] == '0')) {
    return false; // "007" is a code
  }
  integer = true;
  if (i < text.size() && text[i] == '.') {
    ++i;
    integer = false;
    if (digits() == 0) {
      return false;
    }
  }
  if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
    ++i;
    integer = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
      ++i;
    }
    if (digits() == 0) {
      return false;
    }
  }
  return i == text.size();
}

} // namespace

std::string_view columnTypeName(ColumnType type) { return TypeNames[size_t(type)]; }

bool parseColumnType(std::string_view name, ColumnType &type) {
  for (size_t i = 0; i < std::size(TypeNames); ++i) {
    if (TypeNames[i] == name) {
      type = ColumnType(i);
      return true;
    }
  }
  return false;
}

// Table

struct Table::Data {
  std::vector<uint64_t> values;   // the bits of the value, not for String
  std::vector<std::string> texts; // String
  std::vector<bool> nulls;
};

Table::Table(std::string name) : _name(std::move(name)) {}
Table::Table(Table &&) noexcept = default;
Table &Table::operator=(Table &&) noexcept = default;
Table::~Table() = default;

int Table::find(std::string_view column) const {
  for (size_t i = 0; i < _columns.size(); ++i) {
    if (_columns[i].name == column) {
      return int(i);
    }
  }
  return -1;
}

void Table::rename(const std::vector<std::pair<size_t, std::string>> &names) {
  std::vector<std::string> after;
  after.reserve(_columns.size());
  for (const Column &column : _columns) {
    after.push_back(column.name);
  }
  std::vector<bool> renamed(_columns.size());
  for (const auto &[column, name] : names) {
    if (renamed.at(column)) {
      throw std::invalid_argument("table " + _name + ": the column " + _columns[column].name + " is renamed twice");
    }
    renamed[column] = true;
    after[column] = name;
  }
  for (size_t i = 0; i < after.size(); ++i) {
    for (size_t j = i + 1; j < after.size(); ++j) {
      if (after[i] == after[j]) {
        throw std::invalid_argument("table " + _name + " would have two columns " + after[i]);
      }
    }
  }
  for (size_t i = 0; i < after.size(); ++i) {
    _columns[i].name = std::move(after[i]);
  }
}

bool Table::null(size_t row, size_t column) const { return _data[column].nulls[row]; }

uint64_t Table::value(size_t row, size_t column) const {
  const Data &data = _data[column];
  return data.values.empty() ? 0 : data.values[row];
}

double Table::number(size_t row, size_t column) const { return std::bit_cast<double>(value(row, column)); }

std::string_view Table::text(size_t row, size_t column) const {
  const Data &data = _data[column];
  return data.texts.empty() ? std::string_view() : std::string_view(data.texts[row]);
}

std::string Table::toText(size_t row, size_t column) const {
  if (null(row, column)) {
    return {};
  }
  switch (_columns[column].type) {
  case ColumnType::Bool:
    return boolean(row, column) ? "true" : "false";
  case ColumnType::Int:
    return std::to_string(integer(row, column));
  case ColumnType::UInt:
    return std::to_string(unsignedInteger(row, column));
  case ColumnType::Float:
    return numberText(number(row, column));
  case ColumnType::String:
    return std::string(text(row, column));
  case ColumnType::Timestamp:
    return util::formatTimestamp(util::NanoTimestamp(util::NanoDuration(integer(row, column))));
  case ColumnType::Duration:
    return util::formatDuration(util::NanoDuration(integer(row, column)));
  }
  return {};
}

size_t Table::addColumn(std::string name, ColumnType type) {
  if (find(name) >= 0) {
    throw std::invalid_argument("table " + _name + " has two columns " + name);
  }
  Data data;
  if (type == ColumnType::String) {
    data.texts.resize(_rows);
  } else {
    data.values.resize(_rows);
  }
  data.nulls.assign(_rows, true);
  _columns.push_back({std::move(name), type});
  _data.push_back(std::move(data));
  return _columns.size() - 1;
}

size_t Table::addRow() {
  for (size_t i = 0; i < _columns.size(); ++i) {
    Data &data = _data[i];
    if (_columns[i].type == ColumnType::String) {
      data.texts.emplace_back();
    } else {
      data.values.push_back(0);
    }
    data.nulls.push_back(true);
  }
  return _rows++;
}

void Table::set(size_t row, size_t column, ColumnType type, uint64_t bits) {
  if (_columns[column].type != type) {
    throw std::logic_error("table " + _name + ": column " + _columns[column].name + " is " +
                           std::string(columnTypeName(_columns[column].type)) + ", not " +
                           std::string(columnTypeName(type)));
  }
  _data[column].values[row] = bits;
  _data[column].nulls[row] = false;
}

void Table::setBool(size_t row, size_t column, bool value) { set(row, column, ColumnType::Bool, value ? 1 : 0); }
void Table::setInt(size_t row, size_t column, int64_t value) { set(row, column, ColumnType::Int, uint64_t(value)); }
void Table::setUInt(size_t row, size_t column, uint64_t value) { set(row, column, ColumnType::UInt, value); }
void Table::setFloat(size_t row, size_t column, double value) {
  set(row, column, ColumnType::Float, std::bit_cast<uint64_t>(value));
}
void Table::setTimestamp(size_t row, size_t column, util::NanoTimestamp value) {
  set(row, column, ColumnType::Timestamp, uint64_t(value.time_since_epoch().count()));
}
void Table::setDuration(size_t row, size_t column, util::NanoDuration value) {
  set(row, column, ColumnType::Duration, uint64_t(value.count()));
}

void Table::setText(size_t row, size_t column, std::string_view value) {
  if (_columns[column].type != ColumnType::String) {
    set(row, column, ColumnType::String, 0); // throws
  }
  _data[column].texts[row] = value;
  _data[column].nulls[row] = false;
}

void Table::convert(size_t column, ColumnType type) {
  const ColumnType from = _columns[column].type;
  if (from == type) {
    return;
  }
  Data converted;
  converted.nulls = _data[column].nulls;
  if (type == ColumnType::String) {
    converted.texts.resize(_rows);
  } else {
    converted.values.resize(_rows);
  }
  for (size_t row = 0; row < _rows; ++row) {
    if (null(row, column)) {
      continue;
    }
    const std::string text = toText(row, column);
    const auto fail = [&]() {
      throw std::invalid_argument("table " + _name + ", row " + std::to_string(row + 1) + ", column " +
                                  _columns[column].name + ": " + text + " doesn't convert to " +
                                  std::string(columnTypeName(type)));
    };
    uint64_t bits = 0;
    switch (type) {
    case ColumnType::String:
      converted.texts[row] = text;
      break;
    case ColumnType::Bool:
      if (text == "true" || text == "1") {
        bits = 1;
      } else if (text != "false" && text != "0") {
        fail();
      }
      break;
    case ColumnType::Int: {
      int64_t value = 0;
      if (!parseWhole(text, value)) {
        double number = 0;
        if (from != ColumnType::Float || !parseDouble(text, number) || number != std::trunc(number) ||
            number < -9223372036854775808.0 || number >= 9223372036854775808.0) {
          fail();
        }
        value = int64_t(number);
      }
      bits = uint64_t(value);
      break;
    }
    case ColumnType::UInt: {
      uint64_t value = 0;
      if (!parseWhole(text, value)) {
        double number = 0;
        if (from != ColumnType::Float || !parseDouble(text, number) || number != std::trunc(number) || number < 0 ||
            number >= 18446744073709551616.0) {
          fail();
        }
        value = uint64_t(number);
      }
      bits = value;
      break;
    }
    case ColumnType::Float: {
      double value = 0;
      if (!parseDouble(text, value)) {
        fail();
      }
      bits = std::bit_cast<uint64_t>(value);
      break;
    }
    case ColumnType::Timestamp:
    case ColumnType::Duration:
      if (from == ColumnType::Int) {
        bits = value(row, column); // nanoseconds
      } else if (from == ColumnType::String) {
        try {
          bits = uint64_t(type == ColumnType::Timestamp ? util::parseTimestamp(text).time_since_epoch().count()
                                                        : util::parseDuration(text).count());
        } catch (const std::invalid_argument &) {
          fail();
        }
      } else {
        fail();
      }
      break;
    }
    if (type != ColumnType::String) {
      converted.values[row] = bits;
    }
  }
  _data[column] = std::move(converted);
  _columns[column].type = type;
}

// TableBuilder

/// A cell before the type of its column is known
struct TableBuilder::Cell {
  enum class Kind : uint8_t { Null, Bool, Int, UInt, Float, Text } kind = Kind::Null;
  uint64_t bits = 0;
  std::string text; // Text, and the text a number came with
};

struct TableBuilder::Pending {
  std::string name;
  std::vector<std::string> columns;
  std::vector<std::vector<Cell>> rows;

  Cell &cell(size_t column) {
    std::vector<Cell> &row = rows.back();
    if (row.size() <= column) {
      row.resize(column + 1);
    }
    return row[column];
  }
};

TableBuilder::TableBuilder(std::string name) : _pending(std::make_unique<Pending>()) {
  _pending->name = std::move(name);
}

TableBuilder::~TableBuilder() = default;

size_t TableBuilder::column(std::string_view name) {
  std::vector<std::string> &columns = _pending->columns;
  for (size_t i = 0; i < columns.size(); ++i) {
    if (columns[i] == name) {
      return i;
    }
  }
  columns.emplace_back(name);
  return columns.size() - 1;
}

void TableBuilder::addRow() { _pending->rows.emplace_back(); }

void TableBuilder::setCsv(size_t column, std::string_view text) {
  if (text.empty()) {
    return;
  }
  bool integer = false;
  if (text == "true" || text == "false") {
    setBool(column, text == "true");
  } else if (!looksLikeNumber(text, integer)) {
    setText(column, text);
  } else if (int64_t value = 0; integer && parseWhole(text, value)) {
    setInt(column, value);
  } else if (uint64_t value = 0; integer && parseWhole(text, value)) {
    setUInt(column, value);
  } else if (double value = 0; parseDouble(text, value)) {
    setFloat(column, value, text);
  } else {
    setText(column, text);
  }
}

void TableBuilder::setText(size_t column, std::string_view text) {
  Cell &cell = _pending->cell(column);
  cell.kind = Cell::Kind::Text;
  cell.text = text;
}

void TableBuilder::setBool(size_t column, bool value) {
  Cell &cell = _pending->cell(column);
  cell.kind = Cell::Kind::Bool;
  cell.bits = value ? 1 : 0;
}

void TableBuilder::setInt(size_t column, int64_t value) {
  Cell &cell = _pending->cell(column);
  cell.kind = Cell::Kind::Int;
  cell.bits = uint64_t(value);
}

void TableBuilder::setUInt(size_t column, uint64_t value) {
  if (value <= uint64_t(INT64_MAX)) {
    setInt(column, int64_t(value));
    return;
  }
  Cell &cell = _pending->cell(column);
  cell.kind = Cell::Kind::UInt;
  cell.bits = value;
}

void TableBuilder::setFloat(size_t column, double value, std::string_view text) {
  Cell &cell = _pending->cell(column);
  cell.kind = Cell::Kind::Float;
  cell.bits = std::bit_cast<uint64_t>(value);
  cell.text = text;
}

void TableBuilder::setConfig(const std::string &column, const ConfigValue &value) {
  switch (value.kind()) {
  case ConfigValue::Kind::Null:
    break;
  case ConfigValue::Kind::Bool:
    setBool(this->column(column), value.asBool());
    break;
  case ConfigValue::Kind::Int:
    setInt(this->column(column), value.asInt());
    break;
  case ConfigValue::Kind::Double:
    setFloat(this->column(column), value.asDouble());
    break;
  case ConfigValue::Kind::String:
    setText(this->column(column), value.asString());
    break;
  case ConfigValue::Kind::List:
    for (size_t i = 0; i < value.size(); ++i) {
      setConfig(column + "." + std::to_string(i), value[i]);
    }
    break;
  case ConfigValue::Kind::Map:
    for (const std::string &key : value.keys()) {
      setConfig(column + "." + key, value[key]);
    }
    break;
  }
}

Table TableBuilder::finish() {
  using Kind = Cell::Kind;
  Pending &pending = *_pending;
  Table table(pending.name);
  for (const std::vector<Cell> &row : pending.rows) {
    (void)row;
    table.addRow();
  }
  for (size_t column = 0; column < pending.columns.size(); ++column) {
    bool any[6] = {};
    bool negative = false;
    for (const std::vector<Cell> &row : pending.rows) {
      if (column < row.size()) {
        any[size_t(row[column].kind)] = true;
        negative = negative || (row[column].kind == Kind::Int && int64_t(row[column].bits) < 0);
      }
    }
    const bool numbers = any[size_t(Kind::Int)] || any[size_t(Kind::UInt)] || any[size_t(Kind::Float)];
    ColumnType type = ColumnType::Int;
    if (any[size_t(Kind::Text)] || (any[size_t(Kind::Bool)] && numbers)) {
      type = ColumnType::String;
    } else if (any[size_t(Kind::Bool)]) {
      type = ColumnType::Bool;
    } else if (any[size_t(Kind::Float)] || (any[size_t(Kind::UInt)] && negative)) {
      type = ColumnType::Float;
    } else if (any[size_t(Kind::UInt)]) {
      type = ColumnType::UInt;
    }
    const size_t index = table.addColumn(pending.columns[column], type);
    for (size_t r = 0; r < pending.rows.size(); ++r) {
      if (column >= pending.rows[r].size()) {
        continue;
      }
      const Cell &cell = pending.rows[r][column];
      switch (cell.kind) {
      case Kind::Null:
        break;
      case Kind::Bool:
        type == ColumnType::String ? table.setText(r, index, cell.bits != 0 ? "true" : "false")
                                   : table.setBool(r, index, cell.bits != 0);
        break;
      case Kind::Int:
        if (type == ColumnType::String) {
          table.setText(r, index, std::to_string(int64_t(cell.bits)));
        } else if (type == ColumnType::Float) {
          table.setFloat(r, index, double(int64_t(cell.bits)));
        } else if (type == ColumnType::UInt) {
          table.setUInt(r, index, cell.bits);
        } else {
          table.setInt(r, index, int64_t(cell.bits));
        }
        break;
      case Kind::UInt:
        if (type == ColumnType::String) {
          table.setText(r, index, std::to_string(cell.bits));
        } else if (type == ColumnType::Float) {
          table.setFloat(r, index, double(cell.bits));
        } else {
          table.setUInt(r, index, cell.bits);
        }
        break;
      case Kind::Float:
        if (type == ColumnType::String) {
          table.setText(r, index, cell.text.empty() ? numberText(std::bit_cast<double>(cell.bits)) : cell.text);
        } else {
          table.setFloat(r, index, std::bit_cast<double>(cell.bits));
        }
        break;
      case Kind::Text:
        table.setText(r, index, cell.text);
        break;
      }
    }
  }
  pending.rows.clear();
  return table;
}

// RowReader

RowReader::RowReader(const Table &table, const RecordInfo &info, const SymbolTables *tables)
    : _table(&table), _info(&info), _tables(tables) {
  if (info.dims != 0) {
    throw std::logic_error("table " + table.name() + ": " + std::string(info.type) +
                           " is a vector record, which a table doesn't fill");
  }
  std::string missing;
  for (detail::RecordColumn &target : detail::recordColumns(info)) {
    int column = table.find(target.name);
    if (column < 0 && !target.alias.empty()) {
      column = table.find(target.alias);
    }
    if (column < 0) {
      missing += (missing.empty() ? "" : ", ") + (target.alias.empty() ? target.name : target.alias);
      continue;
    }
    _bindings.push_back({std::move(target), size_t(column)});
  }
  if (!missing.empty()) {
    throw std::invalid_argument("table " + table.name() + " has no column " + missing + " for " +
                                std::string(info.type));
  }
}

void RowReader::read(size_t row, void *record) const {
  std::memset(record, 0, _info->size);
  const Table &table = *_table;
  for (const Binding &binding : _bindings) {
    const size_t column = binding.column;
    const Field &field = *binding.target.field;
    void *p = static_cast<std::byte *>(record) + binding.target.offset;
    if (table.null(row, column)) {
      if (field.type == FieldType::SymbolRef) {
        std::memcpy(p, &UndefinedSymbol, 8); // the others 0
      }
      continue;
    }
    const std::string path =
        "table " + table.name() + ", row " + std::to_string(row + 1) + ", column " + table.columns()[column].name;
    switch (table.columns()[column].type) {
    case ColumnType::Bool:
      detail::setFieldBool(field, p, table.boolean(row, column), path);
      break;
    case ColumnType::Int:
      detail::setFieldInt(field, p, table.integer(row, column), path);
      break;
    case ColumnType::UInt:
      detail::setFieldUInt(field, p, table.unsignedInteger(row, column), path);
      break;
    case ColumnType::Float:
      detail::setFieldFloat(field, p, table.number(row, column), path);
      break;
    case ColumnType::String:
      detail::setFieldText(field, p, table.text(row, column), path, _tables);
      break;
    case ColumnType::Timestamp:
    case ColumnType::Duration:
      detail::setFieldNanos(field, p, table.integer(row, column), table.columns()[column].type == ColumnType::Timestamp,
                            path);
      break;
    }
  }
}

namespace {

/// A field of the symbol that a SymbolRef column names, "riskFlow.maxQty", as a column; false if field isn't one
bool symbolField(const std::vector<detail::RecordColumn> &columns,
                 const std::string &field,
                 std::string column,
                 std::vector<detail::RecordColumn> &into) {
  for (size_t dot = field.find('.'); dot != std::string::npos; dot = field.find('.', dot + 1)) {
    const std::string_view prefix = std::string_view(field).substr(0, dot);
    const auto ref = std::ranges::find_if(columns, [&](const detail::RecordColumn &c) {
      return c.ref == nullptr && c.field->type == FieldType::SymbolRef &&
             (c.name == prefix || (!c.alias.empty() && c.alias == prefix));
    });
    if (ref == columns.end()) {
      continue;
    }
    const std::string_view rest = std::string_view(field).substr(dot + 1);
    for (detail::RecordColumn &symbolColumn : detail::recordColumns(ref->field->symbol())) {
      if (symbolColumn.name == rest || (!symbolColumn.alias.empty() && symbolColumn.alias == rest)) {
        symbolColumn.name = std::move(column);
        symbolColumn.alias.clear();
        symbolColumn.ref = ref->field;
        symbolColumn.refOffset = ref->offset;
        into.push_back(std::move(symbolColumn));
        return true;
      }
    }
  }
  return false;
}

} // namespace

void renameColumns(std::vector<detail::RecordColumn> &columns,
                   const ConfigValue &map,
                   std::string_view type,
                   const std::string &location,
                   std::string_view symbolColumn,
                   bool symbolFields) {
  if (!map.isNull() && map.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(map.location(), "columns: a map of fields and their columns, e.g. {price: px}");
  }
  // All at once: the fields are found by their own names, so {a: b, b: a} swaps two columns
  const std::vector<detail::RecordColumn> fields = columns;
  std::vector<bool> renamed(columns.size());
  for (const std::string &field : map.isNull() ? std::vector<std::string>() : map.keys()) {
    const ConfigValue &value = map[field];
    const auto found = std::ranges::find_if(fields, [&](const detail::RecordColumn &column) {
      return column.name == field || (!column.alias.empty() && column.alias == field);
    });
    if (found == fields.end()) {
      if (!symbolFields || !symbolField(fields, field, value.asString(), columns)) {
        throw ConfigError(value.location(), "columns: " + std::string(type) + " has no field " + field);
      }
      if (value.asString().empty()) {
        throw ConfigError(value.location(), "columns: " + field + ": an empty column");
      }
      continue;
    }
    if (value.asString().empty()) {
      throw ConfigError(value.location(), "columns: " + field + ": an empty column");
    }
    const size_t index = size_t(found - fields.begin());
    if (renamed[index]) {
      throw ConfigError(value.location(), "columns: the field " + found->name + " is named twice");
    }
    renamed[index] = true;
    columns[index].name = value.asString();
    columns[index].alias.clear();
  }
  // Two fields of one column: a field renamed to the name of another, or to the symbol's column
  const std::string &where = map.isNull() ? location : map.location();
  for (size_t i = 0; i < columns.size(); ++i) {
    const std::string &name = columns[i].name;
    if (!symbolColumn.empty() && name == symbolColumn) {
      throw ConfigError(where, std::string(type) + ": the column " + name +
                                   " is the symbol's name: give the field another column with columns, or the "
                                   "symbol's column another name with symbol");
    }
    for (size_t j = i + 1; j < columns.size(); ++j) {
      if (columns[j].name == name) {
        throw ConfigError(where, "columns: two fields of " + std::string(type) + " have the column " + name);
      }
    }
  }
}

size_t addSymbols(SymbolStore &store, const Table &table, const SymbolTables *tables) {
  const RecordInfo &info = store.info();
  const RowReader reader(table, info, tables);
  if (table.size() > store.capacity() - store.size()) {
    throw std::invalid_argument("table " + table.name() + " has " + std::to_string(table.size()) +
                                " symbols, the symbol table " + std::string(info.type) + " has room for " +
                                std::to_string(store.capacity() - store.size()));
  }
  std::vector<uint64_t> record((info.size + 7) / 8);
  const uint64_t before = store.size();
  for (size_t row = 0; row < table.size(); ++row) {
    reader.read(row, record.data());
    const SymbolId id = store.intern(record.data(), info.size, info.symbolHash(record.data()), info.symbolEqual);
    if (id < before + row) {
      throw std::invalid_argument("table " + table.name() + ", row " + std::to_string(row + 1) + ": symbol " +
                                  symbolName(info, record.data()) + " is there already" +
                                  (id >= before ? ", in row " + std::to_string(id - before + 1) : ""));
    }
  }
  return table.size();
}

// TableSource

std::string TableSource::dir() const { return configDir(value); }

std::string TableSource::path() const { return configPath(value); }

} // namespace native::engine
