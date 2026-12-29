// KdbPublisher: the messages of a ring node into the tables of a q process over its IPC (KdbNodes.hpp)

#include "native/engine/KdbNodes.hpp"

#include "KdbIpc.hpp"
#include "KdbLink.hpp"
#include "NetIo.hpp"
#include "NodeParams.hpp"
#include "RecordSchema.hpp"
#include "native/Timer.hpp"
#include "native/engine/Config.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/Symbol.hpp"
#include "native/log.hpp"
#include "native/util/Cpu.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

namespace native::engine {

namespace {

using kdb::Type;
using Cell = RecordSchema::Cell;
using Kind = RecordSchema::Cell::Kind;

const std::initializer_list<std::string_view> Keys = {
    "ring",          "address",    "user",    "password", "messages",  "function", "format",    "buffer",
    "flushInterval", "sendThread", "symbols", "compress", "reconnect", "timeout",  "sendBuffer"};
/// The connection is retried, and the work of the stop waited for, in steps of this
constexpr auto Tick = std::chrono::milliseconds(100);
/// At the stop, the rows still waiting are sent for this long at most
constexpr auto StopWait = std::chrono::seconds(5);
/// Rows of a buffer at most
constexpr uint64_t MaxBufferRows = uint64_t(1) << 20;
/// Buffers of a table at most
constexpr uint64_t MaxCopies = 64;
/// The largest response of q that the node reads: a meta
constexpr size_t MaxResponse = size_t(64) << 20;
/// q sends compressed only the messages of more than this
constexpr size_t CompressAbove = 2000;
/// The largest message of q with the capability of the login (3): 2 GiB
constexpr uint64_t MaxMessage = uint64_t(std::numeric_limits<int32_t>::max());
/// A vector of q: its type, its attributes and its count, then its items
constexpr size_t VectorHead = 6;
/// q's times start at 2000-01-01, the engine's at 1970-01-01
constexpr int64_t EpochNanos = 946'684'800'000'000'000;
constexpr int64_t DayNanos = 86'400'000'000'000;
constexpr int64_t MilliNanos = 1'000'000;
constexpr int64_t LongNull = std::numeric_limits<int64_t>::min();
constexpr int32_t IntNull = std::numeric_limits<int32_t>::min();
constexpr double NaN = std::numeric_limits<double>::quiet_NaN();

/// The names of the messages: the keys of the map
const ConfigValue &messagesOf(const ConfigValue &params) {
  const ConfigValue &messages = params["messages"];
  if (messages.kind() != ConfigValue::Kind::Map || messages.size() == 0) {
    throw ConfigError(messages.isNull() ? params.location() : messages.location(),
                      "messages: a map of message names to {table, symbol, columns}, e.g. Trades: {table: trade}");
  }
  return messages;
}

/// The field `name` of the records of a symbol table
const detail::RecordColumn *nameColumn(const std::vector<detail::RecordColumn> &columns) {
  for (const detail::RecordColumn &column : columns) {
    if ((column.alias.empty() ? column.name : column.alias) == "name" && column.field->type == FieldType::String) {
      return &column;
    }
  }
  return nullptr;
}

/// q's columns in a response of meta: their names and their types (meta's t)
std::vector<std::pair<std::string, char>> metaColumns(const kdb::Object &meta) {
  const auto column = [](const kdb::Object &table, std::string_view name) -> std::optional<kdb::Object> {
    uint32_t i = 0;
    for (const std::string_view each : table.keys().symbols()) {
      if (each == name) {
        return table.values().objects()[i];
      }
      ++i;
    }
    return std::nullopt;
  };
  if ((meta.type() == Type::Dict || meta.type() == Type::SortedDict) && meta.keys().type() == Type::Table &&
      meta.values().type() == Type::Table) {
    const std::optional<kdb::Object> names = column(meta.keys(), "c");
    const std::optional<kdb::Object> types = column(meta.values(), "t");
    if (names && types && names->type() == Type::Symbol && !names->isAtom() && types->type() == Type::Char &&
        !types->isAtom() && names->size() == types->size()) {
      std::vector<std::pair<std::string, char>> columns;
      const std::string_view codes = types->text();
      size_t i = 0;
      for (const std::string_view name : names->symbols()) {
        columns.emplace_back(std::string(name), codes[i++]);
      }
      return columns;
    }
  }
  throw std::invalid_argument("meta gave no table of columns c and t");
}

/// "time n, sym s, price f": what a reconnect compares
std::string metaText(const std::vector<std::pair<std::string, char>> &columns) {
  std::string text;
  for (const auto &[name, code] : columns) {
    text += (text.empty() ? "" : ", ") + name + " " + code;
  }
  return text;
}

/// The sync message "meta `table", or "(keys `table;meta `table)" for q's upsert, which needs the keys
std::string checkQuery(const std::string &table, bool keys) {
  std::string message;
  kdb::Writer writer(message);
  writer.begin(kdb::MessageType::Sync);
  writer.chars(keys ? "(keys `" + table + ";meta `" + table + ")" : "meta `" + table);
  writer.end();
  return message;
}

/// The key columns in the answer of "(keys `table;meta `table)", and its meta
std::pair<std::vector<std::string>, kdb::Object> keysAndMeta(const kdb::Object &answer) {
  if (answer.type() == Type::List && answer.size() == 2) {
    const kdb::Object keys = answer.objects()[0];
    if (keys.type() == Type::Symbol && !keys.isAtom()) {
      std::vector<std::string> names;
      for (const std::string_view name : keys.symbols()) {
        names.emplace_back(name);
      }
      return {std::move(names), answer.objects()[1]};
    }
  }
  throw std::invalid_argument("(keys; meta) gave no list of the key columns and the meta");
}

/// "keys sym; time n, sym s, price f" (q's upsert) or "time n, sym s, price f": what a reconnect compares
std::string checkText(const std::vector<std::string> *keys, const std::vector<std::pair<std::string, char>> &columns) {
  std::string text;
  if (keys != nullptr) {
    text = "keys";
    for (const std::string &key : *keys) {
      text += " " + key;
    }
    text += "; ";
  }
  return text + metaText(columns);
}

template <class T> void store(char *at, T value) { std::memcpy(at, &value, sizeof(value)); }

/// An item of a vector of integers of q (T: its item) from a cell: Bool, Int or UInt. A value outside the range of T
/// becomes its null (0 for a byte, which has none): true for it.
template <class T> bool putInteger(char *at, const Cell &cell) {
  constexpr bool Byte = std::is_same_v<T, uint8_t>;
  constexpr int64_t Null = Byte ? 0 : int64_t(std::numeric_limits<T>::min());
  constexpr int64_t Low = Byte ? 0 : Null + 1;
  constexpr int64_t High = int64_t(std::numeric_limits<T>::max());
  switch (cell.kind) {
  case Kind::Bool:
    store(at, T(cell.boolean ? 1 : 0));
    return false;
  case Kind::Int: {
    const bool inside = cell.integer >= Low && cell.integer <= High;
    store(at, T(inside ? cell.integer : Null));
    return !inside;
  }
  case Kind::UInt: {
    const bool inside = cell.unsignedInteger <= uint64_t(High);
    store(at, T(inside ? int64_t(cell.unsignedInteger) : Null));
    return !inside;
  }
  default:
    store(at, T(Null));
    return false;
  }
}

/// An item of a vector of q of a fixed width from a cell of the type the plan gave its column: true for a value
/// outside the range of the type, written as its null
bool putItem(char *at, Type type, const Cell &cell) {
  switch (type) {
  case Type::Boolean:
    store(at, uint8_t(cell.kind == Kind::Bool && cell.boolean ? 1 : 0));
    return false;
  case Type::Byte:
    return putInteger<uint8_t>(at, cell);
  case Type::Short:
    return putInteger<int16_t>(at, cell);
  case Type::Int:
    return putInteger<int32_t>(at, cell);
  case Type::Long:
    return putInteger<int64_t>(at, cell);
  case Type::Real:
    store(at, float(cell.kind == Kind::Float ? cell.number : NaN));
    return false;
  case Type::Float:
    store(at, cell.kind == Kind::Float ? cell.number : NaN);
    return false;
  case Type::Timestamp:
  case Type::Date:
  case Type::Datetime: {
    const bool valid = cell.kind == Kind::Timestamp;
    const bool inside = !valid || cell.integer > LongNull + EpochNanos; // its time since 2000 is no null
    const bool has = valid && inside;
    const int64_t since = has ? cell.integer - EpochNanos : 0;
    if (type == Type::Timestamp) {
      store(at, has ? since : LongNull);
    } else if (type == Type::Date) {
      const int64_t days = since / DayNanos - (since % DayNanos < 0 ? 1 : 0); // the day it is in
      store(at, has ? int32_t(days) : IntNull);
    } else {
      store(at, has ? double(since) / double(DayNanos) : NaN);
    }
    return !inside;
  }
  case Type::Timespan: {
    const bool valid = cell.kind == Kind::Duration;
    store(at, valid ? cell.integer : LongNull);
    return valid && cell.integer == LongNull;
  }
  case Type::Time: {
    const bool valid = cell.kind == Kind::Duration;
    const int64_t millis = valid ? cell.integer / MilliNanos : 0;
    const bool inside = !valid || (millis > IntNull && millis <= std::numeric_limits<int32_t>::max());
    store(at, valid && inside ? int32_t(millis) : IntNull);
    return !inside;
  }
  default:
    return false;
  }
}

/// A vector of q in a buffer: its bytes, of which a vector of symbols or strings has written size
struct Vector {
  std::string bytes;
  size_t size = 0;
};

/// A vector of bytes bytes, with its header: its type, no attribute, its count
void vectorOf(Vector &vector, Type type, size_t bytes) {
  vector.bytes.assign(bytes, '\0');
  vector.bytes[0] = char(type);
  vector.size = VectorHead;
}

NN_NOINLINE void grow(Vector &vector, size_t more) {
  vector.bytes.resize(std::max(vector.bytes.size() * 2, vector.size + more));
}

/// Where more bytes go at the end of a vector of symbols or strings
NN_ALWAYS_INLINE char *extend(Vector &vector, size_t more) {
  if (vector.size + more > vector.bytes.size()) [[unlikely]] {
    grow(vector, more);
  }
  char *at = vector.bytes.data() + vector.size;
  vector.size += more;
  return at;
}

/// A symbol: its text, then a NUL
NN_ALWAYS_INLINE void appendSymbol(Vector &vector, std::string_view text) {
  char *to = extend(vector, text.size() + 1);
  std::memcpy(to, text.data(), text.size());
  to[text.size()] = '\0';
}

/// A char vector, an item of a list of strings
NN_ALWAYS_INLINE void appendChars(Vector &vector, std::string_view text) {
  char *to = extend(vector, VectorHead + text.size());
  to[0] = char(Type::Char);
  to[1] = 0;
  store(to + 2, uint32_t(text.size()));
  std::memcpy(to + VectorHead, text.data(), text.size());
}

/// The text of a String field: up to its first NUL
NN_ALWAYS_INLINE std::string_view textOf(const std::byte *p, uint32_t size) {
  const auto *text = reinterpret_cast<const char *>(p);
  const void *nul = std::memchr(text, 0, size);
  return {text, nul != nullptr ? size_t(static_cast<const char *>(nul) - text) : size_t(size)};
}

/// The pairs of a field and a vector of q that the node writes without RecordSchema::cell(), from a value at a fixed
/// offset of the message: what cell() and putItem() would write
enum class Fast : uint8_t {
  None,
  Long,      // int64_t to j
  ULong,     // uint64_t to j: null above its range
  Int,       // int32_t to i
  Float,     // double to f
  Real,      // float to e
  Boolean,   // bool to b
  Timestamp, // NanoTimestamp to p: since 2000
  Timespan,  // NanoDuration to n
  Chars,     // char[N] to C
  Symbol,    // char[N] to s
};

/// The Fast of a value of the schema (the type of its column final) into a vector of q
Fast fastOf(const RecordSchema::Column &value, Type type, bool strings) {
  if (!value.path.direct() || value.path.many()) {
    return Fast::None;
  }
  const Field &field = value.path.field();
  const auto is = [&](ColumnType column, Type to) { return value.type == column && type == to && !strings; };
  switch (field.type) {
  case FieldType::Bool:
    return is(ColumnType::Bool, Type::Boolean) ? Fast::Boolean : Fast::None;
  case FieldType::Int:
    return field.size == 8 && is(ColumnType::Int, Type::Long)  ? Fast::Long
           : field.size == 4 && is(ColumnType::Int, Type::Int) ? Fast::Int
                                                               : Fast::None;
  case FieldType::UInt:
    return field.size == 8 && is(ColumnType::UInt, Type::Long) ? Fast::ULong : Fast::None;
  case FieldType::Float:
    return field.size == 8 && is(ColumnType::Float, Type::Float)  ? Fast::Float
           : field.size == 4 && is(ColumnType::Float, Type::Real) ? Fast::Real
                                                                  : Fast::None;
  case FieldType::Timestamp:
    return is(ColumnType::Timestamp, Type::Timestamp) ? Fast::Timestamp : Fast::None;
  case FieldType::Duration:
    return is(ColumnType::Duration, Type::Timespan) ? Fast::Timespan : Fast::None;
  case FieldType::String:
    return value.type != ColumnType::String ? Fast::None
           : strings                        ? Fast::Chars
           : type == Type::Symbol           ? Fast::Symbol
                                            : Fast::None;
  default:
    return Fast::None;
  }
}

template <class T> T load(const std::byte *p) {
  T value;
  std::memcpy(&value, p, sizeof(value));
  return value;
}

/// Writes the value at p of a column of a Fast into the row of its vector: true for a value out of the range of q's
/// type, written as its null. size: of the field.
NN_ALWAYS_INLINE bool putFast(Vector &column, uint32_t row, Fast fast, uint32_t size, const std::byte *p) {
  char *items = column.bytes.data() + VectorHead;
  switch (fast) {
  case Fast::Long: {
    const auto value = load<int64_t>(p);
    store(items + size_t(row) * 8, value);
    return value == LongNull;
  }
  case Fast::ULong: {
    const auto value = load<uint64_t>(p);
    const bool inside = value <= uint64_t(std::numeric_limits<int64_t>::max());
    store(items + size_t(row) * 8, inside ? int64_t(value) : LongNull);
    return !inside;
  }
  case Fast::Int: {
    const auto value = load<int32_t>(p);
    store(items + size_t(row) * 4, value);
    return value == IntNull;
  }
  case Fast::Float:
    store(items + size_t(row) * 8, load<double>(p));
    return false;
  case Fast::Real:
    store(items + size_t(row) * 4, load<float>(p));
    return false;
  case Fast::Boolean:
    store(items + row, uint8_t(*p != std::byte{0} ? 1 : 0));
    return false;
  case Fast::Timestamp: {
    const auto nanos = load<int64_t>(p);
    const bool inside = nanos > LongNull + EpochNanos; // its time since 2000 is no null
    store(items + size_t(row) * 8, inside ? nanos - EpochNanos : LongNull);
    return !inside;
  }
  case Fast::Timespan: {
    const auto value = load<int64_t>(p);
    store(items + size_t(row) * 8, value);
    return value == LongNull;
  }
  case Fast::Chars:
    appendChars(column, textOf(p, size));
    return false;
  case Fast::Symbol:
    appendSymbol(column, textOf(p, size));
    return false;
  case Fast::None:
    break;
  }
  return false;
}

/// The bytes of a record with its arrays, compacted in the ring: to the end of its last array
uint64_t extentOf(const MsgInfo &info, const void *msg) {
  uint64_t end = align8(info.size);
  const Dim *dims = dimsOf(info, msg);
  for (uint32_t k = 0; k < info.dims; ++k) {
    end = std::max(end, uint64_t(dims[k].offset) + uint64_t(dims[k].count) * dims[k].elemSize);
  }
  return end;
}

} // namespace

/// The names of the symbols of a symbol table, as q's bytes with their NUL, read once per symbol
struct KdbPublisherNode::Names {
  const SymbolStore *store = nullptr;
  std::string bytes;        // the names one after the other
  std::vector<uint64_t> at; // by ID: offset << 20 | size with the NUL, 0 for one not read yet
};

/// The buffers of a table, written on the node's thread and sent by the thread that sends
struct KdbPublisherNode::Buffer {
  std::string head;            // the header and the start of the message, up to its first column
  std::vector<Vector> columns; // a vector each: type, attributes, count, then the items
  uint32_t rows = 0;
  uint64_t outside = 0;                        // values out of range
  std::chrono::steady_clock::time_point first; // when its first row came (flushInterval)
  // Set when it is closed, then read by the thread that sends
  std::vector<netio::iovec> parts;
  uint64_t bytes = 0;
  std::string plain, packed;    // compress
  std::atomic<bool> free{true}; // the node's thread may fill it
};

struct KdbPublisherNode::Table {
  KdbPublisherNode *node = nullptr;
  std::string message;
  std::string name;     // of q
  std::string location; // of its entry in the config
  std::string symbol = "sym";
  const MsgInfo *info = nullptr;
  std::optional<RecordSchema> schema; // the columns of the values of the message, then of the paths of the config

  // The values sent, in the order of q's columns: the symbol's name (source 0) or a column of the schema (source 1 +
  // its index), as a vector of q's type (Char with strings: a list of char vectors)
  struct Send {
    size_t source;
    Type type;
    bool strings = false;
    uint32_t width = 0; // of an item, 0 for symbols and strings
    // A value at a fixed offset of the message, whose types the node writes itself (fastOf()), else None
    Fast fast = Fast::None;
    uint32_t offset = 0;
    uint32_t size = 0; // of the field
  };
  std::vector<Send> sends;
  std::vector<std::string> names; // of the columns sent
  bool timeFilled = false;        // the first column, a timespan, is the function's
  std::string meta;               // q's columns at the start (metaText())

  std::vector<std::unique_ptr<Buffer>> buffers;
  Buffer *current = nullptr; // the one filled, if any
  uint32_t next = 0;         // the one after it

  std::string function; // what q calls: the entry's, else the node's, or q's upsert for latest
  bool upsert = false;  // latest without a function: q's upsert, into a table keyed by the symbol's column alone
  bool asTable = false; // the rows as a table: format table, or latest
  // latest: the last message of each symbol, by ID, with its arrays; those not written yet, in their order, until a
  // buffer is free (then one row per symbol in a message: q's upsert doesn't say which of two rows of a key wins)
  bool latest = false;
  std::vector<std::vector<uint64_t>> copies;
  std::vector<uint32_t> dirty;
  std::vector<uint8_t> isDirty;
  std::chrono::steady_clock::time_point firstDirty; // flushInterval
};

/// The buffers closed, in their order, from the node's thread to the thread that sends: an SPSC ring of pointers with
/// a slot for every buffer, which never fills
struct KdbPublisherNode::Handoff {
  explicit Handoff(size_t buffers) : slots(std::bit_ceil(std::max<size_t>(buffers, 2))), mask(slots.size() - 1) {}
  void push(Buffer *buffer) {
    const uint64_t at = tail.load(std::memory_order_relaxed);
    slots[at & mask] = buffer;
    tail.store(at + 1, std::memory_order_release);
  }
  Buffer *front() const {
    const uint64_t at = head.load(std::memory_order_relaxed);
    return at == tail.load(std::memory_order_acquire) ? nullptr : slots[at & mask];
  }
  void pop() { head.store(head.load(std::memory_order_relaxed) + 1, std::memory_order_release); }
  bool empty() const { return head.load(std::memory_order_acquire) == tail.load(std::memory_order_acquire); }

  std::vector<Buffer *> slots;
  uint64_t mask;
  alignas(64) std::atomic<uint64_t> tail{0}; // the node's thread
  alignas(64) std::atomic<uint64_t> head{0}; // the thread that sends
};

KdbPublisherNode::KdbPublisherNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
  const ConfigValue &params = readParams(config, config.type, Keys);
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a " + config.type + " reads its ring on a thread of its own: give the node a thread");
  }
  if (!params.has("ring")) {
    throw ConfigError(params.location(),
                      "ring: the Disruptor, ThrottleDisruptor or ConflatedDisruptor node that carries the messages");
  }
  _ringName = params["ring"].asString();
  _ringLocation = params["ring"].location();
  const sockaddr_storage address = netio::resolveParam(params, "address");
  std::string login = kdb::readLogin(params);
  if (params.has("function")) {
    _function = params["function"].asString();
    if (!kdb::isName(_function)) {
      throw ConfigError(params["function"].location(), "function: the name of a function of q, e.g. .u.upd");
    }
  }
  if (params.has("format")) {
    const std::string format = params["format"].asString();
    if (format != "list" && format != "table") {
      throw ConfigError(params["format"].location(), "format: list (of the columns) or table");
    }
    _asTable = format == "table";
  }
  if (params.has("buffer")) {
    const ConfigValue &buffer = params["buffer"];
    if (buffer.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(buffer.location(), "buffer: {size, copies}, e.g. {size: 4096, copies: 4}");
    }
    for (const std::string &key : buffer.keys()) {
      if (key != "size" && key != "copies") {
        throw ConfigError(buffer[key].location(), "buffer: unknown key " + key + " (size, copies)");
      }
    }
    if (buffer.has("size")) {
      const uint64_t rows = buffer["size"].asUnsigned(MaxBufferRows);
      if (rows == 0) {
        throw ConfigError(buffer["size"].location(), "buffer: size: the rows of a buffer, at least 1");
      }
      _bufferRows = uint32_t(rows);
    }
    if (buffer.has("copies")) {
      const uint64_t copies = buffer["copies"].asUnsigned(MaxCopies);
      if (copies == 0) {
        throw ConfigError(buffer["copies"].location(), "buffer: copies: the buffers of a table, at least 1");
      }
      _copies = uint32_t(copies);
    }
  }
  if (params.has("flushInterval")) {
    _flushInterval = params["flushInterval"].asDuration(); // 0: at the end of each batch
    if (_flushInterval < util::NanoDuration::zero()) {
      throw ConfigError(params["flushInterval"].location(), "flushInterval: a duration, 0 or more");
    }
  }
  const ConfigValue &messages = messagesOf(params);
  for (const std::string &name : messages.keys()) {
    const ConfigValue &entry = messages[name];
    if (entry.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(entry.location(), "messages: " + name + ": {table, symbol, columns}, e.g. {table: trade}");
    }
    for (const std::string &key : entry.keys()) {
      if (key != "table" && key != "symbol" && key != "columns" && key != "mode" && key != "function") {
        throw ConfigError(entry[key].location(),
                          "messages: " + name + ": unknown key " + key + " (table, symbol, columns, mode, function)");
      }
    }
    if (entry.has("table") && !kdb::isName(entry["table"].asString())) {
      throw ConfigError(entry["table"].location(), "table: the name of a table of q, e.g. trade or .md.quote");
    }
    if (entry.has("mode") && entry["mode"].asString() != "append" && entry["mode"].asString() != "latest") {
      throw ConfigError(entry["mode"].location(), "mode: append (every message) or latest (of each symbol)");
    }
    if (entry.has("function") && !kdb::isName(entry["function"].asString())) {
      throw ConfigError(entry["function"].location(), "function: the name of a function of q, e.g. .u.upd");
    }
    _configured.push_back(name);
  }
  _compress = params.has("compress") && params["compress"].asBool();
  _reconnect = readInterval(params, "reconnect", std::chrono::seconds(1));
  _timeout = std::max(std::chrono::milliseconds(1), std::chrono::duration_cast<std::chrono::milliseconds>(
                                                        readInterval(params, "timeout", std::chrono::seconds(10))));
  const std::string symbols = params.has("symbols") ? params["symbols"].asString() : "main";
  if (const RecordInfo *info = engine.registry().symbol(symbols); info == nullptr) {
    throw ConfigError(params.has("symbols") ? params["symbols"].location() : params.location(),
                      "unknown symbol type " + symbols);
  } else if (params.has("symbols")) {
    _store = readSymbols(engine, params);
  } else {
    _store = engine.findSymbolStore(info->id); // the table main, if the config has one
  }
  if (_store != nullptr) {
    const std::vector<detail::RecordColumn> columns = detail::recordColumns(_store->info());
    const detail::RecordColumn *name = nameColumn(columns);
    if (name == nullptr) {
      throw ConfigError(params.location(), "symbols: the type " + std::string(_store->info().type) +
                                               " has no text field name, for the column of the symbols");
    }
    _symbolNameOffset = name->offset;
    _symbolNameSize = name->field->size;
  }
  _io = engineThread();
  _sender = _io;
  if (params.has("sendThread")) {
    const std::string sendThread = params["sendThread"].asString();
    if (sendThread.empty() || sendThread == config.thread) {
      throw ConfigError(params["sendThread"].location(),
                        "sendThread: another thread than the node's, which then sends the buffers itself");
    }
    _sender = &engine.thread(sendThread);
  }
  // q answers no async message: once logged in, the connection is read only when it is readable
  _link = std::make_unique<kdb::Link>(*_sender, address, std::move(login), MaxResponse, true);
  if (params.has("sendBuffer")) {
    _link->setBuffers({int(params["sendBuffer"].asUnsigned(INT32_MAX)), 0});
  }
  _names = std::make_unique<Names>();
  _names->store = _store;
}

KdbPublisherNode::~KdbPublisherNode() = default;

std::string KdbPublisherNode::describe() const {
  std::string text = label() + ":";
  bool first = true;
  for (const auto &table : _tables) {
    text += std::string(first ? " " : ", ") + table->message + " -> " + table->name;
    if (table->latest) {
      text += " (latest, " + table->function + ")";
    } else if (table->function != _function) {
      text += " (" + table->function + ")";
    }
    first = false;
  }
  text += "; " + _function + (_asTable ? " (tables)" : "") + " at " + _link->where() +
          (_compress ? ", compressed" : "") + "; ring " + _ringName + ", " + std::to_string(_copies) + " x " +
          std::to_string(_bufferRows) + " rows";
  if (_flushInterval.count() != 0) {
    text += ", flush " + util::formatDuration(_flushInterval);
  }
  text += "; thread " + thread();
  if (_sender != _io) {
    text += ", send thread " + _sender->name();
  }
  return text;
}

void KdbPublisherNode::onRegisterMsg(Dispatcher &dispatcher) {
  if (std::ranges::find(_configured, dispatcher.name()) == _configured.end()) {
    return;
  }
  _registered.push_back(&dispatcher);
  if (_subscriber.disruptor() != nullptr) {
    subscribe(dispatcher);
  }
}

void KdbPublisherNode::init() {
  try {
    _subscriber = engine().addDisruptorSubscriber(this, _ringName);
  } catch (const std::exception &e) {
    throw ConfigError(_ringLocation, e.what());
  }
  for (const std::string &message : _configured) {
    if (!_subscriber.disruptor()->filter().matches(message)) {
      throw ConfigError(params()["messages"][message].location(),
                        "messages: " + message + ": the ring " + _ringName + " doesn't carry it");
    }
  }
  for (Dispatcher *dispatcher : _registered) {
    subscribe(*dispatcher);
  }
}

void KdbPublisherNode::subscribe(Dispatcher &dispatcher) {
  const MsgInfo &info = dispatcher.info();
  if (info.fields == nullptr) {
    throw std::invalid_argument(label() + ": message " + std::string(dispatcher.name()) + " of type " +
                                std::string(info.type) + " has no NN_FIELDS: no columns for it");
  }
  std::unique_ptr<Table> table = tableOf(std::string(dispatcher.name()), info);
  _subscriber.subscribe(dispatcher.name(), info, _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(),
                        table->latest ? &KdbPublisherNode::onLatest : &KdbPublisherNode::onMessage, table.get());
  _tables.push_back(std::move(table));
}

std::unique_ptr<KdbPublisherNode::Table> KdbPublisherNode::tableOf(const std::string &message, const MsgInfo &info) {
  const ConfigValue &entry = params()["messages"][message];
  auto table = std::make_unique<Table>();
  table->node = this;
  table->message = message;
  table->info = &info;
  table->location = entry.location();
  if (entry.has("table")) {
    table->name = entry["table"].asString();
  } else {
    table->name = message;
    std::ranges::transform(table->name, table->name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (!kdb::isName(table->name)) {
      throw ConfigError(table->location, "messages: " + message + ": table: the name of a table of q");
    }
  }
  if (entry.has("symbol")) {
    table->symbol = entry["symbol"].asString();
    if (table->symbol.empty()) {
      throw ConfigError(entry["symbol"].location(), "symbol: the name of a column");
    }
  }
  table->schema.emplace(info, entry["columns"], engine().symbolTables(), "message " + message, table->location,
                        table->symbol);
  table->latest = entry.has("mode") && entry["mode"].asString() == "latest";
  table->upsert = table->latest && !entry.has("function");
  table->function = entry.has("function") ? entry["function"].asString() : table->upsert ? "upsert" : _function;
  table->asTable = _asTable || table->latest;
  return table;
}

void KdbPublisherNode::plan(Table &table, const kdb::Object &answer) {
  std::vector<std::string> keys;
  std::vector<std::pair<std::string, char>> columns;
  if (table.upsert) {
    auto [names, meta] = keysAndMeta(answer);
    if (names != std::vector<std::string>{table.symbol}) {
      std::string have;
      for (const std::string &name : names) {
        have += (have.empty() ? "" : ", ") + name;
      }
      throw std::invalid_argument("mode latest upserts by the column " + table.symbol +
                                  ": the table must be keyed by it alone, not " +
                                  (names.empty() ? std::string("unkeyed") : "by " + have));
    }
    keys = std::move(names);
    columns = metaColumns(meta);
  } else {
    columns = metaColumns(answer);
  }
  const std::vector<RecordSchema::Column> &values = table.schema->columns();
  std::vector<uint8_t> used(values.size() + 1, 0); // the symbol's, then the values'
  table.sends.clear();
  table.names.clear();
  table.timeFilled = false;
  std::vector<ColumnType> types; // of the values, as the schema gives them
  types.push_back(ColumnType::String);
  for (const RecordSchema::Column &value : values) {
    types.push_back(value.type);
  }
  for (size_t k = 0; k < columns.size(); ++k) {
    const auto &[name, code] = columns[k];
    size_t source = 0;
    if (name != table.symbol) {
      const auto found = std::ranges::find(values, name, &RecordSchema::Column::name);
      if (found == values.end()) {
        if (k == 0 && code == 'n' && !table.upsert) {
          table.timeFilled = true; // tick.q's time
          continue;
        }
        throw std::invalid_argument("the column " + name + " has no value of message " + table.message +
                                    ": name the field or the path that fills it in columns");
      }
      source = size_t(found - values.begin()) + 1;
    }
    used[source] = 1;
    const ColumnType have = types[source];
    // The type of the vector sent, and the type of the cells of the schema that it is written from
    Table::Send send{source, Type::List};
    ColumnType from = have;
    switch (code) {
    case 'b':
      send.type = Type::Boolean;
      from = ColumnType::Bool;
      break;
    case 'x':
    case 'h':
    case 'i':
    case 'j':
      send.type = code == 'x' ? Type::Byte : code == 'h' ? Type::Short : code == 'i' ? Type::Int : Type::Long;
      from = have == ColumnType::Bool || have == ColumnType::UInt ? have : ColumnType::Int;
      break;
    case 'e':
    case 'f':
      send.type = code == 'e' ? Type::Real : Type::Float;
      from = ColumnType::Float;
      break;
    case 's':
      send.type = Type::Symbol;
      from = ColumnType::String;
      break;
    case 'C':
      send.type = Type::Char;
      send.strings = true;
      from = ColumnType::String;
      break;
    case 'p':
    case 'd':
    case 'z':
      send.type = code == 'p' ? Type::Timestamp : code == 'd' ? Type::Date : Type::Datetime;
      from = ColumnType::Timestamp;
      break;
    case 'n':
    case 't':
      send.type = code == 'n' ? Type::Timespan : Type::Time;
      from = ColumnType::Duration;
      break;
    case ' ': // a general column, which takes the type of its first rows: the natural one, symbols for text
      switch (have) {
      case ColumnType::Bool:
        send.type = Type::Boolean;
        break;
      case ColumnType::Int:
      case ColumnType::UInt:
        send.type = Type::Long;
        break;
      case ColumnType::Float:
        send.type = Type::Float;
        break;
      case ColumnType::String:
        send.type = Type::Symbol;
        break;
      case ColumnType::Timestamp:
        send.type = Type::Timestamp;
        break;
      case ColumnType::Duration:
        send.type = Type::Timespan;
        break;
      }
      break;
    default:
      throw std::invalid_argument("the column " + name + " is of type " + kdb::describeType(code) +
                                  ", which no value of the engine gives: b x h i j e f s C p d z n t or ' '");
    }
    if (from != have) {
      if (source == 0) {
        throw std::invalid_argument("the column " + name + " (" + kdb::describeType(code) +
                                    ") can't take the names of the symbols: symbol (s) or string (C)");
      }
      try {
        table.schema->setType(source - 1, from);
      } catch (const std::invalid_argument &) {
        throw std::invalid_argument("the column " + name + " (" + kdb::describeType(code) + ") can't take " +
                                    RecordSchema::describe(values[source - 1]));
      }
    }
    send.width = send.strings ? 0 : uint32_t(kdb::widthOf(send.type));
    if (source != 0) {
      const RecordSchema::Column &value = values[source - 1];
      send.fast = fastOf(value, send.type, send.strings);
      send.offset = value.path.offset();
      send.size = value.path.field().size;
    }
    table.sends.push_back(send);
    table.names.push_back(name);
  }
  std::string missing;
  for (size_t source = 0; source < used.size(); ++source) {
    if (used[source] == 0) {
      missing += (missing.empty() ? "" : ", ") + (source == 0 ? table.symbol : values[source - 1].name);
    }
  }
  if (!missing.empty()) {
    throw std::invalid_argument("no column " + missing + " for message " + table.message);
  }
  uint64_t fixed = 0; // the bytes of a full buffer, but those of the symbols and strings
  for (const Table::Send &send : table.sends) {
    fixed += VectorHead + uint64_t(send.width) * _bufferRows;
  }
  if (fixed > MaxMessage) {
    throw std::invalid_argument("a buffer of " + std::to_string(_bufferRows) +
                                " rows takes more than the 2 GiB of a "
                                "message of q: a smaller buffer size");
  }
  table.meta = checkText(table.upsert ? &keys : nullptr, columns);
}

void KdbPublisherNode::makeBuffers(Table &table) {
  std::string head; // header, (function; `table; columns), up to the first column
  kdb::Writer writer(head);
  writer.begin(kdb::MessageType::Async);
  writer.list(3);
  if (table.upsert) {
    writer.chars(table.function); // evaluated by q: upsert is a keyword, not a name of the root
  } else {
    writer.symbol(table.function);
  }
  writer.symbol(table.name);
  if (table.asTable) {
    writer.table();
    writer.symbols(uint32_t(table.names.size()));
    for (const std::string &name : table.names) {
      writer.symbolItem(name);
    }
  }
  writer.list(uint32_t(table.sends.size()));
  writer.end();
  table.buffers.clear();
  for (uint32_t i = 0; i < _copies; ++i) {
    auto buffer = std::make_unique<Buffer>();
    buffer->head = head;
    for (const Table::Send &send : table.sends) {
      Vector &column = buffer->columns.emplace_back();
      if (send.strings) {
        vectorOf(column, Type::List, VectorHead + size_t(_bufferRows) * 16); // grows when needed
      } else if (send.width == 0) {
        vectorOf(column, Type::Symbol, VectorHead + size_t(_bufferRows) * 8);
      } else {
        vectorOf(column, send.type, VectorHead + size_t(_bufferRows) * send.width); // the items go at their place
      }
    }
    buffer->parts.reserve(1 + table.sends.size());
    table.buffers.push_back(std::move(buffer));
  }
  table.current = nullptr;
  table.next = 0;
}

void KdbPublisherNode::preStartReceive() {
  for (const std::string &message : _configured) {
    if (std::ranges::none_of(_tables, [&](const auto &table) { return table->message == message; })) {
      NN_LOG_WARNING(logger(), "{}: message {} has no publisher: nothing is sent to its table", label(), message);
    }
  }
  // Checked now, waiting for q: a wrong table or a q out of reach fails the start
  _sender->call([this] {
    _link->connectNow(_timeout);
    for (const auto &table : _tables) {
      const kdb::Object meta = [&] {
        try {
          return _link->queryNow(checkQuery(table->name, table->upsert), _timeout);
        } catch (const std::runtime_error &e) {
          throw ConfigError(table->location, "table " + table->name + ": " + e.what());
        }
      }();
      try {
        plan(*table, meta);
      } catch (const std::invalid_argument &e) {
        throw ConfigError(table->location, "table " + table->name + " of q at " + _link->where() + ": " + e.what());
      }
    }
    _link->goOn();
    _phase = Phase::Ready;
  });
  for (const auto &table : _tables) {
    makeBuffers(*table);
  }
  _handoff = std::make_unique<Handoff>(_tables.size() * _copies);
  NN_LOG_INFO(logger(), "{}", describe());
}

void KdbPublisherNode::startReceive() {
  _poller = _io->addPoller([this] {
    const bool did = pollRing();
    return (_sender == _io && send()) || did;
  });
  if (_flushInterval.count() != 0) {
    const util::NanoDuration period = std::max<util::NanoDuration>(std::chrono::milliseconds(1), _flushInterval / 4);
    _flushTimer = _io->startTimer(period, [this] {
      if (flush(false) && _sender == _io) {
        send();
      }
    });
  }
  _sender->call([this] {
    if (_sender != _io) {
      _sendPoller = _sender->addPoller([this] { return send(); });
    }
    // For the connection, its retries and its deadlines only: once Ready, what wakes the thread drives it (a buffer
    // handed over, the socket writable or readable), so that a missed event shows in the tests
    _ticker = _sender->startTimer(Tick, [this] { send(); });
    tick(_phase != Phase::Ready);
  });
}

void KdbPublisherNode::stopReceive() {
  if (_poller != 0) {
    _io->removePoller(_poller);
    _poller = 0;
    if (_flushTimer) {
      _flushTimer->close();
      _flushTimer.reset();
    }
    // What the publishers put in before they stopped, sent if q takes it in time
    const auto deadline = std::chrono::steady_clock::now() + StopWait;
    for (;;) {
      while (pollRing()) {
      }
      flush(true);
      if (_sender == _io) {
        send();
      }
      const bool waiting =
          !_subscriber.empty() || !_handoff->empty() || std::ranges::any_of(_tables, [](const auto &table) {
            return table->current != nullptr || !table->dirty.empty();
          });
      if (!waiting) {
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  _sender->call([this] {
    if (_sendPoller != 0) {
      _sender->removePoller(_sendPoller);
      _sendPoller = 0;
    }
    if (_ticker) {
      _ticker->close();
      _ticker.reset();
    }
    _link->close();
  });
  if (_handoff) {
    uint64_t rows = 0; // of the buffers that wait, and of those still filled
    for (Buffer *buffer = _handoff->front(); buffer != nullptr; buffer = _handoff->front()) {
      rows += buffer->rows;
      _handoff->pop();
    }
    for (const auto &table : _tables) {
      rows += (table->current != nullptr ? table->current->rows : 0) + table->dirty.size();
    }
    if (rows != 0) {
      NN_LOG_WARNING(logger(), "{}: stopped with {} rows not sent: {}", label(), rows,
                     _phase == Phase::Ready ? "q was too slow to read them" : "no connection");
      _dropped.fetch_add(rows, std::memory_order_relaxed);
    }
  }
  _subscriber.reset();
}

// The node's thread

uint32_t KdbPublisherNode::room() {
  uint64_t least = std::numeric_limits<uint32_t>::max();
  for (const auto &table : _tables) {
    if (table->latest) {
      continue; // its copies take any number of messages
    }
    uint64_t rows = table->current != nullptr ? _bufferRows - table->current->rows : 0;
    uint32_t at = table->next;
    for (uint32_t i = 0; i < _copies; ++i) { // the free buffers after it, in their order
      if (!table->buffers[at]->free.load(std::memory_order_acquire)) {
        break;
      }
      rows += _bufferRows;
      at = at + 1 == _copies ? 0 : at + 1;
    }
    least = std::min(least, rows);
  }
  return uint32_t(least); // with tables of mode latest only: all that the ring has
}

bool KdbPublisherNode::pollRing() {
  uint32_t batch = room();
  if (batch == 0) {
    // Until the thread that sends gives a buffer back, which it then wakes this one for (release())
    _starved.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    batch = room();
    if (batch == 0) {
      if (!_stalled) {
        _stalled = true;
        _stalls.fetch_add(1, std::memory_order_relaxed);
      }
      return flush(false);
    }
    _starved.store(false, std::memory_order_relaxed);
  }
  _stalled = false;
  const bool took = _subscriber.poll(batch) != 0;
  return flush(false) || took;
}

KdbPublisherNode::Buffer &KdbPublisherNode::open(Table &table) {
  Buffer &buffer = *table.buffers[table.next]; // free: room() counted it, or writeLatest() checked it
  buffer.free.store(false, std::memory_order_relaxed);
  table.current = &buffer;
  table.next = table.next + 1 == _copies ? 0 : table.next + 1;
  buffer.rows = 0;
  for (size_t k = 0; k < table.sends.size(); ++k) {
    buffer.columns[k].size = VectorHead;
  }
  if (_flushInterval.count() != 0) {
    buffer.first = std::chrono::steady_clock::now();
  }
  return buffer;
}

void KdbPublisherNode::onMessage(void *context, SymbolId symbol, const void *msg) {
  Table &table = *static_cast<Table *>(context);
  KdbPublisherNode &self = *table.node;
  Buffer *buffer = table.current != nullptr ? table.current : &self.open(table);
  self.writeRow(table, *buffer, symbol, msg);
  if (buffer->rows == self._bufferRows) {
    self.close(table);
    if (self._sender != self._io) {
      self._sender->wake();
    }
  }
}

void KdbPublisherNode::onLatest(void *context, SymbolId symbol, const void *msg) {
  Table &table = *static_cast<Table *>(context);
  KdbPublisherNode &self = *table.node;
  if (symbol == UndefinedSymbol) {
    self._dropped.fetch_add(1, std::memory_order_relaxed);
    self.warnOnce(self._lastWarning,
                  "table " + table.name + " (latest): a message " + table.message + " without a symbol has no row");
    return;
  }
  if (table.copies.size() <= symbol) {
    table.copies.resize(size_t(symbol) + 1);
    table.isDirty.resize(size_t(symbol) + 1, 0);
  }
  const size_t size = table.info->dims == 0 ? table.info->size : extentOf(*table.info, msg);
  std::vector<uint64_t> &copy = table.copies[symbol];
  copy.resize((size + 7) / 8);
  std::memcpy(copy.data(), msg, size);
  if (table.isDirty[symbol] == 0) {
    table.isDirty[symbol] = 1;
    if (table.dirty.empty() && self._flushInterval.count() != 0) {
      table.firstDirty = std::chrono::steady_clock::now();
    }
    table.dirty.push_back(symbol);
  }
}

bool KdbPublisherNode::writeLatest(Table &table) {
  size_t at = 0; // in dirty
  while (at < table.dirty.size()) {
    if (!table.buffers[table.next]->free.load(std::memory_order_acquire)) {
      // Until the thread that sends gives it back, which it then wakes this one for (release())
      _starved.store(true, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_seq_cst);
      if (!table.buffers[table.next]->free.load(std::memory_order_acquire)) {
        break;
      }
      _starved.store(false, std::memory_order_relaxed);
    }
    Buffer &buffer = open(table);
    for (const size_t end = std::min(table.dirty.size(), at + _bufferRows); at < end; ++at) {
      const uint32_t symbol = table.dirty[at];
      writeRow(table, buffer, symbol, table.copies[symbol].data());
      table.isDirty[symbol] = 0;
    }
    close(table);
  }
  table.dirty.erase(table.dirty.begin(), table.dirty.begin() + ptrdiff_t(at));
  return at != 0;
}

void KdbPublisherNode::writeRow(Table &table, Buffer &buffer, SymbolId symbol, const void *msg) {
  const uint32_t row = buffer.rows;
  const auto *bytes = static_cast<const std::byte *>(msg);
  uint64_t size = 0; // of the message with its arrays, once a value needs it
  for (size_t k = 0; k < table.sends.size(); ++k) {
    const Table::Send &send = table.sends[k];
    Vector &column = buffer.columns[k];
    if (send.fast != Fast::None) {
      buffer.outside += putFast(column, row, send.fast, send.size, bytes + send.offset) ? 1 : 0;
      continue;
    }
    if (send.source == 0) { // the symbol's name, with its NUL
      const std::string_view name = symbolName(symbol);
      if (send.strings) {
        appendChars(column, name.substr(0, name.size() - 1));
      } else {
        std::memcpy(extend(column, name.size()), name.data(), name.size());
      }
      continue;
    }
    if (size == 0) {
      size = table.info->dims == 0 ? table.info->size : extentOf(*table.info, msg);
    }
    const Cell cell = table.schema->cell(send.source - 1, msg, size);
    if (send.width != 0) {
      buffer.outside += putItem(column.bytes.data() + VectorHead + size_t(row) * send.width, send.type, cell) ? 1 : 0;
      continue;
    }
    std::string_view text; // of a symbol, with its NUL
    if (cell.kind == Kind::Symbol) {
      text = symbolOf(*cell.names, cell.symbol);
    } else if (cell.kind == Kind::Text) {
      text = cell.text;
    }
    if (send.strings) {
      appendChars(column, cell.kind == Kind::Symbol ? text.substr(0, text.size() - 1) : text);
    } else if (cell.kind == Kind::Symbol) {
      std::memcpy(extend(column, text.size()), text.data(), text.size());
    } else {
      appendSymbol(column, text.substr(0, std::min(text.size(), text.find('\0')))); // q's symbols end at a NUL
    }
  }
  buffer.rows = row + 1;
}

std::string_view KdbPublisherNode::symbolName(SymbolId symbol) {
  static constexpr char Empty[] = "";
  if (symbol == UndefinedSymbol) {
    return {Empty, 1};
  }
  Names &names = *_names;
  if (symbol < names.at.size() && names.at[symbol] != 0) {
    const uint64_t at = names.at[symbol];
    return {names.bytes.data() + (at >> 20), size_t(at & 0xFFFFF)};
  }
  if (_store == nullptr) { // its ID
    char digits[24];
    const char *end = std::to_chars(digits, digits + sizeof(digits), symbol).ptr;
    const std::string_view text(digits, size_t(end - digits));
    names.bytes.resize(0); // only the last one
    names.bytes.append(text);
    names.bytes.push_back('\0');
    return names.bytes;
  }
  if (symbol >= _store->size()) {
    return {Empty, 1};
  }
  const char *text = static_cast<const char *>(_store->slot(symbol)) + _symbolNameOffset;
  const size_t length = size_t(std::find(text, text + _symbolNameSize, '\0') - text);
  if (names.at.size() <= symbol) {
    names.at.resize(std::max<size_t>(symbol + 1, names.at.size() * 2), 0);
  }
  const size_t offset = names.bytes.size();
  names.bytes.append(text, length);
  names.bytes.push_back('\0');
  names.at[symbol] = uint64_t(offset) << 20 | (length + 1);
  return {names.bytes.data() + offset, length + 1};
}

std::string_view KdbPublisherNode::symbolOf(const SymbolStore &store, SymbolId symbol) {
  Names *names = nullptr;
  for (const auto &each : _others) {
    if (each->store == &store) {
      names = each.get();
      break;
    }
  }
  if (names == nullptr) {
    names = _others.emplace_back(std::make_unique<Names>()).get();
    names->store = &store;
  }
  if (symbol < names->at.size() && names->at[symbol] != 0) {
    const uint64_t at = names->at[symbol];
    return {names->bytes.data() + (at >> 20), size_t(at & 0xFFFFF)};
  }
  const std::string text = symbolText(store, symbol); // an ID below the store's size (RecordSchema::cell())
  const size_t length = std::min(text.size(), text.find('\0'));
  if (names->at.size() <= symbol) {
    names->at.resize(std::max<size_t>(symbol + 1, names->at.size() * 2), 0);
  }
  const size_t offset = names->bytes.size();
  names->bytes.append(text.data(), length);
  names->bytes.push_back('\0');
  names->at[symbol] = uint64_t(offset) << 20 | (length + 1);
  return {names->bytes.data() + offset, length + 1};
}

bool KdbPublisherNode::flush(bool force) {
  if (!force && _flushInterval.count() == 0 && !_handoff->empty()) {
    // q still reads the buffers before: the rows wait for more until it took them, then release() wakes this thread
    _starved.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!_handoff->empty()) {
      return false;
    }
    _starved.store(false, std::memory_order_relaxed);
  }
  bool closed = false;
  std::chrono::steady_clock::time_point now{};
  for (const auto &table : _tables) {
    const Buffer *buffer = table->current;
    const bool waits = table->latest ? !table->dirty.empty() : buffer != nullptr && buffer->rows != 0;
    if (!waits) {
      continue;
    }
    if (!force && _flushInterval.count() != 0) {
      if (now == std::chrono::steady_clock::time_point{}) {
        now = std::chrono::steady_clock::now();
      }
      if (now - (table->latest ? table->firstDirty : buffer->first) < _flushInterval) {
        continue;
      }
    }
    if (table->latest) {
      closed = writeLatest(*table) || closed;
    } else {
      close(*table);
      closed = true;
    }
  }
  if (closed && _sender != _io) {
    _sender->wake();
  }
  return closed;
}

void KdbPublisherNode::close(Table &table) {
  Buffer &buffer = *table.current;
  table.current = nullptr;
  buffer.parts.clear();
  buffer.parts.push_back({buffer.head.data(), buffer.head.size()});
  uint64_t bytes = buffer.head.size();
  for (size_t k = 0; k < table.sends.size(); ++k) {
    Vector &column = buffer.columns[k];
    store(column.bytes.data() + 2, uint32_t(buffer.rows));
    const size_t used =
        table.sends[k].width != 0 ? VectorHead + size_t(buffer.rows) * table.sends[k].width : column.size;
    buffer.parts.push_back({column.bytes.data(), used});
    bytes += used;
  }
  if (buffer.outside != 0) {
    _outOfRange.fetch_add(buffer.outside, std::memory_order_relaxed);
    warnOnce(_lastWarning, "table " + table.name + ": values out of the range of their columns, sent as nulls");
    buffer.outside = 0;
  }
  if (bytes > MaxMessage) {
    _dropped.fetch_add(buffer.rows, std::memory_order_relaxed);
    warnOnce(_lastWarning, "table " + table.name + ": " + std::to_string(buffer.rows) +
                               " rows dropped: more than the 2 GiB of a message of q, a smaller buffer size");
    buffer.free.store(true, std::memory_order_release);
    return;
  }
  store(buffer.head.data() + 4, uint32_t(bytes));
  if (_compress && bytes > CompressAbove) {
    buffer.plain.clear();
    for (const netio::iovec &part : buffer.parts) {
      buffer.plain.append(static_cast<const char *>(part.iov_base), part.iov_len);
    }
    if (kdb::compress({reinterpret_cast<const std::byte *>(buffer.plain.data()), buffer.plain.size()}, buffer.packed)) {
      buffer.parts.assign(1, {buffer.packed.data(), buffer.packed.size()});
      bytes = buffer.packed.size();
    }
  }
  buffer.bytes = bytes;
  _handoff->push(&buffer);
}

// The thread that sends

void KdbPublisherNode::release(Buffer &buffer) {
  buffer.free.store(true, std::memory_order_release);
  std::atomic_thread_fence(std::memory_order_seq_cst); // pairs with the one of pollRing()
  if (_starved.load(std::memory_order_relaxed)) {
    _starved.store(false, std::memory_order_relaxed);
    _io->wake();
  }
}

bool KdbPublisherNode::send() {
  bool did = drive();
  if (_phase != Phase::Ready) {
    return did;
  }
  for (Buffer *buffer = _handoff->front(); buffer != nullptr; buffer = _handoff->front()) {
    const uint64_t sent = _link->sendParts(buffer->parts, _done, buffer->bytes);
    _done += sent;
    did = did || sent != 0;
    if (_link->state() == kdb::Link::State::Failed) {
      lose(_link->error());
      return true;
    }
    if (_done < buffer->bytes) {
      return did; // the next buffers wait for q to read
    }
    _written.fetch_add(buffer->rows, std::memory_order_relaxed);
    _messages.fetch_add(1, std::memory_order_relaxed);
    _done = 0;
    _handoff->pop();
    release(*buffer);
  }
  return did;
}

bool KdbPublisherNode::drive() {
  bool did = false;
  for (;;) {
    switch (_phase) {
    case Phase::Disconnected:
      if (std::chrono::steady_clock::now() < _retryAt) {
        return did;
      }
      _link->connect(_timeout);
      _phase = Phase::Connecting;
      did = true;
      break;
    case Phase::Connecting:
      did = _link->step() || did;
      if (_link->state() == kdb::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      if (_link->state() != kdb::Link::State::Ready) {
        return did;
      }
      // Its tables may have changed while it was gone: a meta of each, answered in order
      for (const auto &table : _tables) {
        _link->output() += checkQuery(table->name, table->upsert);
      }
      _checked = 0;
      _deadline = std::chrono::steady_clock::now() + _timeout;
      _phase = Phase::Checking;
      did = true;
      break;
    case Phase::Checking: {
      did = _link->step() || did;
      try {
        for (std::span<const std::byte> got = _link->nextMessage(); !got.empty() && _checked < _tables.size();
             got = _link->nextMessage()) {
          if (kdb::readHeader(got).type != kdb::MessageType::Response) {
            continue;
          }
          const Table &table = *_tables[_checked];
          const kdb::Object answer = kdb::readMessage(got);
          if (answer.type() == Type::Error) {
            throw std::runtime_error("table " + table.name + ": '" + std::string(answer.text()));
          }
          std::string now;
          if (table.upsert) {
            const auto [keys, meta] = keysAndMeta(answer);
            now = checkText(&keys, metaColumns(meta));
          } else {
            now = checkText(nullptr, metaColumns(answer));
          }
          if (now != table.meta) {
            throw std::runtime_error("table " + table.name + " has other columns than at the start (" + now + ", not " +
                                     table.meta + "): nothing is sent to it until it has them again");
          }
          ++_checked;
        }
      } catch (const std::exception &e) {
        lose(e.what());
        return true;
      }
      if (_link->state() == kdb::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      if (_checked < _tables.size()) {
        if (std::chrono::steady_clock::now() >= _deadline) {
          lose("no answer to meta in time");
          return true;
        }
        return did;
      }
      _lastError.clear(); // the next loss is logged
      _phase = Phase::Ready;
      tick(false);
      return true;
    }
    case Phase::Ready:
      did = _link->step() || did;
      while (!_link->nextMessage().empty()) {
        // q answers no async message: what it sends is for no one
      }
      if (_link->state() == kdb::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      return did;
    }
  }
}

void KdbPublisherNode::lose(const std::string &why) {
  warnOnce(_lastError, "kdb+ " + _link->where() + ": " + why + "; again in " + util::formatDuration(_reconnect));
  _disconnections.fetch_add(1, std::memory_order_relaxed);
  _done = 0; // the buffer that didn't go whole goes again from its start
  _link->close();
  _phase = Phase::Disconnected;
  _retryAt = std::chrono::steady_clock::now() + _reconnect;
  tick(true);
}

void KdbPublisherNode::tick(bool on) {
  if (_ticker) {
    constexpr uint64_t Ms = std::chrono::duration_cast<std::chrono::milliseconds>(Tick).count();
    if (on) {
      _ticker->start(Ms, Ms);
    } else {
      _ticker->stop();
    }
  }
}

void KdbPublisherNode::warnOnce(std::string &last, const std::string &why) {
  if (why != last) { // once until another
    NN_LOG_WARNING(logger(), "{}: {}", label(), why);
    last = why;
  }
}

} // namespace native::engine
