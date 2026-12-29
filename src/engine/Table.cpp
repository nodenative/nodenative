#include "native/engine/Table.hpp"

#include "native/engine/Symbol.hpp"
#include "native/util/Cpu.hpp"

#include <rapidjson/document.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <variant>

namespace native::engine {

namespace {

const std::string NoPath; // an error of a setter without the place of its value, which RowReader::read() adds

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

namespace {

/// The texts of a String column: views of bytes kept in blocks, which grow up to 64 KiB, so that a small table stays
/// small. A cell set again leaves its old text in its block: a table is built once.
struct Texts {
  std::vector<std::string_view> views;
  std::vector<std::unique_ptr<char[]>> blocks;
  char *next = nullptr; // the room left in a block
  size_t left = 0;
  size_t blockSize = 128;
  char *arena = nullptr; // the block of the small texts, of arenaSize bytes
  size_t arenaSize = 0;

  std::string_view keep(std::string_view text) {
    if (text.empty()) {
      return {};
    }
    if (text.size() > left) {
      blockSize = std::min<size_t>(blockSize * 2, 64 * 1024);
      if (text.size() > blockSize / 4) {
        // A block of its own: the room left in the other one stays for the next texts
        blocks.push_back(std::make_unique_for_overwrite<char[]>(text.size()));
        std::memcpy(blocks.back().get(), text.data(), text.size());
        return {blocks.back().get(), text.size()};
      }
      blocks.push_back(std::make_unique_for_overwrite<char[]>(blockSize));
      arena = next = blocks.back().get();
      arenaSize = left = blockSize;
    }
    std::memcpy(next, text.data(), text.size());
    const std::string_view kept(next, text.size());
    next += text.size();
    left -= text.size();
    return kept;
  }

  /// No text: the block of the small ones is kept for the next
  void clear() {
    views.clear();
    std::unique_ptr<char[]> kept;
    for (std::unique_ptr<char[]> &block : blocks) {
      if (block.get() == arena) {
        kept = std::move(block);
      }
    }
    blocks.clear();
    if (kept != nullptr) {
      blocks.push_back(std::move(kept));
    } else {
      arena = nullptr;
      arenaSize = 0;
    }
    next = arena;
    left = arenaSize;
  }
};

constexpr size_t wordsOf(size_t rows) { return (rows + 63) / 64; }

} // namespace

struct Table::Data {
  /// The cells, in the order of CellKind: Bool 0 or 1, Int (and Timestamp, Duration), UInt, Float, String
  std::variant<std::vector<uint8_t>, std::vector<int64_t>, std::vector<uint64_t>, std::vector<double>, Texts> cells;
  std::vector<uint64_t> valid; // a bit per row, 1 for a value; 0 after the last row
  size_t nulls = 0;
  std::byte *bytes = nullptr; // the cells: the data() of their vector, set when it grows (a move keeps it)
  // A buffer kept with the column: the bytes of its texts, or its cells (borrowed, rows of them), in place of the
  // vector, which is empty
  std::shared_ptr<const void> buffer;
  bool borrowed = false;
  size_t rows = 0;

  CellKind kind() const { return CellKind(cells.index()); }

  /// Before a write: borrowed cells copied into the vector, the buffer let go. Only the test inline: the copy, inlined
  /// into the setters, made each write save 6 registers (GCC -O3 -flto); setBits() jumps to its own copy
  void own() {
    if (borrowed) [[unlikely]] {
      copyBorrowed();
    }
  }
  NN_NOINLINE NN_COLD void ownThenSetBits(size_t row, uint64_t bits) {
    copyBorrowed();
    setBits(row, bits);
  }
  NN_NOINLINE NN_COLD void copyBorrowed() {
    std::visit(
        [&](auto &kept) {
          if constexpr (!std::is_same_v<std::remove_reference_t<decltype(kept)>, Texts>) {
            using T = typename std::remove_reference_t<decltype(kept)>::value_type;
            kept.resize(rows);
            std::memcpy(kept.data(), bytes, rows * sizeof(T));
          }
        },
        cells);
    borrowed = false;
    buffer.reset();
    setBytes();
  }

  void setBytes() {
    std::visit(
        [&](auto &kept) {
          if constexpr (std::is_same_v<std::remove_reference_t<decltype(kept)>, Texts>) {
            bytes = reinterpret_cast<std::byte *>(kept.views.data());
          } else {
            bytes = reinterpret_cast<std::byte *>(kept.data());
          }
        },
        cells);
  }

  template <typename T> T &at(size_t row) { return reinterpret_cast<T *>(bytes)[row]; }
  template <typename T> const T &at(size_t row) const { return reinterpret_cast<const T *>(bytes)[row]; }
  /// The bits of a cell of 8 bytes: an int64_t, a uint64_t or a double
  uint64_t bitsAt(size_t row) const {
    uint64_t bits;
    std::memcpy(&bits, bytes + row * 8, 8);
    return bits;
  }

  /// rows null cells
  void reset(ColumnType type, size_t rows) {
    switch (type) {
    case ColumnType::Bool:
      cells.emplace<std::vector<uint8_t>>(rows);
      break;
    case ColumnType::Int:
    case ColumnType::Timestamp:
    case ColumnType::Duration:
      cells.emplace<std::vector<int64_t>>(rows);
      break;
    case ColumnType::UInt:
      cells.emplace<std::vector<uint64_t>>(rows);
      break;
    case ColumnType::Float:
      cells.emplace<std::vector<double>>(rows);
      break;
    case ColumnType::String:
      cells.emplace<Texts>().views.resize(rows);
      break;
    }
    valid.assign(wordsOf(rows), 0);
    nulls = rows;
    setBytes();
  }

  void resize(size_t rows) {
    own();
    std::visit(
        [&](auto &kept) {
          if constexpr (std::is_same_v<std::remove_reference_t<decltype(kept)>, Texts>) {
            kept.views.resize(rows);
          } else {
            kept.resize(rows);
          }
        },
        cells);
    valid.resize(wordsOf(rows), 0);
    setBytes();
  }

  bool has(size_t row) const { return (valid[row / 64] >> (row % 64) & 1) != 0; }

  void setValid(size_t row) {
    uint64_t &word = valid[row / 64];
    const uint64_t bit = uint64_t(1) << (row % 64);
    if ((word & bit) == 0) {
      word |= bit;
      --nulls;
    }
  }

  void setBits(size_t row, uint64_t bits) {
    if (borrowed) [[unlikely]] {
      return ownThenSetBits(row, bits); // a tail call: the writes save no register for it
    }
    switch (kind()) {
    case CellKind::Bool:
      at<uint8_t>(row) = bits != 0 ? 1 : 0;
      break;
    case CellKind::Int:
    case CellKind::UInt:
    case CellKind::Float:
      std::memcpy(bytes + row * 8, &bits, 8);
      break;
    case CellKind::Text:
      break;
    }
    setValid(row);
  }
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

bool Table::null(size_t row, size_t column) const { return !_data[column].has(row); }

uint64_t Table::value(size_t row, size_t column) const {
  const Data &data = _data[column];
  switch (data.kind()) {
  case CellKind::Bool:
    return data.at<uint8_t>(row);
  case CellKind::Int:
  case CellKind::UInt:
  case CellKind::Float:
    return data.bitsAt(row);
  case CellKind::Text:
    break;
  }
  return 0;
}

double Table::number(size_t row, size_t column) const { return std::bit_cast<double>(value(row, column)); }

std::string_view Table::text(size_t row, size_t column) const {
  const Data &data = _data[column];
  return data.kind() == CellKind::Text ? data.at<std::string_view>(row) : std::string_view();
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

size_t Table::nullCount(size_t column) const { return _data[column].nulls; }

std::span<const uint64_t> Table::validity(size_t column) const {
  const Data &data = _data[column];
  return data.nulls == 0 ? std::span<const uint64_t>() : std::span<const uint64_t>(data.valid);
}

size_t Table::addColumn(std::string name, ColumnType type) {
  if (find(name) >= 0) {
    throw std::invalid_argument("table " + _name + " has two columns " + name);
  }
  Data data;
  data.reset(type, _rows);
  _columns.push_back({std::move(name), type});
  _data.push_back(std::move(data));
  return _columns.size() - 1;
}

size_t Table::addColumn(std::string name,
                        ColumnType type,
                        std::shared_ptr<const void> buffer,
                        const std::byte *cells,
                        std::vector<uint64_t> valid) {
  if (type == ColumnType::String) {
    throw std::logic_error("table " + _name + ": column " + name + ": the texts of a buffer are views of it");
  }
  if (!valid.empty() && valid.size() != wordsOf(_rows)) {
    throw std::invalid_argument("table " + _name + ": column " + name + ": " + std::to_string(valid.size()) +
                                " words of validity for " + std::to_string(_rows) + " rows");
  }
  if (find(name) >= 0) {
    throw std::invalid_argument("table " + _name + " has two columns " + name);
  }
  Data data;
  data.reset(type, 0);
  data.buffer = std::move(buffer);
  data.borrowed = true;
  data.rows = _rows;
  data.bytes = const_cast<std::byte *>(cells); // own() copies them before a write
  if (valid.empty()) {
    valid.assign(wordsOf(_rows), ~uint64_t(0));
  }
  if (_rows % 64 != 0) {
    valid.back() &= (uint64_t(1) << (_rows % 64)) - 1; // 0 after the last row
  }
  size_t values = 0;
  for (const uint64_t word : valid) {
    values += size_t(std::popcount(word));
  }
  data.valid = std::move(valid);
  data.nulls = _rows - values;
  _columns.push_back({std::move(name), type});
  _data.push_back(std::move(data));
  return _columns.size() - 1;
}

size_t Table::addColumn(std::string name, std::vector<std::string_view> texts, std::shared_ptr<const void> buffer) {
  if (texts.size() != _rows) {
    throw std::invalid_argument("table " + _name + ": column " + name + ": " + std::to_string(texts.size()) +
                                " texts for " + std::to_string(_rows) + " rows");
  }
  if (find(name) >= 0) {
    throw std::invalid_argument("table " + _name + " has two columns " + name);
  }
  Data data;
  data.reset(ColumnType::String, 0);
  data.valid.assign(wordsOf(_rows), 0);
  for (size_t row = 0; row < _rows; ++row) {
    if (texts[row].empty()) {
      texts[row] = {}; // a null cell is ""
      ++data.nulls;
    } else {
      data.valid[row / 64] |= uint64_t(1) << (row % 64);
    }
  }
  std::get<Texts>(data.cells).views = std::move(texts);
  data.buffer = std::move(buffer);
  data.setBytes();
  _columns.push_back({std::move(name), ColumnType::String});
  _data.push_back(std::move(data));
  return _columns.size() - 1;
}

size_t Table::addRow() { return addRows(1); }

void Table::clearRows() {
  for (Data &data : _data) {
    if (Texts *texts = std::get_if<Texts>(&data.cells)) {
      texts->clear();
    }
    if (data.borrowed) { // nothing to copy
      data.borrowed = false;
      data.rows = 0;
      data.setBytes();
    }
    data.buffer.reset();
    data.resize(0);
    data.nulls = 0;
  }
  _rows = 0;
}

size_t Table::addRows(size_t count) {
  for (Data &data : _data) {
    data.resize(_rows + count);
    data.nulls += count;
  }
  const size_t first = _rows;
  _rows += count;
  return first;
}

void Table::wrongType(size_t column, std::string_view type) const {
  throw std::logic_error("table " + _name + ": column " + _columns[column].name + " is " +
                         std::string(columnTypeName(_columns[column].type)) + ", not " + std::string(type));
}

void Table::set(size_t row, size_t column, ColumnType type, uint64_t bits) {
  if (_columns[column].type != type) {
    wrongType(column, columnTypeName(type));
  }
  _data[column].setBits(row, bits);
}

const std::byte *Table::cellBytes(size_t column, CellKind kind) const {
  static constexpr std::string_view Kept[] = {"bool", "int64_t", "uint64_t", "double", "texts"};
  const Data &data = _data[column];
  if (data.kind() != kind) {
    wrongType(column, "kept as " + std::string(Kept[size_t(kind)]));
  }
  return data.bytes;
}

void Table::setCellBytes(
    size_t column, size_t first, size_t count, const void *values, CellKind kind, const uint64_t *valid) {
  cellBytes(column, kind); // throws for another type
  if (first > _rows || count > _rows - first) {
    throw std::out_of_range("table " + _name + ": rows " + std::to_string(first) + " to " +
                            std::to_string(first + count) + " of " + std::to_string(_rows));
  }
  Data &data = _data[column];
  data.own();
  const auto has = [valid](size_t i) { return valid == nullptr || (valid[i / 64] >> (i % 64) & 1) != 0; };
  if (kind == CellKind::Text) {
    Texts &texts = std::get<Texts>(data.cells);
    const auto *in = static_cast<const std::string_view *>(values);
    for (size_t i = 0; i < count; ++i) {
      texts.views[first + i] = has(i) ? texts.keep(in[i]) : std::string_view();
    }
  } else if (kind == CellKind::Bool) {
    const auto *in = static_cast<const bool *>(values);
    uint8_t *out = std::get<0>(data.cells).data() + first;
    for (size_t i = 0; i < count; ++i) {
      out[i] = has(i) && in[i] ? 1 : 0;
    }
  } else {
    auto *out = const_cast<std::byte *>(cellBytes(column, kind)) + first * 8;
    std::memcpy(out, values, count * 8);
    for (size_t i = 0; valid != nullptr && i < count; ++i) {
      if (!has(i)) {
        std::memset(out + i * 8, 0, 8); // a null cell has 0
      }
    }
  }
  // The bits of the rows, and the count of the nulls
  size_t nulls = data.nulls;
  for (size_t i = 0; i < count; ++i) {
    uint64_t &word = data.valid[(first + i) / 64];
    const uint64_t bit = uint64_t(1) << ((first + i) % 64);
    const bool had = (word & bit) != 0;
    word = has(i) ? word | bit : word & ~bit;
    nulls = nulls + size_t(had) - size_t(has(i));
  }
  data.nulls = nulls;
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
    wrongType(column, columnTypeName(ColumnType::String));
  }
  Data &data = _data[column];
  Texts &texts = std::get<Texts>(data.cells);
  texts.views[row] = texts.keep(value);
  data.setValid(row);
}

void Table::convert(size_t column, ColumnType type) {
  const ColumnType from = _columns[column].type;
  if (from == type) {
    return;
  }
  Data converted;
  converted.reset(type, _rows);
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
    case ColumnType::String: {
      Texts &texts = std::get<Texts>(converted.cells);
      texts.views[row] = texts.keep(text);
      break;
    }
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
    if (type == ColumnType::String) {
      converted.setValid(row);
    } else {
      converted.setBits(row, bits);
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
  table.addRows(pending.rows.size());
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
  setDefaults(*_info, record, 0);
  const Table &table = *_table;
  for (const Binding &binding : _bindings) {
    const size_t column = binding.column;
    const Field &field = *binding.target.field;
    void *p = static_cast<std::byte *>(record) + binding.target.offset;
    if (table.null(row, column)) {
      if (field.type == FieldType::SymbolIdOf) {
        std::memcpy(p, &UndefinedSymbol, 8); // the others keep their defaults (0 in a symbol)
      }
      continue;
    }
    // The setters throw their error without a path, which the catch adds: a path for each cell cost more than the read
    try {
      switch (table.columns()[column].type) {
      case ColumnType::Bool:
        detail::setFieldBool(field, p, table.boolean(row, column), NoPath);
        break;
      case ColumnType::Int:
        detail::setFieldInt(field, p, table.integer(row, column), NoPath);
        break;
      case ColumnType::UInt:
        detail::setFieldUInt(field, p, table.unsignedInteger(row, column), NoPath);
        break;
      case ColumnType::Float:
        detail::setFieldFloat(field, p, table.number(row, column), NoPath);
        break;
      case ColumnType::String:
        detail::setFieldText(field, p, table.text(row, column), NoPath, _tables);
        break;
      case ColumnType::Timestamp:
      case ColumnType::Duration:
        detail::setFieldNanos(field, p, table.integer(row, column),
                              table.columns()[column].type == ColumnType::Timestamp, NoPath);
        break;
      }
    } catch (const std::invalid_argument &e) {
      throw std::invalid_argument("table " + table.name() + ", row " + std::to_string(row + 1) + ", column " +
                                  table.columns()[column].name + ": " + e.what());
    }
  }
}

namespace {

/// The name of a column of a CSV: "levels.2.price" for "levels[2].price"
std::string csvName(std::string_view field) {
  std::string name;
  for (size_t i = 0; i < field.size(); ++i) {
    const size_t close = field[i] == '[' ? field.find(']', i) : std::string_view::npos;
    const std::string_view index = close == std::string_view::npos ? "" : field.substr(i + 1, close - i - 1);
    if (!index.empty() && index.find_first_not_of("0123456789") == std::string_view::npos) {
      name += '.';
      name += index;
      i = close;
    } else {
      name += field[i];
    }
  }
  return name;
}

} // namespace

void renameColumns(std::vector<detail::RecordColumn> &columns,
                   const ConfigValue &map,
                   std::string_view type,
                   const std::string &location,
                   std::string_view symbolColumn,
                   const std::function<void(const std::string &field, const std::string &column)> &others) {
  if (!map.isNull() && map.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(map.location(), "columns: a map of fields and their columns, e.g. {price: px}");
  }
  // All at once: the fields are found by their own names, so {a: b, b: a} swaps two columns
  const std::vector<detail::RecordColumn> fields = columns;
  std::vector<bool> renamed(columns.size());
  std::vector<std::string> added; // by others
  for (const std::string &field : map.isNull() ? std::vector<std::string>() : map.keys()) {
    const ConfigValue &value = map[field];
    const std::string name = csvName(field);
    const auto found = std::ranges::find_if(fields, [&](const detail::RecordColumn &column) {
      return column.name == name || (!column.alias.empty() && column.alias == name);
    });
    if (found == fields.end()) {
      if (!others) {
        throw ConfigError(value.location(), "columns: " + std::string(type) + " has no field " + field);
      }
      if (value.asString().empty()) {
        throw ConfigError(value.location(), "columns: " + field + ": an empty column");
      }
      try {
        others(field, value.asString());
      } catch (const std::invalid_argument &e) {
        throw ConfigError(value.location(), "columns: " + std::string(type) + ": " + e.what());
      }
      added.push_back(value.asString());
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
  std::vector<std::string> names;
  for (const detail::RecordColumn &column : columns) {
    names.push_back(column.name);
  }
  names.insert(names.end(), added.begin(), added.end());
  for (size_t i = 0; i < names.size(); ++i) {
    const std::string &name = names[i];
    if (!symbolColumn.empty() && name == symbolColumn) {
      throw ConfigError(where, std::string(type) + ": the column " + name +
                                   " is the symbol's name: give the field another column with columns, or the "
                                   "symbol's column another name with symbol");
    }
    for (size_t j = i + 1; j < names.size(); ++j) {
      if (names[j] == name) {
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
