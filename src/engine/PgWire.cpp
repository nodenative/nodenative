#include "PgWire.hpp"

#include "native/engine/RecordText.hpp"
#include "native/engine/Symbol.hpp"
#include "native/util/NanoTime.hpp"

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace native::engine::pg {

namespace {

/// Seconds from 1970-01-01 to 2000-01-01
constexpr int64_t PgEpoch = 946'684'800;

/// Big-endian fields of a message: a read past the end leaves ok false and gives 0
class Reader {
public:
  explicit Reader(std::span<const std::byte> data) : _data(data) {}
  bool ok() const { return _ok; }
  bool atEnd() const { return _offset == _data.size(); }

  uint64_t number(size_t size) {
    if (!need(size)) {
      return 0;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i) {
      value = value << 8 | uint64_t(_data[_offset + i]);
    }
    _offset += size;
    return value;
  }
  uint8_t u8() { return uint8_t(number(1)); }
  int16_t i16() { return int16_t(number(2)); }
  uint32_t u32() { return uint32_t(number(4)); }
  int32_t i32() { return int32_t(number(4)); }
  uint64_t u64() { return number(8); }

  /// A text that ends with a 0
  std::string_view text() {
    const auto *begin = reinterpret_cast<const char *>(_data.data()) + _offset;
    const void *end = std::memchr(begin, 0, _data.size() - _offset);
    if (end == nullptr) {
      _ok = false;
      return {};
    }
    const auto size = size_t(static_cast<const char *>(end) - begin);
    _offset += size + 1;
    return {begin, size};
  }
  std::string_view bytes(size_t size) {
    if (!need(size)) {
      return {};
    }
    const std::string_view value(reinterpret_cast<const char *>(_data.data()) + _offset, size);
    _offset += size;
    return value;
  }

private:
  bool need(size_t size) {
    if (_offset + size > _data.size()) {
      _ok = false;
    }
    return _ok;
  }

  std::span<const std::byte> _data;
  size_t _offset = 0;
  bool _ok = true;
};

void appendBigEndian(std::string &out, uint64_t value, size_t size) {
  for (size_t i = size; i-- > 0;) {
    out += char(value >> (i * 8));
  }
}

/// TupleData: the number of columns, then a kind and maybe a text each
bool readTuple(Reader &reader, std::vector<Value> &values) {
  const int16_t count = reader.i16();
  if (!reader.ok() || count < 0) {
    return false;
  }
  values.resize(size_t(count));
  for (Value &value : values) {
    value.kind = char(reader.u8());
    value.text = {};
    if (value.kind == 't' || value.kind == 'b') {
      const int32_t size = reader.i32();
      if (size < 0) {
        return false;
      }
      value.text = reader.bytes(size_t(size));
      value.kind = 't'; // binary values come only when asked for (option binary): never here
    } else if (value.kind != 'n' && value.kind != 'u') {
      return false;
    }
  }
  return reader.ok();
}

template <typename T> void appendNumber(std::string &out, T value) {
  char buffer[32];
  const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
  out.append(buffer, result.ptr);
}

/// A text in an array of PostgreSQL: quoted, with \ before " and \ (the escape for COPY comes after)
void appendArrayText(std::string &out, std::string_view text) {
  out += '"';
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
    }
    out += c;
  }
  out += '"';
}

/// A text as a string of JSON
void appendJsonString(std::string &out, std::string_view text) {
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
    case '\t':
      out += "\\t";
      break;
    case '\r':
      out += "\\r";
      break;
    default:
      if (static_cast<unsigned char>(c) < 0x20) {
        constexpr char Hex[] = "0123456789abcdef";
        out += "\\u00";
        out += Hex[(c >> 4) & 0xf];
        out += Hex[c & 0xf];
      } else {
        out += c;
      }
    }
  }
  out += '"';
}

/// What the rules of the casts see of the type of a column
enum class Col : uint8_t { Bool, Int2, Int4, Int8, Numeric, Float, Text, Enum, Time, Interval, Json, Array, Other };

Col colOf(uint32_t oid, char category) {
  switch (oid) {
  case BoolOid:
    return Col::Bool;
  case Int2Oid:
    return Col::Int2;
  case Int4Oid:
    return Col::Int4;
  case Int8Oid:
    return Col::Int8;
  case NumericOid:
    return Col::Numeric;
  case Float4Oid:
  case Float8Oid:
    return Col::Float;
  case TimestamptzOid:
  case TimestampOid:
  case DateOid:
    return Col::Time;
  case IntervalOid:
    return Col::Interval;
  case JsonOid:
  case JsonbOid:
    return Col::Json;
  default:
    break;
  }
  switch (category) {
  case 'S':
    return Col::Text;
  case 'E':
    return Col::Enum;
  case 'A':
    return Col::Array;
  default:
    return Col::Other;
  }
}

bool isInteger(Col c) { return c == Col::Int2 || c == Col::Int4 || c == Col::Int8; }
bool isNumber(Col c) { return isInteger(c) || c == Col::Numeric || c == Col::Float; }

/// How one value of field goes into a column c: false if it can't
bool scalarCast(const Field &field, Col c, Cast &cast) {
  cast = Cast::Text;
  switch (field.type) {
  case FieldType::String:
    return true; // the column reads its text
  case FieldType::Record:
    return false;
  case FieldType::Bool:
    if (c == Col::Bool) {
      return true;
    }
    if (isNumber(c)) {
      cast = Cast::Number;
      return true;
    }
    break;
  case FieldType::Int:
  case FieldType::UInt:
    if (isNumber(c)) {
      return true; // a value out of the column's range: the server refuses it, as a CHECK
    }
    break;
  case FieldType::Float:
    if (c == Col::Float || c == Col::Numeric) {
      return true;
    }
    break;
  case FieldType::Timestamp:
  case FieldType::Duration:
    if (c == (field.type == FieldType::Timestamp ? Col::Time : Col::Interval)) {
      return true;
    }
    if (c == Col::Int8 || c == Col::Numeric) {
      cast = Cast::Nanos;
      return true;
    }
    break;
  case FieldType::SymbolIdOf:
    if (c == Col::Enum) {
      return true;
    }
    if (isInteger(c) || c == Col::Numeric) {
      cast = Cast::Id;
      return true;
    }
    break;
  }
  if (c == Col::Json) {
    cast = Cast::Json;
    return true;
  }
  return c == Col::Text;
}

/// The symbol of a SymbolIdOf at p, or UndefinedSymbol for one that names none of names (with names)
SymbolId symbolAt(const void *p, const SymbolStore *names) {
  SymbolId id;
  std::memcpy(&id, p, 8);
  return names != nullptr && id >= names->size() ? UndefinedSymbol : id;
}

int64_t nanosAt(const void *p) {
  int64_t nanos;
  std::memcpy(&nanos, p, 8);
  return nanos;
}

void appendEscaped(std::string &out, std::string_view text) {
  for (const char c : text) {
    switch (c) {
    case '\\':
      out += "\\\\";
      break;
    case '\t':
      out += "\\t";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    default:
      out += c;
    }
  }
}

[[noreturn]] void fail(const std::string &path, const std::string &why) {
  throw std::invalid_argument(path + ": " + why);
}

/// A number with a fraction of up to 9 decimals, in billionths: "1.5" gives 1'500'000'000
bool parseBillionths(std::string_view text, int64_t &value) {
  bool negative = false;
  if (!text.empty() && (text[0] == '-' || text[0] == '+')) {
    negative = text[0] == '-';
    text.remove_prefix(1);
  }
  const size_t dot = text.find('.');
  const std::string_view whole = text.substr(0, dot);
  int64_t units = 0;
  if (whole.empty() ||
      std::from_chars(whole.data(), whole.data() + whole.size(), units).ptr != whole.data() + whole.size()) {
    return false;
  }
  int64_t fraction = 0;
  if (dot != std::string_view::npos) {
    const std::string_view digits = text.substr(dot + 1);
    if (digits.empty() || digits.size() > 9) {
      return false;
    }
    for (const char c : digits) {
      if (c < '0' || c > '9') {
        return false;
      }
      fraction = fraction * 10 + (c - '0');
    }
    for (size_t i = digits.size(); i < 9; ++i) {
      fraction *= 10;
    }
  }
  if (units > (std::numeric_limits<int64_t>::max() - fraction) / 1'000'000'000) {
    return false;
  }
  value = units * 1'000'000'000 + fraction;
  if (negative) {
    value = -value;
  }
  return true;
}

} // namespace

int64_t pgNow() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::microseconds>(now).count() - PgEpoch * 1'000'000;
}

bool readStreamMessage(std::span<const std::byte> bytes, StreamMessage &message) {
  Reader reader(bytes);
  const char kind = char(reader.u8());
  if (kind == 'w') {
    message.kind = StreamMessage::Kind::XLogData;
    reader.u64(); // where the data starts
    message.walEnd = reader.u64();
    reader.u64(); // when the server sent it
    message.replyRequested = false;
    message.data = reader.ok() ? bytes.subspan(25) : std::span<const std::byte>{};
    return reader.ok();
  }
  if (kind == 'k') {
    message.kind = StreamMessage::Kind::Keepalive;
    message.walEnd = reader.u64();
    reader.u64();
    message.replyRequested = reader.u8() != 0;
    message.data = {};
    return reader.ok();
  }
  return false;
}

std::string standbyStatus(uint64_t lsn, int64_t now) {
  std::string out;
  out.reserve(34);
  out += 'r';
  appendBigEndian(out, lsn, 8); // written
  appendBigEndian(out, lsn, 8); // flushed
  appendBigEndian(out, lsn, 8); // applied
  appendBigEndian(out, uint64_t(now), 8);
  out += '\0'; // no reply wanted
  return out;
}

bool decode(std::span<const std::byte> data, Change &change, std::string &error) {
  Reader reader(data);
  const char kind = char(reader.u8());
  change.relation = 0;
  change.values.clear();
  switch (kind) {
  case 'B':
    change.kind = Change::Kind::Begin;
    reader.u64(); // final LSN
    reader.u64(); // commit time
    reader.u32(); // xid
    break;
  case 'C':
    change.kind = Change::Kind::Commit;
    reader.u8();  // flags
    reader.u64(); // LSN of the commit
    change.endLsn = reader.u64();
    reader.u64(); // commit time
    break;
  case 'R': {
    change.kind = Change::Kind::Relation;
    Relation &relation = change.described;
    relation.id = reader.u32();
    relation.schema = reader.text();
    relation.name = reader.text();
    reader.u8(); // replica identity
    const int16_t count = reader.i16();
    if (!reader.ok() || count < 0) {
      error = "relation: not valid";
      return false;
    }
    relation.columns.resize(size_t(count));
    for (Column &column : relation.columns) {
      reader.u8(); // flags: part of the key
      column.name = reader.text();
      column.type = reader.u32();
      reader.i32(); // type modifier
    }
    change.relation = relation.id;
    break;
  }
  case 'I':
    change.kind = Change::Kind::Insert;
    change.relation = reader.u32();
    if (char(reader.u8()) != 'N' || !readTuple(reader, change.values)) {
      error = "insert: not valid";
      return false;
    }
    break;
  case 'U': {
    change.kind = Change::Kind::Update;
    change.relation = reader.u32();
    char part = char(reader.u8());
    if (part == 'K' || part == 'O') { // the old key or row: before the new one
      if (!readTuple(reader, change.values)) {
        error = "update: not valid";
        return false;
      }
      part = char(reader.u8());
    }
    if (part != 'N' || !readTuple(reader, change.values)) {
      error = "update: not valid";
      return false;
    }
    break;
  }
  case 'D': {
    change.kind = Change::Kind::Delete;
    change.relation = reader.u32();
    const char part = char(reader.u8());
    if ((part != 'K' && part != 'O') || !readTuple(reader, change.values)) {
      error = "delete: not valid";
      return false;
    }
    break;
  }
  case 'T':
    change.kind = Change::Kind::Truncate;
    break;
  default:
    change.kind = Change::Kind::Other; // Origin, Type, Message: nothing the nodes use
    return true;
  }
  if (!reader.ok()) {
    error = std::string("message ") + kind + ": too short";
    return false;
  }
  return true;
}

void appendCopyText(std::string &out, std::string_view text) { appendEscaped(out, text); }

std::string_view columnType(const Field &field) {
  switch (field.type) {
  case FieldType::Bool:
    return "boolean";
  case FieldType::Int:
    return field.size <= 2 ? "smallint" : field.size == 4 ? "integer" : "bigint";
  case FieldType::UInt:
    return field.size == 1 ? "smallint" : field.size == 2 ? "integer" : field.size == 4 ? "bigint" : "numeric(20,0)";
  case FieldType::Float:
    return field.size == 4 ? "real" : "double precision";
  case FieldType::String:
    return "text";
  case FieldType::Timestamp:
    return "timestamptz";
  case FieldType::Duration:
    return "interval";
  case FieldType::SymbolIdOf:
    return "text"; // the symbol's name
  case FieldType::Record:
    break;
  }
  return "";
}

void appendIdentifier(std::string &out, std::string_view name) {
  out += '"';
  for (const char c : name) {
    out += c;
    if (c == '"') {
      out += '"';
    }
  }
  out += '"';
}

void appendLiteral(std::string &out, std::string_view text) {
  out += '\'';
  for (const char c : text) {
    out += c;
    if (c == '\'') {
      out += '\'';
    }
  }
  out += '\'';
}

void appendCopyValue(std::string &out, const Field &field, const void *p) {
  const auto *bytes = static_cast<const std::byte *>(p);
  switch (field.type) {
  case FieldType::Bool:
    out += *bytes != std::byte{0} ? 't' : 'f';
    break;
  case FieldType::Int:
    switch (field.size) {
    case 1:
      appendNumber(out, int(*reinterpret_cast<const int8_t *>(bytes)));
      break;
    case 2: {
      int16_t value;
      std::memcpy(&value, bytes, 2);
      appendNumber(out, value);
      break;
    }
    case 4: {
      int32_t value;
      std::memcpy(&value, bytes, 4);
      appendNumber(out, value);
      break;
    }
    default: {
      int64_t value;
      std::memcpy(&value, bytes, 8);
      appendNumber(out, value);
    }
    }
    break;
  case FieldType::UInt: {
    uint64_t value = 0;
    std::memcpy(&value, bytes, field.size); // little-endian, as every host of the engine
    appendNumber(out, value);
    break;
  }
  case FieldType::Float: {
    double value;
    if (field.size == 4) {
      float single;
      std::memcpy(&single, bytes, 4);
      value = single;
    } else {
      std::memcpy(&value, bytes, 8);
    }
    if (std::isnan(value)) {
      out += "NaN";
    } else if (std::isinf(value)) {
      out += value > 0 ? "Infinity" : "-Infinity";
    } else if (field.size == 4) {
      appendNumber(out, float(value)); // the shortest text of the float
    } else {
      appendNumber(out, value);
    }
    break;
  }
  case FieldType::String: {
    const auto *text = reinterpret_cast<const char *>(bytes);
    appendEscaped(out, std::string_view(text, strnlen(text, field.size)));
    break;
  }
  case FieldType::Timestamp: {
    int64_t nanos;
    std::memcpy(&nanos, bytes, 8);
    out += util::formatTimestamp(util::NanoTimestamp(util::NanoDuration(nanos)));
    break;
  }
  case FieldType::Duration: {
    int64_t nanos;
    std::memcpy(&nanos, bytes, 8);
    out += "PT";
    if (nanos < 0) {
      out += '-';
    }
    const uint64_t magnitude = nanos < 0 ? uint64_t(0) - uint64_t(nanos) : uint64_t(nanos);
    appendNumber(out, magnitude / 1'000'000'000);
    if (const uint64_t fraction = magnitude % 1'000'000'000; fraction != 0) {
      char digits[10] = "000000000";
      for (int i = 8, rest = int(fraction); i >= 0; --i, rest /= 10) {
        digits[i] = char('0' + rest % 10);
      }
      size_t size = 9;
      while (digits[size - 1] == '0') {
        --size;
      }
      out += '.';
      out.append(digits, size);
    }
    out += 'S';
    break;
  }
  case FieldType::SymbolIdOf: {
    SymbolId id;
    std::memcpy(&id, bytes, 8);
    if (id == UndefinedSymbol) {
      out += "\\N";
    } else {
      appendNumber(out, id); // without its table: the ID
    }
    break;
  }
  case FieldType::Record:
    break; // not a scalar: its fields are columns of their own
  }
}

std::string columnTypesSql(std::string_view relation) {
  // A domain is read as its base type; typelem of a type that isn't an array is not an element type (point: float8)
  return "SELECT a.attname, format_type(a.atttypid, a.atttypmod), b.oid, b.typcategory, coalesce(e.oid, 0), "
         "coalesce(e.typcategory, ' '), a.atttypid FROM pg_attribute a JOIN pg_type t ON t.oid = a.atttypid JOIN "
         "pg_type b ON "
         "b.oid = CASE WHEN t.typtype = 'd' THEN t.typbasetype ELSE t.oid END LEFT JOIN pg_type e ON e.oid = "
         "b.typelem AND b.typcategory = 'A' WHERE a.attrelid = " +
         std::string(relation) + " AND a.attnum > 0 AND NOT a.attisdropped ORDER BY a.attnum";
}

bool writeCast(const Field &field, const ColumnType &type, bool many, Cast &cast) {
  const Col c = colOf(type.oid, type.category);
  if (!many) {
    return scalarCast(field, c, cast);
  }
  if (c == Col::Array) {
    const Col element = colOf(type.element, type.elementCategory);
    return element != Col::Json && scalarCast(field, element, cast);
  }
  cast = c == Col::Json ? Cast::Json : Cast::Text;
  return field.type != FieldType::Record && (c == Col::Text || c == Col::Json);
}

bool readable(const Field &field, const ColumnType &type) {
  const Col c = colOf(type.oid, type.category);
  switch (field.type) {
  case FieldType::String:
    return true; // the text of any value
  case FieldType::Bool:
    return c == Col::Bool || isInteger(c) || c == Col::Numeric || c == Col::Text || c == Col::Json;
  case FieldType::Int:
  case FieldType::UInt:
    return isInteger(c) || c == Col::Numeric || c == Col::Bool || c == Col::Text || c == Col::Json;
  case FieldType::Float:
    return isNumber(c) || c == Col::Bool || c == Col::Text || c == Col::Json;
  case FieldType::Timestamp:
  case FieldType::Duration:
    return c == (field.type == FieldType::Timestamp ? Col::Time : Col::Interval) || isInteger(c) || c == Col::Numeric ||
           c == Col::Text;
  case FieldType::SymbolIdOf:
    return c == Col::Text || c == Col::Enum || isInteger(c) || c == Col::Numeric;
  case FieldType::Record:
    break;
  }
  return false;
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

void appendCopyCast(std::string &out, const Field &field, const void *p, Cast cast, const SymbolStore *names) {
  switch (cast) {
  case Cast::Text:
  case Cast::Json:
    if (field.type == FieldType::SymbolIdOf && names != nullptr) {
      const SymbolId id = symbolAt(p, names);
      if (id == UndefinedSymbol) {
        out += "\\N";
      } else if (cast == Cast::Json) {
        std::string json;
        appendJsonString(json, symbolText(*names, id));
        appendEscaped(out, json);
      } else {
        appendEscaped(out, symbolText(*names, id));
      }
    } else if (cast == Cast::Json) {
      std::string json;
      detail::appendJsonValue(json, field, p);
      appendEscaped(out, json);
    } else {
      appendCopyValue(out, field, p);
    }
    break;
  case Cast::Id:
    if (symbolAt(p, names) == UndefinedSymbol) {
      out += "\\N";
    } else {
      appendCopyValue(out, field, p);
    }
    break;
  case Cast::Number:
    out += *static_cast<const std::byte *>(p) != std::byte{0} ? '1' : '0';
    break;
  case Cast::Nanos:
    appendNumber(out, nanosAt(p));
    break;
  }
}

void appendElement(std::string &out, const Field &field, const void *p, Cast cast, const SymbolStore *names) {
  if (field.type == FieldType::SymbolIdOf) {
    const SymbolId id = symbolAt(p, names);
    if (id == UndefinedSymbol) {
      out += nullElement(cast);
    } else if (cast == Cast::Id || names == nullptr) {
      appendNumber(out, id);
    } else if (cast == Cast::Json) {
      appendJsonString(out, symbolText(*names, id));
    } else {
      appendArrayText(out, symbolText(*names, id));
    }
    return;
  }
  switch (cast) {
  case Cast::Json:
    detail::appendJsonValue(out, field, p);
    break;
  case Cast::Text:
    if (field.type == FieldType::String) {
      const auto *text = static_cast<const char *>(p);
      appendArrayText(out, std::string_view(text, strnlen(text, field.size)));
    } else {
      appendCopyValue(out, field, p); // no character to escape but in a String
    }
    break;
  case Cast::Number:
  case Cast::Nanos:
  case Cast::Id:
    appendCopyCast(out, field, p, cast, names);
    break;
  }
}

bool parseInterval(std::string_view text, int64_t &nanos) {
  if (text.empty() || text[0] != 'P') {
    return false;
  }
  text.remove_prefix(1);
  bool time = false;
  bool any = false;
  bool anyTime = false; // a part after the T
  // Whole seconds and nanoseconds apart: each fits in 64 bits, and only the sum must fit in int64 nanoseconds, as
  // in P200000DT-4800000H (PostgreSQL keeps the days apart from the time). MSVC has no __int128.
  int64_t seconds = 0, nanoseconds = 0;
  while (!text.empty()) {
    if (text[0] == 'T') {
      if (time) {
        return false;
      }
      time = true;
      text.remove_prefix(1);
      continue;
    }
    size_t end = 0;
    while (end < text.size() &&
           (text[end] == '-' || text[end] == '+' || text[end] == '.' || (text[end] >= '0' && text[end] <= '9'))) {
      ++end;
    }
    if (end == 0 || end == text.size()) {
      return false;
    }
    int64_t billionths = 0; // of the unit
    if (!parseBillionths(text.substr(0, end), billionths)) {
      return false;
    }
    int64_t unit; // in seconds
    switch (text[end]) {
    case 'W':
      unit = 7 * 86'400;
      break;
    case 'D':
      unit = 86'400;
      break;
    case 'H':
      unit = 3'600;
      break;
    case 'M':
      if (!time) {
        return false; // months
      }
      unit = 60;
      break;
    case 'S':
      unit = 1;
      break;
    default:
      return false; // years, or not ISO 8601
    }
    if (time != (unit <= 3'600)) {
      return false; // days and weeks before the T, hours, minutes and seconds after it
    }
    // A part adds less than 2^53 to each: a sum below 2^62 can't overflow, one above needs thousands of parts
    seconds += billionths / 1'000'000'000 * unit;
    nanoseconds += billionths % 1'000'000'000 * unit;
    if (std::abs(seconds) > (int64_t(1) << 62) || std::abs(nanoseconds) > (int64_t(1) << 62)) {
      return false;
    }
    any = true;
    anyTime = time;
    text.remove_prefix(end + 1);
  }
  if (!any || (time && !anyTime)) {
    return false;
  }
  seconds += nanoseconds / 1'000'000'000;
  nanoseconds %= 1'000'000'000;
  if (nanoseconds < 0) {
    nanoseconds += 1'000'000'000;
    --seconds;
  }
  return util::combineNanoseconds(seconds, nanoseconds, nanos);
}

void setFieldFromText(const Field &field,
                      void *p,
                      std::string_view text,
                      uint32_t oid,
                      const std::string &path,
                      const SymbolTables *tables) {
  const bool integer = oid == Int8Oid || oid == Int4Oid || oid == Int2Oid || oid == NumericOid;
  switch (field.type) {
  case FieldType::Bool:
  case FieldType::Int:
  case FieldType::UInt:
    if (oid == BoolOid) {
      if (text != "t" && text != "f") {
        fail(path, std::string(text) + " is not true or false");
      }
      detail::setFieldBool(field, p, text == "t", path); // 1 or 0 for an integer
      return;
    }
    break;
  case FieldType::Float:
    if (oid == BoolOid) {
      if (text != "t" && text != "f") {
        fail(path, std::string(text) + " is not true or false");
      }
      detail::setFieldFloat(field, p, text == "t" ? 1 : 0, path);
      return;
    }
    if (text == "NaN") {
      detail::setFieldFloat(field, p, std::numeric_limits<double>::quiet_NaN(), path);
      return;
    }
    if (text == "Infinity" || text == "-Infinity") {
      detail::setFieldFloat(
          field, p, text[0] == '-' ? -std::numeric_limits<double>::infinity() : std::numeric_limits<double>::infinity(),
          path);
      return;
    }
    break;
  case FieldType::Timestamp:
  case FieldType::Duration:
    if (integer) {
      int64_t nanos = 0;
      if (std::from_chars(text.data(), text.data() + text.size(), nanos).ptr != text.data() + text.size()) {
        fail(path, std::string(text) + " is not an integer");
      }
      detail::setFieldNanos(field, p, nanos, field.type == FieldType::Timestamp, path);
      return;
    }
    if (field.type == FieldType::Timestamp && (oid == TimestamptzOid || oid == TimestampOid)) {
      // 2025-12-20 10:00:00.5+00 in UTC (SessionOptions), or without a zone: UTC too. A date: as a text
      std::string_view time = text;
      if (time.ends_with("+00")) {
        time.remove_suffix(3);
      }
      try {
        detail::setFieldNanos(field, p, util::parseTimestamp(time).time_since_epoch().count(), true, path);
      } catch (const std::invalid_argument &) {
        fail(path, std::string(text) + " is not a time from 1678 to 2261");
      }
      return;
    }
    if (field.type == FieldType::Duration && oid == IntervalOid) {
      int64_t nanos = 0;
      if (!parseInterval(text, nanos)) {
        fail(path, std::string(text) + " is not an interval of fixed length (no months or years)");
      }
      detail::setFieldNanos(field, p, nanos, false, path);
      return;
    }
    break;
  case FieldType::SymbolIdOf:
    if (integer) {
      int64_t id = 0;
      if (std::from_chars(text.data(), text.data() + text.size(), id).ptr != text.data() + text.size()) {
        fail(path, std::string(text) + " is not an integer");
      }
      detail::setFieldInt(field, p, id, path); // the ID of a symbol
      return;
    }
    break;
  default:
    break;
  }
  detail::setFieldText(field, p, text, path, tables);
}

} // namespace native::engine::pg
