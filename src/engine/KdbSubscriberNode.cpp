// KdbSubscriber: the rows of the tables of a q process as messages, read where they are in what q sends

#include "native/engine/KdbNodes.hpp"

#include "KdbIpc.hpp"
#include "KdbLink.hpp"
#include "NetIo.hpp"
#include "NodeParams.hpp"
#include "native/Timer.hpp"
#include "native/engine/Config.hpp"
#include "native/engine/Dispatcher.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/RecordText.hpp"
#include "native/engine/Symbol.hpp"
#include "native/engine/Table.hpp"
#include "native/log.hpp"
#include "native/util/Cpu.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace native::engine {

namespace {

using kdb::Type;

const std::initializer_list<std::string_view> Keys = {"address",       "user",          "password",  "tables",
                                                      "function",      "symbols",       "reconnect", "timeout",
                                                      "receiveBuffer", "unknownSymbols"};
/// The connection is retried, and the answers waited for, in steps of this
constexpr auto Tick = std::chrono::milliseconds(100);
/// The largest message that q sends with the capability of the login (3): 2 GiB
constexpr size_t MaxMessage = size_t(std::numeric_limits<int32_t>::max());
/// Rows decoded at once into records, then published
constexpr uint32_t ChunkRows = 1024;
/// A column of q that fills no field, or the names of the symbols
constexpr int32_t NoField = -1;
constexpr int32_t SymbolColumn = -2;
/// q's times start at 2000-01-01, the engine's at 1970-01-01
constexpr int64_t EpochNanos = 946'684'800'000'000'000;
constexpr int64_t EpochDays = 10'957;
constexpr int64_t DayNanos = 86'400'000'000'000;
constexpr int64_t MinuteNanos = 60'000'000'000;
constexpr int64_t SecondNanos = 1'000'000'000;
constexpr int64_t MilliNanos = 1'000'000;
/// The days from 1970 whose nanoseconds an int64_t holds
constexpr int64_t MaxDays = std::numeric_limits<int64_t>::max() / DayNanos;

template <class T> NN_ALWAYS_INLINE T load(const std::byte *p) {
  T value;
  std::memcpy(&value, p, sizeof(value));
  return value;
}

template <class T> NN_ALWAYS_INLINE void store(std::byte *p, T value) { std::memcpy(p, &value, sizeof(value)); }

/// Why a value of q doesn't go into its field
enum class Misfit : uint8_t { None, Range, Long, Unknown, Full };

const char *describe(Misfit misfit) {
  switch (misfit) {
  case Misfit::Range:
    return "a value out of the range of the field";
  case Misfit::Long:
    return "a text longer than the field";
  case Misfit::Unknown:
    return "a symbol that its table doesn't have";
  case Misfit::Full:
    return "the symbol table is full";
  case Misfit::None:
    break;
  }
  return "";
}

/// Symbols by their names, in a table of the engine: the message's (added, or found with unknownSymbols ignore and
/// fail), or those of a SymbolIdOf (found)
struct Names {
  const SymbolStore *store = nullptr; // a SymbolIdOf's: found by findSymbolText()
  SymbolStore *addTo = nullptr;       // or the message's: found by a record with the name
  bool add = true;                    // addTo: added when it isn't there
  // addTo: the field name of the store's records, and a record to look up
  const Field *name = nullptr;
  uint32_t nameOffset = 0;
  std::vector<uint64_t> key;
  // The last name looked up and its ID: the symbols of a column repeat. One not found isn't taken from here: it may be
  // added later.
  std::string last;
  SymbolId lastId = UndefinedSymbol;

  /// The ID of a symbol, UndefinedSymbol with why when there is none
  SymbolId lookup(std::string_view text, Misfit &why) {
    if (lastId != UndefinedSymbol && text == last) {
      return lastId;
    }
    SymbolId id = UndefinedSymbol;
    if (addTo != nullptr) {
      const RecordInfo &info = addTo->info();
      auto *record = reinterpret_cast<std::byte *>(key.data());
      if (text.size() > name->size) {
        why = Misfit::Long;
      } else {
        std::memset(record, 0, info.size);
        std::memcpy(record + nameOffset, text.data(), text.size());
        if (add) {
          id = addTo->intern(record, info.size, info.symbolHash(record), info.symbolEqual);
          why = id == UndefinedSymbol ? Misfit::Full : Misfit::None;
        } else {
          id = addTo->find(record, info.symbolHash(record), info.symbolEqual);
          why = id == UndefinedSymbol ? Misfit::Unknown : Misfit::None;
        }
      }
    } else {
      id = findSymbolText(*store, text);
      why = id == UndefinedSymbol ? Misfit::Unknown : Misfit::None;
    }
    last.assign(text);
    lastId = id;
    return id;
  }
};

/// What a column of q fills: a field, or the ID of the message's symbol after the record
struct Target {
  uint32_t offset = 0;    // in the record
  uint32_t size = 0;      // of the field: the room of a String
  Names *names = nullptr; // the symbol, or a SymbolIdOf
  std::string what;       // for the errors: "the column px (field price, int32_t)"
};

/// Why a row isn't published, by the first value of the row that didn't fit
enum Bad : uint8_t { Good = 0, Dropped = 1, UnknownSymbol = 2 };

/// The records of a chunk of rows being decoded, column by column
struct Chunk {
  std::byte *records = nullptr; // count records, stride bytes apart
  uint32_t stride = 0;
  uint32_t count = 0;
  bool unknownApart = false;      // unknownSymbols ignore or fail: a symbol not in its table isn't a drop
  uint8_t *bad = nullptr;         // per row: Bad
  const Target *failed = nullptr; // the column of the first value that dropped a row
  Misfit misfit = Misfit::None;
  std::string unknown; // the first symbol of an UnknownSymbol row, for unknownSymbols fail: "type name"

  NN_ALWAYS_INLINE std::byte *at(uint32_t row, uint32_t offset) const {
    return records + size_t(row) * stride + offset;
  }
  NN_NOINLINE NN_COLD void fail(uint32_t row, const Target &target, Misfit why) {
    if (bad[row] != Good) {
      return;
    }
    bad[row] = Dropped;
    if (failed == nullptr) {
      failed = &target;
      misfit = why;
    }
  }
  /// A symbol's name that its table doesn't have, or can't take
  NN_NOINLINE NN_COLD void failSymbol(uint32_t row, const Target &target, Misfit why, std::string_view text) {
    if (why != Misfit::Unknown || !unknownApart) {
      fail(row, target, why);
      return;
    }
    if (bad[row] != Good) {
      return;
    }
    bad[row] = UnknownSymbol;
    if (unknown.empty()) {
      const Names &names = *target.names;
      unknown =
          std::string((names.addTo != nullptr ? names.addTo : names.store)->info().type) + " " + std::string(text);
    }
  }
};

/// Decodes the next chunk.count items of a column of q, from at, into the target of each record of the chunk: returns
/// where the items after them start
using Decode = const std::byte *(*)(const Target &target, const std::byte *at, Chunk &chunk);

// Integers: b and x (uint8_t, no null), h, i, j (their lowest value is null)
template <class Q> NN_ALWAYS_INLINE bool isNull(Q value) {
  if constexpr (std::is_same_v<Q, uint8_t>) {
    return false;
  } else {
    return value == std::numeric_limits<Q>::min();
  }
}

template <class Q, class F> NN_ALWAYS_INLINE bool fits(Q value) {
  if constexpr (std::is_same_v<F, bool>) {
    return value == 0 || value == 1;
  } else if constexpr (std::is_floating_point_v<F>) {
    return true;
  } else {
    return std::in_range<F>(value);
  }
}

template <class Q, class F> const std::byte *integers(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row, at += sizeof(Q)) {
    const auto value = load<Q>(at);
    if (isNull(value)) {
      continue;
    }
    if (!fits<Q, F>(value)) [[unlikely]] {
      chunk.fail(row, target, Misfit::Range);
      continue;
    }
    store(chunk.at(row, target.offset), F(value));
  }
  return at;
}

// e and f: NaN is null
template <class Q, class F> const std::byte *floats(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row, at += sizeof(Q)) {
    const auto value = load<Q>(at);
    if (!std::isnan(value)) {
      store(chunk.at(row, target.offset), F(value));
    }
  }
  return at;
}

// p: nanoseconds since 2000
const std::byte *timestamps(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row, at += 8) {
    const auto value = load<int64_t>(at);
    if (value == std::numeric_limits<int64_t>::min()) {
      continue;
    }
    if (value > std::numeric_limits<int64_t>::max() - EpochNanos) [[unlikely]] { // 0Wp
      chunk.fail(row, target, Misfit::Range);
      continue;
    }
    store(chunk.at(row, target.offset), value + EpochNanos);
  }
  return at;
}

// d: days since 2000
const std::byte *dates(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row, at += 4) {
    const auto value = load<int32_t>(at);
    if (value == std::numeric_limits<int32_t>::min()) {
      continue;
    }
    const int64_t days = int64_t(value) + EpochDays;
    if (days > MaxDays || days < -MaxDays) [[unlikely]] {
      chunk.fail(row, target, Misfit::Range);
      continue;
    }
    store(chunk.at(row, target.offset), days * DayNanos);
  }
  return at;
}

// z: days since 2000, a double. The epoch is added to the rounded nanoseconds as an integer: a double near it has
// steps of 128 ns.
const std::byte *datetimes(const Target &target, const std::byte *at, Chunk &chunk) {
  constexpr double Low = -9.2e18;                      // above -2^63
  constexpr double High = 9.2e18 - double(EpochNanos); // the epoch added stays below 2^63
  for (uint32_t row = 0; row < chunk.count; ++row, at += 8) {
    const auto value = load<double>(at);
    if (std::isnan(value)) {
      continue;
    }
    const double since = std::round(value * double(DayNanos));
    if (!(since > Low && since < High)) [[unlikely]] {
      chunk.fail(row, target, Misfit::Range);
      continue;
    }
    store(chunk.at(row, target.offset), int64_t(since) + EpochNanos);
  }
  return at;
}

// n, t, u, v: a count of Unit nanoseconds
template <class Q, int64_t Unit> const std::byte *durations(const Target &target, const std::byte *at, Chunk &chunk) {
  constexpr int64_t Limit = std::numeric_limits<int64_t>::max() / Unit;
  for (uint32_t row = 0; row < chunk.count; ++row, at += sizeof(Q)) {
    const auto value = load<Q>(at);
    if (value == std::numeric_limits<Q>::min()) {
      continue;
    }
    if constexpr (Unit > 1) {
      if (value > Limit || value < -Limit) [[unlikely]] {
        chunk.fail(row, target, Misfit::Range);
        continue;
      }
    }
    store(chunk.at(row, target.offset), int64_t(value) * Unit);
  }
  return at;
}

/// A text into a String field, padded with NULs; an empty one leaves the default
NN_ALWAYS_INLINE void putText(const Target &target, Chunk &chunk, uint32_t row, const void *text, size_t size) {
  if (size == 0) {
    return;
  }
  if (size > target.size) [[unlikely]] {
    chunk.fail(row, target, Misfit::Long);
    return;
  }
  std::byte *to = chunk.at(row, target.offset);
  std::memcpy(to, text, size);
  std::memset(to + size, 0, target.size - size);
}

// s into a String: each symbol ends with a NUL
const std::byte *symbolTexts(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row) {
    const size_t size = std::strlen(reinterpret_cast<const char *>(at));
    putText(target, chunk, row, at, size);
    at += size + 1;
  }
  return at;
}

// C, a general list of char vectors (or char atoms), into a String: bind() checked the items
const std::byte *strings(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row) {
    if (Type(int8_t(at[0])) == Type::Char) {
      const auto size = load<uint32_t>(at + 2);
      putText(target, chunk, row, at + 6, size);
      at += 6 + size_t(size);
    } else { // a char atom
      putText(target, chunk, row, at + 1, at[1] == std::byte{' '} ? 0 : 1);
      at += 2;
    }
  }
  return at;
}

// c, a char per row, into a String: ' ' is null
const std::byte *chars(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row, ++at) {
    putText(target, chunk, row, at, *at == std::byte{' '} ? 0 : 1);
  }
  return at;
}

// s into a SymbolIdOf, or the message's symbol: the empty symbol is UndefinedSymbol
const std::byte *symbolIds(const Target &target, const std::byte *at, Chunk &chunk) {
  for (uint32_t row = 0; row < chunk.count; ++row) {
    const std::string_view text(reinterpret_cast<const char *>(at));
    at += text.size() + 1;
    SymbolId id = UndefinedSymbol;
    if (!text.empty()) {
      Misfit why = Misfit::None;
      id = target.names->lookup(text, why);
      if (id == UndefinedSymbol) [[unlikely]] {
        chunk.failSymbol(row, target, why, text);
        continue;
      }
    }
    store(chunk.at(row, target.offset), id);
  }
  return at;
}

template <class F> Decode integersInto(Type type) {
  switch (type) {
  case Type::Boolean:
  case Type::Byte:
    return &integers<uint8_t, F>;
  case Type::Short:
    return &integers<int16_t, F>;
  case Type::Int:
    return &integers<int32_t, F>;
  case Type::Long:
    return &integers<int64_t, F>;
  default:
    return nullptr;
  }
}

template <class F> Decode numbersInto(Type type) {
  switch (type) {
  case Type::Real:
    return &floats<float, F>;
  case Type::Float:
    return &floats<double, F>;
  default:
    return integersInto<F>(type);
  }
}

/// The function that decodes a column of q of a type into a field, nullptr if the field can't take its values. A
/// general list is a list of strings.
Decode decoderOf(Type type, const Field &field) {
  switch (field.type) {
  case FieldType::Bool:
    return integersInto<bool>(type);
  case FieldType::Int:
    switch (field.size) {
    case 1:
      return integersInto<int8_t>(type);
    case 2:
      return integersInto<int16_t>(type);
    case 4:
      return integersInto<int32_t>(type);
    case 8:
      return integersInto<int64_t>(type);
    default:
      return nullptr;
    }
  case FieldType::UInt:
    switch (field.size) {
    case 1:
      return integersInto<uint8_t>(type);
    case 2:
      return integersInto<uint16_t>(type);
    case 4:
      return integersInto<uint32_t>(type);
    case 8:
      return integersInto<uint64_t>(type);
    default:
      return nullptr;
    }
  case FieldType::Float:
    return field.size == 4 ? numbersInto<float>(type) : field.size == 8 ? numbersInto<double>(type) : nullptr;
  case FieldType::Timestamp:
    return type == Type::Timestamp  ? &timestamps
           : type == Type::Date     ? &dates
           : type == Type::Datetime ? &datetimes
                                    : nullptr;
  case FieldType::Duration:
    switch (type) {
    case Type::Timespan:
      return &durations<int64_t, 1>;
    case Type::Time:
      return &durations<int32_t, MilliNanos>;
    case Type::Second:
      return &durations<int32_t, SecondNanos>;
    case Type::Minute:
      return &durations<int32_t, MinuteNanos>;
    default:
      return nullptr;
    }
  case FieldType::String:
    return type == Type::Symbol ? &symbolTexts : type == Type::List ? &strings : type == Type::Char ? &chars : nullptr;
  case FieldType::SymbolIdOf:
    return type == Type::Symbol ? &symbolIds : nullptr;
  default:
    return nullptr;
  }
}

/// "float (f)": the type of a column of q, a general list as strings
std::string typeOf(const kdb::Object &column) {
  return kdb::describeType(column.type() == Type::List ? 'C' : kdb::codeOf(column.type()));
}

/// Whether the items of a general list are char vectors or chars. The message was checked: a byte loop.
bool allStrings(const kdb::Object &column) {
  const std::byte *at = column.data();
  for (uint32_t i = 0; i < column.size(); ++i) {
    if (int8_t(*at) == int8_t(Type::Char)) {
      at += 6 + load<uint32_t>(at + 2); // type, attribute, count
    } else if (int8_t(*at) == -int8_t(Type::Char)) {
      at += 2;
    } else {
      return false;
    }
  }
  return true;
}

/// A column of a table of q in a message: its name, and its vector
struct View {
  std::string_view name;
  kdb::Object column;
};

/// The rows of a table, a keyed table, or a list of columns
uint32_t rowsOf(const kdb::Object &rows) {
  switch (rows.type()) {
  case Type::Table:
    return rows.size();
  case Type::Dict:
  case Type::SortedDict:
    return rows.keys().type() == Type::Table ? rows.keys().size() : 0;
  case Type::List:
    return rows.size() == 0 ? 0 : rows.objects().begin()->size();
  default:
    return 0;
  }
}

/// The rows of an answer: (`table; rows), or the rows alone
kdb::Object answerRows(const kdb::Object &answer) {
  if (answer.type() == Type::List && answer.size() == 2) {
    const kdb::Object::Objects items = answer.objects();
    auto item = items.begin();
    if (item->type() == Type::Symbol && item->isAtom()) {
      ++item;
      return *item;
    }
  }
  return answer;
}

/// The columns of a table, or of a keyed table (those of its keys, then of its values), into views: false if rows is
/// neither
bool tableViews(const kdb::Object &rows, std::vector<View> &views) {
  const auto add = [&](const kdb::Object &table) {
    const kdb::Object::Symbols names = table.keys().symbols();
    const kdb::Object::Objects columns = table.values().objects();
    auto column = columns.begin();
    for (const std::string_view name : names) {
      views.push_back({name, *column});
      ++column;
    }
  };
  if (rows.type() == Type::Table) {
    add(rows);
    return true;
  }
  if ((rows.type() == Type::Dict || rows.type() == Type::SortedDict) && rows.keys().type() == Type::Table &&
      rows.values().type() == Type::Table) {
    add(rows.keys());
    add(rows.values());
    return true;
  }
  return false;
}

} // namespace

/// A table of q, and the message it gives
struct KdbSubscriberNode::Source {
  std::string table, message, symbolColumn, location;
  std::vector<std::string> syms; // the symbols to subscribe to: all if empty
  const MsgInfo *info = nullptr;
  Publisher publisher;
  std::vector<detail::RecordColumn> columns; // named as q's columns: the config renames them
  std::vector<std::string> fields;           // the field of each column
  std::vector<std::string> named;            // the columns that the config names: q's table must have them
  std::vector<Target> targets;               // of each column, then of the symbol
  std::vector<std::unique_ptr<Names>> names; // of the targets: the symbol, the SymbolIdOf
  std::vector<uint64_t> defaults;            // a record with the defaults of the fields, aligned
  // q's columns of the last table, in their order, and what each fills: an index of columns, SymbolColumn or NoField
  std::vector<std::string> qColumns;
  std::vector<int32_t> map;
  bool live = false; // its answer came, with columns that the record takes

  /// The columns of a table of q: what each fills. Throws std::invalid_argument for a column that the config names
  /// and the table doesn't have.
  void setColumns(const std::vector<View> &views) {
    qColumns.clear();
    map.assign(views.size(), NoField);
    for (size_t i = 0; i < views.size(); ++i) {
      qColumns.emplace_back(views[i].name);
      if (views[i].name == symbolColumn) {
        map[i] = SymbolColumn;
        continue;
      }
      for (size_t k = 0; k < columns.size(); ++k) {
        if (columns[k].name == views[i].name) {
          map[i] = int32_t(k);
          break;
        }
      }
    }
    // A field of a symbol's parent without a column of its name, e.g. h.name: the column of its short name
    for (size_t k = 0; k < columns.size(); ++k) {
      if (columns[k].alias.empty() || std::ranges::find(map, int32_t(k)) != map.end()) {
        continue;
      }
      for (size_t i = 0; i < views.size(); ++i) {
        if (map[i] == NoField && views[i].name == columns[k].alias) {
          map[i] = int32_t(k);
          break;
        }
      }
    }
    std::string missing;
    for (const std::string &column : named) {
      if (std::ranges::find(qColumns, column) == qColumns.end()) {
        missing += (missing.empty() ? "" : ", ") + column;
      }
    }
    if (!missing.empty()) {
      qColumns.clear(); // mapped again next time
      throw std::invalid_argument("no column " + missing);
    }
  }
};

/// A column of the rows being read, and its decoder
struct KdbSubscriberNode::Column {
  Decode decode;
  const Target *target;
  const std::byte *at; // its next item
};

/// The records of a chunk of rows: those of the largest message, and the ID of its symbol after each
struct KdbSubscriberNode::Rows {
  std::vector<uint64_t> records;
  std::vector<uint8_t> bad;
  Chunk chunk;
  std::vector<View> views; // of the columns of the rows being read
};

KdbSubscriberNode::KdbSubscriberNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _rows(std::make_unique<Rows>()) {
  const ConfigValue &params = readParams(config, config.type, Keys);
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a " + config.type + " publishes from a thread of its own: give the node a thread");
  }
  const sockaddr_storage address = netio::resolveParam(params, "address");
  std::string login = kdb::readLogin(params);
  if (params.has("function")) {
    _function = params["function"].asString();
    if (!kdb::isName(_function)) {
      throw ConfigError(params["function"].location(), "function: the name of a function of q, e.g. .u.sub");
    }
  }
  const std::string symbols = params.has("symbols") ? params["symbols"].asString() : "main";
  const RecordInfo *symbolInfo = engine.registry().symbol(symbols);
  if (symbolInfo == nullptr) {
    throw ConfigError(params.has("symbols") ? params["symbols"].location() : params.location(),
                      "unknown symbol type " + symbols);
  }
  try {
    _store = &engine.symbolStoreOf(symbolInfo->id, symbolInfo->type);
  } catch (const std::logic_error &e) {
    throw ConfigError(params.has("symbols") ? params["symbols"].location() : params.location(), e.what());
  }
  const Field *symbolName = nullptr;
  uint32_t symbolNameOffset = 0;
  for (const detail::RecordColumn &column : detail::recordColumns(_store->info())) {
    if ((column.alias.empty() ? column.name : column.alias) == "name" && column.field->type == FieldType::String) {
      symbolName = column.field;
      symbolNameOffset = column.offset;
    }
  }
  if (symbolName == nullptr) {
    throw ConfigError(params.has("symbols") ? params["symbols"].location() : params.location(),
                      "symbols: the type " + std::string(_store->info().type) + " has no text field name");
  }
  _unknownSymbols = readUnknownSymbols(params);
  const ConfigValue &tables = params["tables"];
  if (tables.kind() != ConfigValue::Kind::Map || tables.size() == 0) {
    throw ConfigError(tables.isNull() ? params.location() : tables.location(),
                      "tables: a map of q's tables to {message, type, symbol, columns, syms}, e.g. "
                      "trade: {message: Trades, type: Trade}");
  }
  uint32_t stride = 0;
  for (const std::string &table : tables.keys()) {
    const ConfigValue &entry = tables[table];
    if (!kdb::isName(table)) {
      throw ConfigError(entry.location(), "tables: " + table + ": the name of a table of q, e.g. trade");
    }
    if (entry.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(entry.location(), "tables: " + table + ": {message, type, symbol, columns, syms}");
    }
    for (const std::string &key : entry.keys()) {
      if (key != "message" && key != "type" && key != "symbol" && key != "columns" && key != "syms") {
        throw ConfigError(entry[key].location(),
                          "tables: " + table + ": unknown key " + key + " (message, type, symbol, columns, syms)");
      }
    }
    auto source = std::make_unique<Source>();
    source->table = table;
    source->message = entry.at("message").asString();
    source->symbolColumn = entry.has("symbol") ? entry["symbol"].asString() : "sym";
    source->location = entry.location();
    const ConfigValue &type = entry.at("type");
    source->info = engine.registry().messageOrSymbol(type.asString());
    if (source->info == nullptr) {
      throw ConfigError(type.location(), "unknown message type " + type.asString());
    }
    if (source->info->fields == nullptr) {
      throw ConfigError(type.location(), "type " + type.asString() + " has no NN_FIELDS: no columns for it");
    }
    if (source->info->dims != 0) {
      throw ConfigError(type.location(), "type " + type.asString() + " has arrays of variable size: not from a table");
    }
    source->columns = detail::recordColumns(*source->info);
    for (const detail::RecordColumn &column : source->columns) {
      source->fields.push_back(column.name);
    }
    const ConfigValue &columns = entry["columns"];
    renameColumns(source->columns, columns, "type " + type.asString(), source->location, source->symbolColumn);
    if (entry.has("symbol")) {
      source->named.push_back(source->symbolColumn);
    }
    if (columns.kind() == ConfigValue::Kind::Map) {
      for (const std::string &field : columns.keys()) {
        source->named.push_back(columns[field].asString());
      }
    }
    if (entry.has("syms")) {
      const ConfigValue &syms = entry["syms"];
      if (syms.kind() != ConfigValue::Kind::List) {
        throw ConfigError(syms.location(), "syms: a list of the symbols to subscribe to, e.g. [AAPL, MSFT]");
      }
      for (size_t i = 0; i < syms.size(); ++i) {
        source->syms.push_back(syms[i].asString());
      }
    }
    const uint32_t recordSize = uint32_t(align8(source->info->size));
    for (size_t k = 0; k < source->columns.size(); ++k) {
      const detail::RecordColumn &column = source->columns[k];
      Target target;
      target.offset = column.offset;
      target.size = column.field->size;
      target.what = "the column " + column.name + " (field " + source->fields[k] + ", " +
                    detail::fieldTypeName(*column.field) + ")";
      if (column.field->type == FieldType::SymbolIdOf) {
        auto names = std::make_unique<Names>();
        target.names = names.get();
        source->names.push_back(std::move(names)); // its store is found at the start
      }
      source->targets.push_back(std::move(target));
    }
    auto names = std::make_unique<Names>();
    names->addTo = _store;
    names->add = _unknownSymbols == UnknownSymbols::Add;
    names->name = symbolName;
    names->nameOffset = symbolNameOffset;
    names->key.resize(align8(_store->info().size) / 8);
    Target symbol;
    symbol.offset = recordSize; // the ID after the record
    symbol.names = names.get();
    symbol.what = "the column " + source->symbolColumn + " (the names of the symbols)";
    source->targets.push_back(std::move(symbol));
    source->names.push_back(std::move(names));
    source->defaults.resize(recordSize / 8 + 1);
    setDefaults(*source->info, source->defaults.data(), 0);
    store(reinterpret_cast<std::byte *>(source->defaults.data()) + recordSize, UndefinedSymbol);
    stride = std::max(stride, recordSize + 8);
    _sources.push_back(std::move(source));
  }
  _rows->records.resize(size_t(stride) / 8 * ChunkRows);
  _rows->bad.resize(ChunkRows);
  _rows->chunk.stride = stride;
  _reconnect = readInterval(params, "reconnect", std::chrono::seconds(1));
  _timeout = std::max(std::chrono::milliseconds(1), std::chrono::duration_cast<std::chrono::milliseconds>(
                                                        readInterval(params, "timeout", std::chrono::seconds(10))));
  _io = engineThread();
  _link = std::make_unique<kdb::Link>(*_io, address, std::move(login), MaxMessage);
  if (params.has("receiveBuffer")) {
    _link->setBuffers({0, int(params["receiveBuffer"].asUnsigned(INT32_MAX))});
  }
}

KdbSubscriberNode::~KdbSubscriberNode() = default;

void KdbSubscriberNode::init() {
  for (const auto &source : _sources) {
    source->publisher = engine().registerMsg(*this, source->message, *source->info, MsgSymbols::ofOrNone(*_store), {});
    // The tables of the SymbolIdOf fields: there once the engine is configured
    size_t n = 0;
    for (size_t k = 0; k < source->columns.size(); ++k) {
      const Field &field = *source->columns[k].field;
      if (field.type != FieldType::SymbolIdOf) {
        continue;
      }
      const SymbolStore *store = engine().symbolTables().find(field.symbol());
      if (store == nullptr) {
        throw ConfigError(source->location, "the field " + source->fields[k] + " names symbols of " +
                                                std::string(field.symbol().type) + ", which have no table");
      }
      source->names[n++]->store = store;
    }
  }
}

std::string KdbSubscriberNode::subscription(const Source &source) const {
  std::string message;
  kdb::Writer writer(message);
  writer.begin(kdb::MessageType::Sync);
  writer.list(3);
  writer.symbol(_function);
  writer.symbol(source.table);
  if (source.syms.empty()) {
    writer.symbol(""); // `: all
  } else {
    writer.symbols(uint32_t(source.syms.size()));
    for (const std::string &sym : source.syms) {
      writer.symbolItem(sym);
    }
  }
  writer.end();
  return message;
}

void KdbSubscriberNode::preStartPublish() {
  // The function's answer for each table: a table that it refuses, or whose columns the record can't take, fails the
  // start. The connection is closed after: q forgets the subscriptions.
  _io->call([this] {
    _link->connectNow(_timeout);
    for (const auto &source : _sources) {
      std::string why;
      try {
        bind(*source, answerRows(_link->queryNow(subscription(*source), _timeout)), true, why);
      } catch (const std::runtime_error &e) {
        why = e.what();
      }
      if (!why.empty()) {
        _link->close();
        throw ConfigError(source->location, "table " + source->table + " of q at " + _link->where() + ": " + why);
      }
    }
    _link->close();
  });
  std::string tables;
  for (const auto &source : _sources) {
    tables += (tables.empty() ? "" : ", ") + source->table + " -> " + source->message;
  }
  NN_LOG_INFO(logger(), "kdb subscriber {}: {}; {} at {}; thread {}", name(), tables, _function, _link->where(),
              thread());
}

void KdbSubscriberNode::startPublish() {
  _retryAt = std::chrono::steady_clock::now();
  _poller = _io->addPoller([this] { return step(); });
  _ticker = _io->startTimer(Tick, [this] { step(); });
}

void KdbSubscriberNode::preStopPublish() {
  if (_ticker) {
    _io->removePoller(_poller);
    _ticker->close();
    _ticker.reset();
  }
  _link->close();
  _streaming.store(false, std::memory_order_release);
}

bool KdbSubscriberNode::bind(Source &source, const kdb::Object &rows, bool named, std::string &why) {
  std::vector<View> &views = _rows->views;
  views.clear();
  if (named) {
    if (!tableViews(rows, views)) {
      why = "rows that aren't a table: " + _function + " gives (`table; rows) or the rows, a table or a keyed table";
      return false;
    }
    bool same = views.size() == source.qColumns.size();
    for (size_t i = 0; same && i < views.size(); ++i) {
      same = views[i].name == source.qColumns[i];
    }
    if (!same) {
      try {
        source.setColumns(views);
      } catch (const std::invalid_argument &e) {
        why = e.what();
        return false;
      }
    }
  } else { // a list of the columns of the last table
    if (rows.type() != Type::List || rows.size() != source.qColumns.size()) {
      why = "a list of " + std::to_string(rows.type() == Type::List ? rows.size() : 0) + " columns, the table has " +
            std::to_string(source.qColumns.size());
      return false;
    }
    size_t i = 0;
    for (const kdb::Object &column : rows.objects()) {
      views.push_back({source.qColumns[i++], column});
    }
  }
  _columns.clear();
  uint32_t count = 0;
  for (size_t i = 0; i < views.size(); ++i) {
    const kdb::Object &column = views[i].column;
    const bool vector = !column.isAtom() && (column.type() == Type::List || kdb::widthOf(column.type()) != 0 ||
                                             column.type() == Type::Symbol);
    if (!vector) {
      why = "the column " + std::string(views[i].name) + " isn't a vector";
      return false;
    }
    if (i == 0) {
      count = column.size();
    } else if (column.size() != count) {
      why = "columns of " + std::to_string(count) + " and " + std::to_string(column.size()) + " rows";
      return false;
    }
    const int32_t k = source.map[i];
    if (k == NoField) {
      continue;
    }
    if (column.type() == Type::List && column.size() == 0) {
      continue; // a column of no type in an empty table: its type comes with its rows
    }
    const Target &target = source.targets[k == SymbolColumn ? source.columns.size() : size_t(k)];
    const Decode decode = k == SymbolColumn ? (column.type() == Type::Symbol ? &symbolIds : nullptr)
                                            : decoderOf(column.type(), *source.columns[size_t(k)].field);
    if (decode == nullptr) {
      why = "the column " + std::string(views[i].name) + " (" + typeOf(column) + ") can't fill " +
            (k == SymbolColumn ? std::string("the names of the symbols: symbol (s)")
                               : "the field " + source.fields[size_t(k)] + " (" +
                                     detail::fieldTypeName(*source.columns[size_t(k)].field) + ")");
      return false;
    }
    if (column.type() == Type::List && !allStrings(column)) {
      why = "the column " + std::string(views[i].name) + " has items that aren't strings";
      return false;
    }
    _columns.push_back({decode, &target, column.data()});
  }
  return true;
}

bool KdbSubscriberNode::publish(Source &source, const kdb::Object &rows, bool named, std::string &why) {
  if (!bind(source, rows, named, why)) {
    _dropped.fetch_add(rowsOf(rows), std::memory_order_relaxed);
    return false;
  }
  const uint32_t count = rowsOf(rows);
  Chunk &chunk = _rows->chunk;
  chunk.records = reinterpret_cast<std::byte *>(_rows->records.data());
  chunk.bad = _rows->bad.data();
  const uint32_t recordSize = uint32_t(source.defaults.size() * 8);
  const uint32_t symbolAt = recordSize - 8;
  chunk.unknownApart = _unknownSymbols != UnknownSymbols::Add;
  for (uint32_t first = 0; first < count; first += ChunkRows) {
    chunk.count = std::min(ChunkRows, count - first);
    chunk.failed = nullptr;
    for (uint32_t row = 0; row < chunk.count; ++row) {
      std::memcpy(chunk.at(row, 0), source.defaults.data(), recordSize);
    }
    std::memset(chunk.bad, 0, chunk.count);
    for (Column &column : _columns) {
      column.at = column.decode(*column.target, column.at, chunk);
    }
    uint32_t published = 0;
    for (uint32_t row = 0; row < chunk.count; ++row) {
      if (chunk.bad[row] == Good) [[likely]] {
        const std::byte *record = chunk.at(row, 0);
        source.publisher.publish(load<SymbolId>(record + symbolAt), record);
        ++published;
      }
    }
    _received.fetch_add(published, std::memory_order_relaxed);
    if (published != chunk.count) [[unlikely]] {
      misfits(source);
    }
  }
  return true;
}

NN_NOINLINE NN_COLD void KdbSubscriberNode::misfits(const Source &source) {
  Chunk &chunk = _rows->chunk;
  const auto unknown = uint64_t(std::count(chunk.bad, chunk.bad + chunk.count, uint8_t(UnknownSymbol)));
  const auto dropped = uint64_t(std::count(chunk.bad, chunk.bad + chunk.count, uint8_t(Dropped)));
  if (dropped != 0) {
    _dropped.fetch_add(dropped, std::memory_order_relaxed);
    warnOnce("rows of " + source.table + " not published: " + chunk.failed->what + ": " + describe(chunk.misfit));
  }
  if (unknown != 0) {
    _unknown.fetch_add(unknown, std::memory_order_relaxed);
    if (_unknownSymbols == UnknownSymbols::Fail) {
      engine().fail(*this, "a row of " + source.table + " names the symbol " + chunk.unknown +
                               ", which our table doesn't have (unknownSymbols: fail)");
    }
  }
}

void KdbSubscriberNode::answer(Source &source, const kdb::Object &answer) {
  _answers.fetch_add(1, std::memory_order_relaxed);
  source.live = false;
  if (answer.type() == Type::Error) {
    warnOnce("table " + source.table + ": " + _function + " failed: '" + std::string(answer.text()) +
             "; it gets nothing until a reconnect");
    return;
  }
  std::string why;
  if (!publish(source, answerRows(answer), true, why)) {
    warnOnce("table " + source.table + ": " + why + "; it gets nothing until a reconnect");
    return;
  }
  source.live = true;
}

void KdbSubscriberNode::update(const kdb::Object &message) {
  if (message.type() != Type::List || message.size() != 3) {
    _ignored.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const kdb::Object::Objects items = message.objects();
  auto item = items.begin();
  ++item;
  Source *source = nullptr;
  if (item->type() == Type::Symbol && item->isAtom()) {
    const std::string_view table = item->text();
    for (const auto &each : _sources) {
      if (each->table == table) {
        source = each.get();
        break;
      }
    }
  }
  if (source == nullptr || !source->live) {
    _ignored.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  ++item;
  const kdb::Object &rows = *item;
  std::string why;
  if (!publish(*source, rows, rows.type() != Type::List, why)) {
    warnOnce("an update of " + source->table + " not published: " + why);
  }
}

bool KdbSubscriberNode::step() {
  const auto now = std::chrono::steady_clock::now();
  switch (_phase) {
  case Phase::Disconnected:
    if (now < _retryAt) {
      return false;
    }
    _link->connect(_timeout);
    _phase = Phase::Connecting;
    return true;
  case Phase::Connecting:
  case Phase::Subscribing:
  case Phase::Streaming:
    break;
  }
  bool did = _link->step();
  if (_link->state() == kdb::Link::State::Failed) {
    lose(_link->error());
    return true;
  }
  if (_phase == Phase::Connecting) {
    if (_link->state() != kdb::Link::State::Ready) {
      return did;
    }
    for (const auto &source : _sources) {
      _link->output() += subscription(*source);
    }
    _answered = 0;
    _phase = Phase::Subscribing;
    _deadline = now + _timeout;
    did = _link->step() || did;
  }
  for (std::span<const std::byte> got = _link->nextMessage(); !got.empty(); got = _link->nextMessage()) {
    did = true;
    kdb::Object object;
    try {
      object = kdb::readMessage(got);
    } catch (const std::runtime_error &e) {
      lose(e.what());
      return true;
    }
    switch (kdb::readHeader(got).type) {
    case kdb::MessageType::Response:
      if (_phase != Phase::Subscribing) {
        _ignored.fetch_add(1, std::memory_order_relaxed);
        break;
      }
      answer(*_sources[_answered], object);
      if (++_answered == _sources.size()) {
        _phase = Phase::Streaming;
        _streaming.store(true, std::memory_order_release);
      }
      break;
    case kdb::MessageType::Sync: { // q waits for an answer
      _ignored.fetch_add(1, std::memory_order_relaxed);
      kdb::Writer writer(_link->output());
      writer.begin(kdb::MessageType::Response);
      writer.error("nodenative: a subscriber takes no sync call");
      writer.end();
      break;
    }
    case kdb::MessageType::Async:
      update(object);
      break;
    }
  }
  if (_link->state() == kdb::Link::State::Failed) {
    lose(_link->error());
    return true;
  }
  if (_phase == Phase::Subscribing && now >= _deadline) {
    lose("no answer of " + _function + " after " + std::to_string(_timeout.count()) + " ms");
    return true;
  }
  return did;
}

void KdbSubscriberNode::lose(const std::string &why) {
  warnOnce("kdb+ " + _link->where() + ": " + why + "; again in " + util::formatDuration(_reconnect));
  _disconnections.fetch_add(1, std::memory_order_relaxed);
  _link->close();
  for (const auto &source : _sources) {
    source->live = false;
  }
  _phase = Phase::Disconnected;
  _streaming.store(false, std::memory_order_release);
  _retryAt = std::chrono::steady_clock::now() + _reconnect;
}

void KdbSubscriberNode::warnOnce(const std::string &why) {
  if (why != _lastError) {
    NN_LOG_WARNING(logger(), "kdb subscriber {}: {}", name(), why);
    _lastError = why;
  }
}

} // namespace native::engine
