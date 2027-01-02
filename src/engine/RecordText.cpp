#include "native/engine/RecordText.hpp"

#include "native/engine/Symbol.hpp"

#include <rapidjson/document.h>
#include <rapidjson/error/en.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

namespace native::engine {

namespace {

enum class Style { Pretty, Json, Csv };

const RecordFields &fieldsOf(const RecordInfo &info) {
  if (info.fields == nullptr) {
    throw std::logic_error("record type " + std::string(info.type) + " has no NN_FIELDS: it has no text form");
  }
  return info.fields();
}

[[noreturn]] void fail(const std::string &path, std::string_view why) {
  throw std::invalid_argument((path.empty() ? std::string() : path + ": ") + std::string(why));
}

std::string bytes(uint32_t size) { return size == 1 ? "1 byte" : std::to_string(size) + " bytes"; }

std::string join(const std::string &path, std::string_view name) {
  return path.empty() ? std::string(name) : path + "." + std::string(name);
}

// Values in memory

using detail::loadFloat;
using detail::loadInt;
using detail::loadUInt;

void storeInt(std::byte *p, uint32_t size, int64_t value, const std::string &path) {
  const int bits = int(size) * 8;
  if (size < 8 && (value < -(int64_t(1) << (bits - 1)) || value >= (int64_t(1) << (bits - 1)))) {
    fail(path, std::to_string(value) + " doesn't fit in " + bytes(size));
  }
  std::memcpy(p, &value, size); // little endian: the low bytes
}

void storeUInt(std::byte *p, uint32_t size, uint64_t value, const std::string &path) {
  if (size < 8 && value >= (uint64_t(1) << (size * 8))) {
    fail(path, std::to_string(value) + " doesn't fit in " + bytes(size));
  }
  std::memcpy(p, &value, size);
}

void storeFloat(std::byte *p, uint32_t size, double value) {
  if (size == 4) {
    const auto v = float(value);
    std::memcpy(p, &v, 4);
  } else {
    std::memcpy(p, &value, 8);
  }
}

std::string_view loadString(const std::byte *p, uint32_t size) {
  const auto *text = reinterpret_cast<const char *>(p);
  return {text, strnlen(text, size)};
}

void storeString(std::byte *p, uint32_t size, std::string_view text, const std::string &path) {
  if (text.size() > size) {
    fail(path, "a text of " + std::to_string(text.size()) + " bytes, at most " + std::to_string(size));
  }
  std::memset(p, 0, size);
  std::memcpy(p, text.data(), text.size());
}

NanoTimestamp loadTimestamp(const std::byte *p) {
  int64_t v;
  std::memcpy(&v, p, 8);
  return NanoTimestamp(NanoDuration(v));
}

NanoDuration loadDuration(const std::byte *p) {
  int64_t v;
  std::memcpy(&v, p, 8);
  return NanoDuration(v);
}

void storeNanos(std::byte *p, int64_t nanos) { std::memcpy(p, &nanos, 8); }

/// Gives the record the defaults of its fields (RecordInfo::defaults, else 0), but keeps the places and capacities of
/// its arrays
void clearRecord(const RecordInfo &info, void *record) {
  Dim saved[MaxDims];
  std::memcpy(saved, dimsOf(info, record), info.dims * sizeof(Dim));
  setDefaults(info, record, 0);
  for (uint32_t k = 0; k < info.dims; ++k) {
    saved[k].count = 0;
  }
  std::memcpy(dimsOf(info, record), saved, info.dims * sizeof(Dim));
}

// Writing

template <typename T> void appendNumber(std::string &out, T value) {
  char buffer[64];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  out.append(buffer, result.ptr);
}

void appendQuoted(std::string &out, std::string_view text) {
  out += '"';
  for (const char c : text) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(c) < 0x20) {
        static constexpr char Hex[] = "0123456789abcdef";
        out += "\\u00";
        out += Hex[(c >> 4) & 0xF];
        out += Hex[c & 0xF];
      } else {
        out += c;
      }
    }
  }
  out += '"';
}

/// A text value: quoted in JSON and in a pretty print if it is a String
void appendText(std::string &out, std::string_view text, Style style, bool quotePretty) {
  if (style == Style::Json || (style == Style::Pretty && quotePretty)) {
    appendQuoted(out, text);
  } else {
    out += text;
  }
}

/// The table of the symbols that a symbol ID field names: nullptr without the tables of an engine, or if they have none
const SymbolStore *tableOf(const Field &field, const SymbolTables *tables) {
  return tables != nullptr ? tables->find(field.symbol()) : nullptr;
}

/// A SymbolIdOf: null for UndefinedSymbol, the text of its symbol (symbolText()) with its table, else its ID
void appendSymbolId(std::string &out, const Field &field, const std::byte *p, Style style, const SymbolTables *tables) {
  const SymbolId id = loadUInt(p, 8);
  if (id == UndefinedSymbol) {
    out += style == Style::Json ? "null" : style == Style::Pretty ? "undefined" : "";
    return;
  }
  const SymbolStore *store = tableOf(field, tables);
  if (store == nullptr || id >= store->size()) {
    appendNumber(out, id);
  } else {
    appendText(out, symbolText(*store, id), style, true);
  }
}

/// One value that is not a Record
void appendScalar(std::string &out, const Field &field, const std::byte *p, Style style, const SymbolTables *tables) {
  switch (field.type) {
  case FieldType::Bool:
    out += *p != std::byte{0} ? "true" : "false";
    break;
  case FieldType::Int:
    appendNumber(out, loadInt(p, field.size));
    break;
  case FieldType::UInt:
    appendNumber(out, loadUInt(p, field.size));
    break;
  case FieldType::Float: {
    const double value = loadFloat(p, field.size);
    if (!std::isfinite(value)) {
      appendText(out, std::isnan(value) ? "nan" : value > 0 ? "inf" : "-inf", style, false); // JSON has no NaN
    } else if (field.size == 4) {
      appendNumber(out, float(value)); // the shortest text of the float, not of the double
    } else {
      appendNumber(out, value);
    }
    break;
  }
  case FieldType::String:
    appendText(out, loadString(p, field.size), style, true);
    break;
  case FieldType::Timestamp:
    appendText(out, util::formatTimestamp(loadTimestamp(p)), style, false);
    break;
  case FieldType::Duration:
    appendText(out, util::formatDuration(loadDuration(p)), style, false);
    break;
  case FieldType::SymbolIdOf:
    appendSymbolId(out, field, p, style, tables);
    break;
  case FieldType::Record:
    break; // not a scalar
  }
}

void appendObject(std::string &out,
                  const RecordFields &fields,
                  const std::byte *record,
                  Style style,
                  const RecordInfo *withArrays,
                  const SymbolTables *tables);

void appendValue(std::string &out, const Field &field, const std::byte *p, Style style, const SymbolTables *tables) {
  if (field.type == FieldType::Record) {
    appendObject(out, field.fields(), p, style, nullptr, tables);
  } else {
    appendScalar(out, field, p, style, tables);
  }
}

void appendKey(std::string &out, std::string_view name, Style style, bool first) {
  if (!first) {
    out += style == Style::Pretty ? ", " : ",";
  }
  if (style == Style::Pretty) {
    out += name;
    out += ": ";
  } else {
    appendQuoted(out, name);
    out += ':';
  }
}

/// The elements of array k of a vector record
void appendElements(std::string &out,
                    const RecordInfo &info,
                    uint32_t k,
                    const std::byte *record,
                    Style style,
                    const SymbolTables *tables) {
  const Dim &dim = dimsOf(info, record)[k];
  const RecordFields &elem = info.elemFields[k]();
  out += '[';
  for (uint32_t i = 0; i < dim.count; ++i) {
    if (i != 0) {
      out += style == Style::Pretty ? ", " : ",";
    }
    appendObject(out, elem, record + dim.offset + uint64_t(i) * dim.elemSize, style, nullptr, tables);
  }
  out += ']';
}

void appendObject(std::string &out,
                  const RecordFields &fields,
                  const std::byte *record,
                  Style style,
                  const RecordInfo *withArrays,
                  const SymbolTables *tables) {
  out += '{';
  bool first = true;
  for (const Field &field : fields.fields) {
    appendKey(out, field.name, style, first);
    first = false;
    const std::byte *p = record + field.offset;
    if (field.count == 1) {
      appendValue(out, field, p, style, tables);
      continue;
    }
    out += '[';
    for (uint32_t i = 0; i < field.count; ++i) {
      if (i != 0) {
        out += style == Style::Pretty ? ", " : ",";
      }
      appendValue(out, field, p + uint64_t(i) * field.size, style, tables);
    }
    out += ']';
  }
  if (withArrays != nullptr) {
    for (uint32_t k = 0; k < withArrays->dims; ++k) {
      appendKey(out, withArrays->dimName[k], style, first);
      first = false;
      appendElements(out, *withArrays, k, record, style, tables);
    }
  }
  out += '}';
}

// CSV

void appendCsvCell(std::string &out, std::string_view text) {
  if (text.find_first_of(",\"\r\n") == std::string_view::npos) {
    out += text;
    return;
  }
  out += '"';
  for (const char c : text) {
    if (c == '"') {
      out += '"';
    }
    out += c;
  }
  out += '"';
}

/// Calls cell(name, field, p) for each column that is not an array of a vector record
template <typename F>
void forEachColumn(const RecordFields &fields, const std::string &prefix, const std::byte *record, F &&cell) {
  for (const Field &field : fields.fields) {
    const std::string name = prefix + std::string(field.name);
    for (uint32_t i = 0; i < field.count; ++i) {
      const std::string column = field.count == 1 ? name : name + "." + std::to_string(i);
      const std::byte *p = record == nullptr ? nullptr : record + field.offset + uint64_t(i) * field.size;
      if (field.type == FieldType::Record) {
        forEachColumn(field.fields(), column + ".", p, cell);
      } else {
        cell(column, field, p);
      }
    }
  }
}

/// RFC 4180: cells separated by commas, quoted when they hold a comma, a quote or a line break
std::vector<std::string> splitCsv(std::string_view line) {
  if (!line.empty() && line.back() == '\n') {
    line.remove_suffix(1);
  }
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1);
  }
  std::vector<std::string> cells(1);
  size_t i = 0;
  while (i < line.size()) {
    const char c = line[i];
    if (c == ',') {
      cells.emplace_back();
      ++i;
    } else if (c == '"' && cells.back().empty()) {
      ++i;
      for (;;) {
        if (i >= line.size()) {
          fail("", "a quoted cell has no end quote");
        }
        if (line[i] == '"') {
          if (i + 1 < line.size() && line[i + 1] == '"') {
            cells.back() += '"';
            i += 2;
            continue;
          }
          ++i;
          break;
        }
        cells.back() += line[i++];
      }
      if (i < line.size() && line[i] != ',') {
        fail("", "text after the end quote of a cell");
      }
    } else {
      cells.back() += c;
      ++i;
    }
  }
  return cells;
}

// Reading

/// Parse a double from text. Uses strtod with validation for correctness, ~12x faster than rapidjson.
double parseFloat(std::string_view text, const std::string &path) {
  if (text.empty()) {
    return 0;
  }
  if (text == "nan") {
    return std::numeric_limits<double>::quiet_NaN();
  }
  if (text == "inf") {
    return std::numeric_limits<double>::infinity();
  }
  if (text == "-inf") {
    return -std::numeric_limits<double>::infinity();
  }
  // Use strtod with end-pointer validation for correctness
  char* end;
  double value = std::strtod(text.data(), &end);
  if (end != text.data() + text.size()) {
    fail(path, std::string(text) + " is not a number");
  }
  // Handle -0.0: strtod returns +0 for "-0", but we need to preserve the sign
  // Check if the text starts with "-" and is otherwise zero
  if (text[0] == '-' && value == 0.0) {
    // Verify the text represents negative zero
    size_t i = 1;
    while (i < text.size() && (text[i] == '0' || text[i] == '.' || text[i] == '0')) {
      if (text[i] != '.' && text[i] != '0') break;
      ++i;
    }
    if (i == text.size()) {
      return -0.0;
    }
  }
  return value;
}

/// The ID of a symbol in a symbol ID field
void storeSymbolId(std::byte *p, SymbolId id) { std::memcpy(p, &id, 8); }

/// A symbol by its ID: in its table, if there are tables
void storeSymbolId(const Field &field, std::byte *p, SymbolId id, const std::string &path, const SymbolTables *tables) {
  if (const SymbolStore *store = tableOf(field, tables); store != nullptr && id >= store->size()) {
    fail(path, "no symbol " + std::to_string(id) + " in the table " + std::string(store->info().type));
  }
  storeSymbolId(p, id);
}

/// A symbol by its text (symbolText()) in its table, else by its ID; UndefinedSymbol for an empty text
void parseSymbolId(
    std::string_view text, const Field &field, std::byte *p, const std::string &path, const SymbolTables *tables) {
  if (text.empty()) {
    storeSymbolId(p, UndefinedSymbol);
    return;
  }
  if (const SymbolStore *store = tableOf(field, tables); store != nullptr) {
    const SymbolId id = findSymbolText(*store, text);
    if (id == UndefinedSymbol) {
      const std::string type(store->info().type);
      throw UnknownSymbolError((path.empty() ? std::string() : path + ": ") + "no symbol " + std::string(text) +
                                   " in the table " + type,
                               type + " " + std::string(text));
    }
    storeSymbolId(p, id);
    return;
  }
  SymbolId id = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
  if (error != std::errc() || end != text.data() + text.size()) {
    fail(path, std::string(text) + " is not the ID of a symbol " + std::string(field.symbol().type) +
                   ", and there is no table for its text");
  }
  storeSymbolId(p, id);
}

/// A value from its text, in a CSV cell
void parseScalar(
    std::string_view text, const Field &field, std::byte *p, const std::string &path, const SymbolTables *tables) {
  const auto whole = [&](auto &value) {
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc() && result.ptr == text.data() + text.size();
  };
  switch (field.type) {
  case FieldType::Bool:
    if (text == "true" || text == "1") {
      *p = std::byte{1};
    } else if (text == "false" || text == "0" || text.empty()) {
      *p = std::byte{0};
    } else {
      fail(path, std::string(text) + " is not true or false");
    }
    break;
  case FieldType::Int: {
    int64_t value = 0;
    if (!text.empty() && !whole(value)) {
      fail(path, std::string(text) + " is not an integer");
    }
    storeInt(p, field.size, value, path);
    break;
  }
  case FieldType::UInt: {
    uint64_t value = 0;
    if (!text.empty() && !whole(value)) {
      fail(path, std::string(text) + " is not an unsigned integer");
    }
    storeUInt(p, field.size, value, path);
    break;
  }
  case FieldType::Float:
    storeFloat(p, field.size, parseFloat(text, path));
    break;
  case FieldType::String:
    storeString(p, field.size, text, path);
    break;
  case FieldType::Timestamp:
    try {
      storeNanos(p, text.empty() ? 0 : util::parseTimestamp(text).time_since_epoch().count());
    } catch (const std::invalid_argument &e) {
      fail(path, e.what());
    }
    break;
  case FieldType::Duration:
    try {
      storeNanos(p, text.empty() ? 0 : util::parseDuration(text).count());
    } catch (const std::invalid_argument &e) {
      fail(path, e.what());
    }
    break;
  case FieldType::SymbolIdOf:
    parseSymbolId(text, field, p, path, tables);
    break;
  case FieldType::Record:
    break;
  }
}

std::string describeJson(const rapidjson::Value &value) {
  switch (value.GetType()) {
  case rapidjson::kNullType:
    return "null";
  case rapidjson::kFalseType:
  case rapidjson::kTrueType:
    return "a boolean";
  case rapidjson::kObjectType:
    return "an object";
  case rapidjson::kArrayType:
    return "an array";
  case rapidjson::kStringType:
    return "the text \"" + std::string(value.GetString(), value.GetStringLength()) + "\"";
  case rapidjson::kNumberType:
    if (value.IsInt64()) {
      return std::to_string(value.GetInt64());
    }
    if (value.IsUint64()) {
      return std::to_string(value.GetUint64());
    }
    {
      std::string text;
      appendNumber(text, value.GetDouble());
      return text;
    }
  }
  return "a value";
}

void readObject(const rapidjson::Value &json,
                const RecordFields &fields,
                std::byte *record,
                const std::string &path,
                const RecordInfo *withArrays,
                const SymbolTables *tables);

void readValue(const rapidjson::Value &json,
               const Field &field,
               std::byte *p,
               const std::string &path,
               const SymbolTables *tables) {
  const auto wrong = [&](std::string_view expected) {
    fail(path, describeJson(json) + " is not " + std::string(expected));
  };
  switch (field.type) {
  case FieldType::Bool:
    if (!json.IsBool()) {
      wrong("true or false");
    }
    *p = std::byte{json.GetBool() ? uint8_t(1) : uint8_t(0)};
    break;
  case FieldType::Int:
    if (!json.IsInt64()) {
      wrong("an integer");
    }
    storeInt(p, field.size, json.GetInt64(), path);
    break;
  case FieldType::UInt:
    if (!json.IsUint64()) {
      wrong("an unsigned integer");
    }
    storeUInt(p, field.size, json.GetUint64(), path);
    break;
  case FieldType::Float:
    if (json.IsNumber()) {
      storeFloat(p, field.size, json.GetDouble());
    } else if (json.IsString() && (json == "nan" || json == "inf" || json == "-inf")) {
      parseScalar(json.GetString(), field, p, path, tables);
    } else {
      wrong("a number");
    }
    break;
  case FieldType::String:
    if (!json.IsString()) {
      wrong("a text");
    }
    storeString(p, field.size, {json.GetString(), json.GetStringLength()}, path);
    break;
  case FieldType::Timestamp:
  case FieldType::Duration:
    if (json.IsInt64()) {
      storeNanos(p, json.GetInt64()); // nanoseconds
    } else if (json.IsString()) {
      parseScalar({json.GetString(), json.GetStringLength()}, field, p, path, tables);
    } else {
      wrong(field.type == FieldType::Timestamp ? "a time" : "a duration");
    }
    break;
  case FieldType::SymbolIdOf:
    if (json.IsNull()) {
      storeSymbolId(p, UndefinedSymbol);
    } else if (json.IsUint64()) {
      storeSymbolId(field, p, json.GetUint64(), path, tables);
    } else if (json.IsString() && json.GetStringLength() != 0) {
      parseSymbolId({json.GetString(), json.GetStringLength()}, field, p, path, tables);
    } else {
      wrong("a symbol: its text, its ID or null");
    }
    break;
  case FieldType::Record:
    if (!json.IsObject()) {
      wrong("an object");
    }
    readObject(json, field.fields(), p, path, nullptr, tables);
    break;
  }
}

void readElements(const rapidjson::Value &json,
                  const RecordInfo &info,
                  uint32_t k,
                  std::byte *record,
                  const std::string &path,
                  const SymbolTables *tables) {
  if (!json.IsArray()) {
    fail(path, describeJson(json) + " is not an array");
  }
  Dim &dim = dimsOf(info, record)[k];
  if (json.Size() > dim.capacity) {
    fail(path, std::to_string(json.Size()) + " elements, the capacity is " + std::to_string(dim.capacity));
  }
  const RecordFields &elem = info.elemFields[k]();
  dim.count = json.Size();
  for (uint32_t i = 0; i < dim.count; ++i) {
    std::byte *p = record + dim.offset + uint64_t(i) * dim.elemSize;
    const uint32_t known = info.elemDefaults[k] != nullptr ? std::min(dim.elemSize, info.elemSize[k]) : 0;
    if (known != 0) { // without defaults: a null pointer, which memcpy's can't be (glibc)
      std::memcpy(p, info.elemDefaults[k], known);
    }
    std::memset(p + known, 0, dim.elemSize - known);
    const std::string at = path + "[" + std::to_string(i) + "]";
    if (!json[i].IsObject()) {
      fail(at, describeJson(json[i]) + " is not an object");
    }
    readObject(json[i], elem, p, at, nullptr, tables);
  }
}

void readObject(const rapidjson::Value &json,
                const RecordFields &fields,
                std::byte *record,
                const std::string &path,
                const RecordInfo *withArrays,
                const SymbolTables *tables) {
  for (const auto &member : json.GetObject()) {
    const std::string_view name(member.name.GetString(), member.name.GetStringLength());
    const std::string at = join(path, name);
    const Field *field = nullptr;
    for (const Field &f : fields.fields) {
      if (f.name == name) {
        field = &f;
        break;
      }
    }
    if (field != nullptr) {
      std::byte *p = record + field->offset;
      if (field->count == 1) {
        readValue(member.value, *field, p, at, tables);
        continue;
      }
      if (!member.value.IsArray()) {
        fail(at, describeJson(member.value) + " is not an array");
      }
      if (member.value.Size() > field->count) {
        fail(at, std::to_string(member.value.Size()) + " values, at most " + std::to_string(field->count));
      }
      for (uint32_t i = 0; i < member.value.Size(); ++i) {
        readValue(member.value[i], *field, p + uint64_t(i) * field->size, at + "[" + std::to_string(i) + "]", tables);
      }
      continue;
    }
    bool found = false;
    for (uint32_t k = 0; withArrays != nullptr && k < withArrays->dims && !found; ++k) {
      if (withArrays->dimName[k] == name) {
        readElements(member.value, *withArrays, k, record, at, tables);
        found = true;
      }
    }
    if (!found) {
      fail(at, "no such field in " + std::string(fields.name));
    }
  }
}

/// Where the fields that a JSON object names end, from the start of the struct; for a JSON that readObject() read
uint32_t namedEnd(const rapidjson::Value &json, const RecordFields &fields, const RecordInfo *withArrays) {
  uint32_t end = 0;
  for (const auto &member : json.GetObject()) {
    const std::string_view name(member.name.GetString(), member.name.GetStringLength());
    for (const Field &field : fields.fields) {
      if (field.name == name) {
        const bool nested = field.type == FieldType::Record && field.count == 1 && member.value.IsObject();
        end = std::max(end, field.offset +
                                (nested ? namedEnd(member.value, field.fields(), nullptr) : field.size * field.count));
      }
    }
    for (uint32_t k = 0; withArrays != nullptr && k < withArrays->dims; ++k) {
      if (withArrays->dimName[k] == name) {
        end = std::max(end, withArrays->dimsOffset + withArrays->dims * uint32_t(sizeof(Dim)));
      }
    }
  }
  return end;
}

rapidjson::Document parseJson(std::string_view json, const std::string &path) {
  rapidjson::Document document;
  document.Parse<rapidjson::kParseFullPrecisionFlag>(json.data(), json.size());
  if (document.HasParseError()) {
    fail(path, std::string("wrong JSON at ") + std::to_string(document.GetErrorOffset()) + ": " +
                   rapidjson::GetParseError_En(document.GetParseError()));
  }
  return document;
}

} // namespace

std::string prettyPrint(const RecordInfo &info, const void *record, const SymbolTables *tables) {
  std::string out(info.type);
  appendObject(out, fieldsOf(info), static_cast<const std::byte *>(record), Style::Pretty, &info, tables);
  return out;
}

std::string toJson(const RecordInfo &info, const void *record, const SymbolTables *tables) {
  std::string out;
  appendObject(out, fieldsOf(info), static_cast<const std::byte *>(record), Style::Json, &info, tables);
  return out;
}

uint32_t fromJson(const RecordInfo &info, std::string_view json, void *record, const SymbolTables *tables) {
  const RecordFields &fields = fieldsOf(info);
  const rapidjson::Document document = parseJson(json, "");
  if (!document.IsObject()) {
    fail("", describeJson(document) + " is not an object");
  }
  clearRecord(info, record);
  readObject(document, fields, static_cast<std::byte *>(record), "", &info, tables);
  return namedEnd(document, fields, &info);
}

std::string csvHeader(const RecordInfo &info) {
  std::string out;
  forEachColumn(fieldsOf(info), "", nullptr, [&](const std::string &column, const Field &, const std::byte *) {
    if (!out.empty()) {
      out += ',';
    }
    appendCsvCell(out, column);
  });
  for (uint32_t k = 0; k < info.dims; ++k) {
    if (!out.empty()) {
      out += ',';
    }
    appendCsvCell(out, info.dimName[k]);
  }
  return out;
}

std::string toCsv(const RecordInfo &info, const void *record, const SymbolTables *tables) {
  const auto *bytes = static_cast<const std::byte *>(record);
  std::string out, cell;
  bool first = true;
  forEachColumn(fieldsOf(info), "", bytes, [&](const std::string &, const Field &field, const std::byte *p) {
    if (!first) {
      out += ',';
    }
    first = false;
    cell.clear();
    appendScalar(cell, field, p, Style::Csv, tables);
    appendCsvCell(out, cell);
  });
  for (uint32_t k = 0; k < info.dims; ++k) {
    if (!first) {
      out += ',';
    }
    first = false;
    cell.clear();
    appendElements(cell, info, k, bytes, Style::Json, tables);
    appendCsvCell(out, cell);
  }
  return out;
}

void fromCsv(const RecordInfo &info, std::string_view line, void *record, const SymbolTables *tables) {
  const RecordFields &fields = fieldsOf(info);
  const std::vector<std::string> cells = splitCsv(line);
  size_t columns = info.dims;
  forEachColumn(fields, "", nullptr, [&](const std::string &, const Field &, const std::byte *) { ++columns; });
  if (cells.size() != columns) {
    fail("", std::to_string(cells.size()) + " cells, " + std::string(info.type) + " has " + std::to_string(columns) +
                 " columns: " + csvHeader(info));
  }
  auto *bytes = static_cast<std::byte *>(record);
  clearRecord(info, record);
  size_t i = 0;
  forEachColumn(fields, "", bytes, [&](const std::string &column, const Field &field, const std::byte *p) {
    parseScalar(cells[i++], field, const_cast<std::byte *>(p), column, tables);
  });
  for (uint32_t k = 0; k < info.dims; ++k, ++i) {
    const std::string column(info.dimName[k]);
    if (cells[i].empty()) {
      continue; // no element
    }
    const rapidjson::Document document = parseJson(cells[i], column);
    readElements(document, info, k, bytes, column, tables);
  }
}

namespace detail {

namespace {

void addColumns(std::vector<RecordColumn> &columns,
                const RecordFields &fields,
                const std::string &prefix,
                const std::string &alias,
                bool symbol,
                uint32_t base) {
  for (const Field &field : fields.fields) {
    // The parent of a symbol: its first field h, a struct
    const bool parent = symbol && field.name == "h" && field.offset == 0 && field.type == FieldType::Record;
    const std::string name = prefix + std::string(field.name);
    for (uint32_t i = 0; i < field.count; ++i) {
      const std::string suffix = field.count == 1 ? std::string() : "." + std::to_string(i);
      const uint32_t offset = base + field.offset + i * field.size;
      if (field.type == FieldType::Record) {
        addColumns(columns, field.fields(), name + suffix + ".",
                   parent ? alias : alias + std::string(field.name) + suffix + ".", symbol && parent, offset);
      } else {
        RecordColumn column{name + suffix, alias + std::string(field.name) + suffix, &field, offset};
        if (column.alias == column.name) {
          column.alias.clear();
        }
        columns.push_back(std::move(column));
      }
    }
  }
}

} // namespace

std::vector<RecordColumn> recordColumns(const RecordInfo &info) {
  std::vector<RecordColumn> columns;
  addColumns(columns, fieldsOf(info), "", "", info.parent != nullptr, 0);
  return columns;
}

namespace {

void addSymbolIdPlaces(std::vector<SymbolIdPlace> &places, const RecordFields &fields, uint32_t base, int32_t dim) {
  for (const Field &field : fields.fields) {
    if (field.type == FieldType::SymbolIdOf) {
      places.push_back({base + field.offset, field.count, dim, &field.symbol()});
    } else if (field.type == FieldType::Record && field.fields != nullptr) {
      for (uint32_t i = 0; i < field.count; ++i) {
        addSymbolIdPlaces(places, field.fields(), base + field.offset + i * field.size, dim);
      }
    }
  }
}

} // namespace

std::vector<SymbolIdPlace> symbolIdPlaces(const RecordInfo &info) {
  std::vector<SymbolIdPlace> places;
  if (info.fields != nullptr) {
    addSymbolIdPlaces(places, info.fields(), 0, -1);
  }
  for (uint32_t k = 0; k < info.dims; ++k) {
    if (info.elemFields[k] != nullptr) {
      addSymbolIdPlaces(places, info.elemFields[k](), 0, int32_t(k));
    }
  }
  return places;
}

bool hasSymbolIds(const RecordInfo &info, std::span<const SymbolIdPlace> places, uint32_t fixedSize) {
  const bool arrays = info.dims != 0 && fixedSize >= info.dimsOffset + uint64_t(info.dims) * sizeof(Dim);
  return std::ranges::any_of(places, [&](const SymbolIdPlace &place) {
    return place.dim < 0 ? place.offset + uint64_t(place.count) * 8 <= fixedSize : arrays;
  });
}

SymbolIdFields symbolIdFields(std::span<const SymbolIdPlace> places) {
  SymbolIdFields fields;
  for (size_t p = 0; p < places.size(); ++p) {
    const SymbolIdPlace &place = places[p];
    std::vector<SymbolIdFields::Value> *values = &fields.fixed;
    if (place.dim >= 0) {
      auto at = std::ranges::find(fields.arrays, uint32_t(place.dim), &SymbolIdFields::Array::dim);
      if (at == fields.arrays.end()) {
        at = fields.arrays.insert(at, {uint32_t(place.dim), {}});
      }
      values = &at->values;
    }
    for (uint32_t i = 0; i < place.count; ++i) {
      values->push_back({place.offset + i * 8, uint32_t(p)});
    }
  }
  return fields;
}

void setFieldText(
    const Field &field, void *p, std::string_view text, const std::string &path, const SymbolTables *tables) {
  parseScalar(text, field, static_cast<std::byte *>(p), path, tables);
}

void setFieldBool(const Field &field, void *p, bool value, const std::string &path) {
  switch (field.type) {
  case FieldType::Bool:
  case FieldType::Int:
  case FieldType::UInt:
    setFieldUInt(field, p, value ? 1 : 0, path);
    break;
  case FieldType::String:
    storeString(static_cast<std::byte *>(p), field.size, value ? "true" : "false", path);
    break;
  default:
    fail(path, std::string(value ? "true" : "false") +
                   (field.type == FieldType::SymbolIdOf ? " is not the ID of a symbol" : " is not a number"));
  }
}

void setFieldInt(const Field &field, void *p, int64_t value, const std::string &path) {
  auto *bytes = static_cast<std::byte *>(p);
  switch (field.type) {
  case FieldType::Bool:
    if (value != 0 && value != 1) {
      fail(path, std::to_string(value) + " is not true or false");
    }
    *bytes = std::byte(value);
    break;
  case FieldType::Int:
    storeInt(bytes, field.size, value, path);
    break;
  case FieldType::UInt:
    if (value < 0) {
      fail(path, std::to_string(value) + " is not an unsigned integer");
    }
    storeUInt(bytes, field.size, uint64_t(value), path);
    break;
  case FieldType::Float:
    storeFloat(bytes, field.size, double(value));
    break;
  case FieldType::String:
    storeString(bytes, field.size, std::to_string(value), path);
    break;
  case FieldType::Timestamp:
  case FieldType::Duration:
    storeNanos(bytes, value);
    break;
  case FieldType::SymbolIdOf:
    if (value < 0) {
      fail(path, std::to_string(value) + " is not the ID of a symbol");
    }
    storeSymbolId(bytes, SymbolId(value));
    break;
  case FieldType::Record:
    break;
  }
}

void setFieldUInt(const Field &field, void *p, uint64_t value, const std::string &path) {
  if (field.type == FieldType::UInt) {
    storeUInt(static_cast<std::byte *>(p), field.size, value, path);
  } else if (field.type == FieldType::Float) {
    storeFloat(static_cast<std::byte *>(p), field.size, double(value));
  } else if (field.type == FieldType::String) {
    storeString(static_cast<std::byte *>(p), field.size, std::to_string(value), path);
  } else if (field.type == FieldType::SymbolIdOf) {
    storeSymbolId(static_cast<std::byte *>(p), value);
  } else if (value > uint64_t(INT64_MAX)) {
    fail(path, std::to_string(value) + " doesn't fit in 8 bytes");
  } else {
    setFieldInt(field, p, int64_t(value), path);
  }
}

void setFieldFloat(const Field &field, void *p, double value, const std::string &path) {
  auto *bytes = static_cast<std::byte *>(p);
  switch (field.type) {
  case FieldType::Float:
    storeFloat(bytes, field.size, value);
    break;
  case FieldType::String: {
    std::string text;
    appendNumber(text, value);
    storeString(bytes, field.size, text, path);
    break;
  }
  case FieldType::Int:
  case FieldType::UInt:
  case FieldType::Bool:
  case FieldType::SymbolIdOf:
    // Integers only: 2^63 is the first double above INT64_MAX
    if (!(value == std::trunc(value) && value >= -9223372036854775808.0 && value < 18446744073709551616.0)) {
      std::string text;
      appendNumber(text, value);
      fail(path, text + " is not an integer");
    }
    if (value >= 9223372036854775808.0) {
      setFieldUInt(field, p, uint64_t(value), path);
    } else {
      setFieldInt(field, p, int64_t(value), path);
    }
    break;
  default: {
    std::string text;
    appendNumber(text, value);
    fail(path, text + " is not a " + std::string(field.type == FieldType::Timestamp ? "time" : "duration"));
  }
  }
}

void setFieldNanos(const Field &field, void *p, int64_t nanos, bool timestamp, const std::string &path) {
  auto *bytes = static_cast<std::byte *>(p);
  // Only a string field and the errors need the text: formatting it costs more than the rest of a row
  const auto text = [&] {
    return timestamp ? util::formatTimestamp(NanoTimestamp(NanoDuration(nanos)))
                     : util::formatDuration(NanoDuration(nanos));
  };
  switch (field.type) {
  case FieldType::Timestamp:
  case FieldType::Duration:
    if ((field.type == FieldType::Timestamp) != timestamp) {
      fail(path, text() + (timestamp ? " is not a duration" : " is not a time"));
    }
    storeNanos(bytes, nanos);
    break;
  case FieldType::Int:
  case FieldType::UInt:
    setFieldInt(field, p, nanos, path); // nanoseconds
    break;
  case FieldType::String:
    storeString(bytes, field.size, text(), path);
    break;
  default:
    fail(path, text() + (field.type == FieldType::SymbolIdOf ? " is not the ID of a symbol" : " is not a number"));
  }
}

void appendJsonValue(std::string &out, const Field &field, const void *p, const SymbolTables *tables) {
  appendValue(out, field, static_cast<const std::byte *>(p), Style::Json, tables);
}

void appendTextValue(std::string &out, const Field &field, const void *p, const SymbolTables *tables) {
  appendScalar(out, field, static_cast<const std::byte *>(p), Style::Csv, tables);
}

std::string fieldTypeName(const Field &field) {
  switch (field.type) {
  case FieldType::Bool:
    return "bool";
  case FieldType::Int:
  case FieldType::UInt:
    return std::string(field.type == FieldType::UInt ? "u" : "") + "int" + std::to_string(field.size * 8) + "_t";
  case FieldType::Float:
    return field.size == 4 ? "float" : "double";
  case FieldType::String:
    return "char[" + std::to_string(field.size) + "]";
  case FieldType::Timestamp:
    return "NanoTimestamp";
  case FieldType::Duration:
    return "NanoDuration";
  case FieldType::SymbolIdOf:
    return "SymbolIdOf<" + std::string(field.symbol().type) + ">";
  case FieldType::Record:
    break;
  }
  return "struct";
}

} // namespace detail

} // namespace native::engine
