// DuckDbPublisher: messages into tables of DuckDB, by chunks, on the node's thread (DuckDbNodes.hpp)

#include "native/engine/DuckDbNodes.hpp"

#include "DuckDb.hpp"
#include "NodeParams.hpp"
#include "RecordSchema.hpp"
#include "native/Timer.hpp"
#include "native/engine/Config.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/Symbol.hpp"
#include "native/log.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>

namespace native::engine {

namespace {

using duck::sqlQuoted;

const std::initializer_list<std::string_view> Keys = {
    "messages", "file", "symbols", "create", "capacity", "fullDisruptorReport", "fullDisruptorInterval", "files"};

/// files: the format of a path's extension
std::string formatOf(const std::string &path) {
  const std::string extension = std::filesystem::path(path).extension().string();
  if (extension == ".parquet" || extension == ".csv" || extension == ".json") {
    return extension.substr(1);
  }
  return extension == ".ndjson" || extension == ".jsonl" ? "json" : "";
}

void replaceAll(std::string &text, std::string_view from, std::string_view to) {
  for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
    text.replace(at, from.size(), to);
  }
}

uint32_t readCapacity(const ConfigValue &params) {
  if (!params.has("capacity")) {
    return 4096;
  }
  const uint64_t slots = params["capacity"].asUnsigned(uint64_t(1) << 31);
  if (slots < 2) {
    throw ConfigError(params["capacity"].location(), "capacity: at least 2 slots");
  }
  return uint32_t(slots);
}

/// The names of the messages: the keys of the map
MessageFilter filterOf(const ConfigValue &messages) {
  if (messages.kind() != ConfigValue::Kind::Map || messages.size() == 0) {
    throw ConfigError(messages.location(), "messages: a map of message names to {table, mode}, e.g. "
                                           "Executions: {table: executions, mode: append}");
  }
  return MessageFilter(messages.keys());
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

/// The type of the values that a column of DuckDB takes, by the name of its type (DESCRIBE): none for a type that no
/// value of a record becomes (a list, a struct, a blob...). DuckDB casts them when they differ: a BIGINT into an
/// INTEGER if it fits, a TIMESTAMP_NS into a TIMESTAMP (microseconds).
std::optional<ColumnType> takenType(std::string_view type) {
  if (type == "BOOLEAN") {
    return ColumnType::Bool;
  }
  if (type == "TINYINT" || type == "SMALLINT" || type == "INTEGER" || type == "BIGINT" || type == "HUGEINT") {
    return ColumnType::Int;
  }
  if (type == "UTINYINT" || type == "USMALLINT" || type == "UINTEGER" || type == "UBIGINT" || type == "UHUGEINT") {
    return ColumnType::UInt;
  }
  if (type == "FLOAT" || type == "DOUBLE" || type.starts_with("DECIMAL(")) {
    return ColumnType::Float;
  }
  if (type == "VARCHAR" || type.starts_with("ENUM(")) {
    return ColumnType::String;
  }
  if (type.starts_with("TIMESTAMP") || type == "DATE") {
    return ColumnType::Timestamp;
  }
  if (type == "INTERVAL") {
    return ColumnType::Duration;
  }
  return std::nullopt;
}

} // namespace

/// The node's connection to the engine's database
struct DuckDbPublisherNode::Database {
  duckdb_connection connection = nullptr;

  explicit Database(duckdb_database database) {
    if (duckdb_connect(database, &connection) == DuckDBError) {
      throw std::runtime_error("DuckDB: can't connect");
    }
  }
  ~Database() { duckdb_disconnect(&connection); }
  Database(const Database &) = delete;
  Database &operator=(const Database &) = delete;

  /// The rows of a query whose columns are all VARCHAR. Throws std::invalid_argument with DuckDB's error.
  std::vector<std::vector<std::string>> texts(const std::string &sql) {
    duckdb_result result = run(sql);
    std::unique_ptr<duckdb_result, void (*)(duckdb_result *)> guard(&result, &duckdb_destroy_result);
    std::vector<std::vector<std::string>> rows;
    const idx_t columns = duckdb_column_count(&result);
    for (idx_t column = 0; column < columns; ++column) {
      if (duckdb_column_type(&result, column) != DUCKDB_TYPE_VARCHAR) { // its cells are no duckdb_string_t
        throw std::logic_error("DuckDB: a column of another type than VARCHAR: " + sql);
      }
    }
    for (;;) {
      duckdb_data_chunk chunk = duckdb_fetch_chunk(result);
      if (chunk == nullptr) {
        return rows;
      }
      std::unique_ptr<duckdb_data_chunk, void (*)(duckdb_data_chunk *)> chunkGuard(&chunk, &duckdb_destroy_data_chunk);
      const idx_t count = duckdb_data_chunk_get_size(chunk);
      for (idx_t row = 0; row < count; ++row) {
        rows.emplace_back(columns);
      }
      for (idx_t column = 0; column < columns; ++column) {
        duckdb_vector vector = duckdb_data_chunk_get_vector(chunk, column);
        auto *strings = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vector));
        uint64_t *valid = duckdb_vector_get_validity(vector);
        for (idx_t row = 0; row < count; ++row) {
          if (valid == nullptr || duckdb_validity_row_is_valid(valid, row)) {
            rows[rows.size() - count + row][column].assign(duckdb_string_t_data(&strings[row]),
                                                           duckdb_string_t_length(strings[row]));
          }
        }
      }
    }
  }

  /// A statement whose result, if any, isn't read (a count of rows)
  void execute(const std::string &sql) {
    duckdb_result result = run(sql);
    duckdb_destroy_result(&result);
  }

private:
  duckdb_result run(const std::string &sql) {
    duckdb_result result;
    if (duckdb_query(connection, sql.c_str(), &result) == DuckDBError) {
      const std::string what = duckdb_result_error(&result);
      duckdb_destroy_result(&result);
      throw std::invalid_argument(what);
    }
    return result;
  }
};

struct DuckDbPublisherNode::Table {
  std::string message;
  std::string name;     // as configured
  std::string catalog;  // of the file, else empty: the engine's database
  std::string schema;   // empty: main
  std::string relation; // the table's own name
  std::string quoted;   // "catalog"."md"."quotes"
  Mode mode = Mode::Append;
  std::string location; // of its entry in the config
  std::string symbol = "symbol";
  std::optional<RecordSchema> columns; // the columns of the values of the message, then of the paths of the config
  engine::Table batch;                 // the rows written, column by column

  // Waiting for the next batch. append: the records, copied out of the ring, each from a word
  struct Staged {
    size_t word;
    uint32_t size;
    SymbolId symbol;
  };
  std::vector<uint64_t> words;
  std::vector<Staged> staged;
  // latest: the record of each symbol, with its arrays
  struct Latest {
    std::vector<uint64_t> words;
    uint32_t size = 0;
  };
  std::vector<Latest> latest;
  std::vector<uint32_t> dirty; // the symbols changed since the last batch
  std::vector<uint8_t> isDirty;

  std::vector<RecordSchema::Row> rows;
  std::vector<std::array<char, 20>> digits; // the IDs of the symbols, without a symbol table
  duckdb_appender appender = nullptr;       // append: into the table; latest: INSERT ... ON CONFLICT
  duckdb_data_chunk chunk = nullptr;
  // With files: the rows written since the last file, the start of the next file, the columns COPY selects
  uint64_t unrolled = 0;
  util::NanoTimestamp fileStart{};
  std::string copied;
  std::string kdbOptions; // kdb: symbol_columns and native_types
  bool inKdb = false;     // kdb: a roll wrote the table into the q database, the next ones append

  ~Table() {
    closeAppender();
    if (chunk != nullptr) {
      duckdb_destroy_data_chunk(&chunk);
    }
  }
  bool waiting() const { return !staged.empty() || !dirty.empty(); }
  /// Without what it kept: destroying an appender flushes it
  void closeAppender() {
    if (appender != nullptr) {
      duckdb_appender_clear(appender);
      duckdb_appender_destroy(&appender);
      appender = nullptr;
    }
  }
};

DuckDbPublisherNode::DuckDbPublisherNode(Engine &engine, const NodeConfig &config)
    : DisruptorNode(engine,
                    config,
                    filterOf(readParams(config, config.type, Keys).at("messages")),
                    readCapacity(config.config["params"]),
                    readFullReport(config.config["params"])) {
  const ConfigValue &params = this->params();
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a " + config.type +
                          " writes from a thread of its own, not one that publishes its messages: "
                          "give the node a thread");
  }
  const ConfigValue &messages = params["messages"];
  for (const std::string &name : messages.keys()) {
    const ConfigValue &entry = messages[name];
    if (entry.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(entry.location(), "messages: " + name +
                                              ": {table, mode, symbol, columns}, e.g. {table: executions, mode: "
                                              "append}");
    }
    for (const std::string &key : entry.keys()) {
      if (key != "table" && key != "mode" && key != "symbol" && key != "columns") {
        throw ConfigError(entry[key].location(),
                          "messages: " + name + ": unknown key " + key + " (table, mode, symbol, columns)");
      }
    }
    if (entry.has("mode") && entry["mode"].asString() != "append" && entry["mode"].asString() != "latest") {
      throw ConfigError(entry["mode"].location(), "mode: append or latest");
    }
    _configured.push_back(name);
  }
  if (params.has("files")) {
    readFiles(params["files"], messages.size());
  }
  if (params.has("file")) {
    _file = configPath(params["file"]);
    _catalog = std::filesystem::path(_file).stem().string();
    if (_catalog.empty()) {
      throw ConfigError(params["file"].location(), "file: a .duckdb file, e.g. data/trades.duckdb");
    }
  }
  _create = !params.has("create") || params["create"].asBool();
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
                                               " has no text field name, for the column symbol");
    }
    _symbolName = name->field;
    _symbolNameOffset = name->offset;
  }
  _io = engineThread();
}

DuckDbPublisherNode::~DuckDbPublisherNode() {
  _tables.clear(); // their appenders, before the connection
  _database.reset();
}

void DuckDbPublisherNode::readFiles(const ConfigValue &files, size_t messages) {
  if (files.kind() != ConfigValue::Kind::Map || !files.has("path")) {
    throw ConfigError(files.location(), "files: {format, path, every, rows, options}, e.g. {path: "
                                        "'data/{table}-{date}.parquet', every: 1h}");
  }
  for (const std::string &key : files.keys()) {
    if (key != "format" && key != "path" && key != "every" && key != "rows" && key != "options") {
      throw ConfigError(files[key].location(), "files: unknown key " + key + " (format, path, every, rows, options)");
    }
  }
  Files roll;
  roll.path = configPath(files["path"]);
  roll.format = files.has("format") ? files["format"].asString() : formatOf(roll.path);
  if (roll.format == "kdb" || (roll.format.size() > 4 && roll.format.ends_with(".kdb"))) {
    roll.kdb = roll.format == "kdb" ? "kdb.kdb" : roll.format;
    if (roll.path.find('{') != std::string::npos) {
      throw ConfigError(files["path"].location(), "files: path: the folder of a q database, without {table}, {date} or "
                                                  "{time}: a table of it per message, partitioned by date");
    }
  } else if (roll.format != "parquet" && roll.format != "csv" && roll.format != "json") {
    throw ConfigError(files.has("format") ? files["format"].location() : files["path"].location(),
                      files.has("format") ? "files: format: parquet, csv, json or kdb"
                                          : "files: format: parquet, csv, json or kdb, or a path that ends with one of "
                                            "the first three");
  }
  for (size_t open = roll.path.find('{'); open != std::string::npos; open = roll.path.find('{', open + 1)) {
    const size_t close = roll.path.find('}', open);
    const std::string name = close == std::string::npos ? "" : roll.path.substr(open + 1, close - open - 1);
    if (name != "table" && name != "date" && name != "time") {
      throw ConfigError(files["path"].location(),
                        "files: path: " + (close == std::string::npos ? "a { without }" : "unknown {" + name + "}") +
                            ": {table}, {date} or {time}");
    }
  }
  if (messages > 1 && roll.kdb.empty() && roll.path.find("{table}") == std::string::npos) {
    throw ConfigError(files["path"].location(), "files: path: {table} in it, for the files of each table");
  }
  if (files.has("options")) {
    readOptions(files["options"], roll);
  }
  if (files.has("every")) {
    roll.every = files["every"].asDuration();
    if (roll.every <= util::NanoDuration(0)) {
      throw ConfigError(files["every"].location(), "files: every: a duration, e.g. 1h");
    }
  }
  if (files.has("rows")) {
    roll.rows = files["rows"].asUnsigned();
    if (roll.rows == 0) {
      throw ConfigError(files["rows"].location(), "files: rows: 1 or more");
    }
  }
  _files = std::move(roll);
}

void DuckDbPublisherNode::readOptions(const ConfigValue &options, Files &roll) {
  if (options.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(options.location(), "files: options: a map of options of COPY, e.g. {compression: zstd}");
  }
  for (const std::string &key : options.keys()) {
    const ConfigValue &value = options[key];
    std::string name = key;
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (name.empty() || std::isdigit(static_cast<unsigned char>(name[0])) != 0 ||
        !std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; })) {
      throw ConfigError(value.location(), "files: options: " + key + " is not the name of an option");
    }
    if (name == "format") {
      throw ConfigError(value.location(), "files: options: format is files: format");
    }
    if (!roll.kdb.empty() && (name == "table_name" || name == "partition_column" || name == "on_exists")) {
      throw ConfigError(value.location(), "files: options: " + key +
                                              " is the node's: a table per message, partitioned by date, appended to");
    }
    if (!roll.kdb.empty() && (name == "symbol_columns" || name == "native_types")) {
      (name == "symbol_columns" ? roll.symbolColumns : roll.nativeTypes) = value.asString(); // after the node's
      continue;
    }
    std::string sql;
    switch (value.kind()) {
    case ConfigValue::Kind::String:
      sql = sqlQuoted(value.asString(), '\'');
      break;
    case ConfigValue::Kind::Int:
      sql = std::to_string(value.asInt());
      break;
    case ConfigValue::Kind::Double: {
      std::array<char, 32> text{};
      sql.assign(text.data(), size_t(std::snprintf(text.data(), text.size(), "%.17g", value.asDouble())));
      break;
    }
    case ConfigValue::Kind::Bool:
      sql = value.asBool() ? "true" : "false";
      break;
    default:
      throw ConfigError(value.location(), "files: options: " + key + ": a text, a number or a boolean");
    }
    roll.options.emplace_back(key, std::move(sql));
  }
}

std::string DuckDbPublisherNode::describe() const {
  std::string text = "duckdb publisher " + name() + ":";
  bool first = true;
  for (const auto &table : _tables) {
    if (table != nullptr) {
      text += std::string(first ? " " : ", ") + table->message + " -> " + table->name +
              (table->mode == Mode::Latest ? " (latest)" : " (append)");
      first = false;
    }
  }
  if (_files) {
    text += "; files " + _files->format + " " + _files->path;
    if (_files->every.count() != 0) {
      text += " every " + util::formatDuration(_files->every);
    }
    if (_files->rows != 0) {
      text += std::string(_files->every.count() != 0 ? "," : "") + " rows " + std::to_string(_files->rows);
    }
  }
  return text + (_file.empty() ? "" : "; file " + _file) + "; thread " + thread();
}

bool DuckDbPublisherNode::carries(const Dispatcher &dispatcher) {
  if (!DisruptorNode::carries(dispatcher)) {
    return false;
  }
  const MsgInfo &info = dispatcher.info();
  if (info.fields == nullptr) {
    throw std::invalid_argument(label() + ": message " + std::string(dispatcher.name()) + " of type " +
                                std::string(info.type) + " has no NN_FIELDS: no columns for it");
  }
  return true;
}

void DuckDbPublisherNode::subscribeCarried(Dispatcher &dispatcher, Carried &carried) {
  if (_tables.size() <= carried.index) {
    _tables.resize(carried.index + 1);
  }
  _tables[carried.index] = tableOf(std::string(dispatcher.name()), dispatcher.info());
  dispatcher.subscribe(dispatcher.info(), _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(),
                       fullReport().enabled ? &forwardAndWake<true> : &forwardAndWake<false>, &carried, this);
}

template <bool Report> void DuckDbPublisherNode::forwardAndWake(void *context, SymbolId symbol, const void *msg) {
  forward<Report>(context, symbol, msg);
  static_cast<DuckDbPublisherNode *>(static_cast<Carried *>(context)->node)->_io->wake();
}

std::unique_ptr<DuckDbPublisherNode::Table> DuckDbPublisherNode::tableOf(const std::string &message,
                                                                         const MsgInfo &info) {
  const ConfigValue &entry = params()["messages"][message];
  auto table = std::make_unique<Table>();
  table->message = message;
  table->location = entry.location();
  if (entry.has("table")) {
    table->name = entry["table"].asString();
  } else {
    table->name = message;
    std::ranges::transform(table->name, table->name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  }
  const size_t dot = table->name.find('.');
  table->relation = dot == std::string::npos ? table->name : table->name.substr(dot + 1);
  table->schema = dot == std::string::npos ? std::string() : table->name.substr(0, dot);
  if (table->relation.empty() || table->relation.find('.') != std::string::npos ||
      (dot != std::string::npos && table->schema.empty())) {
    throw ConfigError(entry.has("table") ? entry["table"].location() : table->location,
                      "table: a name, or schema.name: " + table->name);
  }
  table->catalog = _catalog;
  for (const std::string *part : {&table->catalog, &table->schema, &table->relation}) {
    if (!part->empty()) {
      table->quoted += (table->quoted.empty() ? "" : ".") + sqlQuoted(*part, '"');
    }
  }
  table->mode = entry.has("mode") && entry["mode"].asString() == "latest" ? Mode::Latest : Mode::Append;
  if (entry.has("symbol")) {
    table->symbol = entry["symbol"].asString();
    if (table->symbol.empty()) {
      throw ConfigError(entry["symbol"].location(), "symbol: the name of a column");
    }
  }
  table->columns.emplace(info, entry["columns"], engine().symbolTables(), "message " + message, table->location,
                         table->symbol);
  return table;
}

void DuckDbPublisherNode::prepare(Table &table) {
  Database &database = *_database;
  const std::vector<RecordSchema::Column> &columns = table.columns->columns();
  const std::string schema = (table.catalog.empty() ? "" : sqlQuoted(table.catalog, '"') + ".") +
                             sqlQuoted(table.schema.empty() ? "main" : table.schema, '"');
  try {
    if (_create) {
      if (!table.schema.empty()) {
        database.execute("CREATE SCHEMA IF NOT EXISTS " + schema);
      }
      std::string sql = "CREATE TABLE IF NOT EXISTS " + table.quoted + " (" + sqlQuoted(table.symbol, '"') +
                        " VARCHAR" + (table.mode == Mode::Latest ? " PRIMARY KEY" : "");
      for (const RecordSchema::Column &column : columns) {
        sql += ", " + sqlQuoted(column.name, '"') + " " + std::string(duck::sqlType(column.type));
      }
      database.execute(sql + ")");
    }
  } catch (const std::invalid_argument &e) {
    throw ConfigError(table.location, "table " + table.name + ": " + e.what());
  }
  // The columns it has: those of the records may be of other types, which DuckDB casts to
  std::vector<std::vector<std::string>> present;
  try {
    present = database.texts("SELECT column_name, column_type FROM (DESCRIBE " + table.quoted + ")");
  } catch (const std::invalid_argument &e) {
    throw ConfigError(table.location, "table " + table.name + (_create ? ": " : " (create: false): ") + e.what());
  }
  const auto typeOf = [&](std::string_view column) -> const std::string * {
    const auto found = std::ranges::find_if(present, [&](const auto &row) { return row[0] == column; });
    return found == present.end() ? nullptr : &(*found)[1];
  };
  std::string missing = typeOf(table.symbol) == nullptr ? table.symbol : "";
  for (const RecordSchema::Column &column : columns) {
    if (typeOf(column.name) == nullptr) {
      missing += (missing.empty() ? "" : ", ") + column.name;
    }
  }
  if (!missing.empty()) {
    throw ConfigError(table.location,
                      "table " + table.name + " has no column " + missing + " for message " + table.message);
  }
  if (*typeOf(table.symbol) != "VARCHAR") {
    throw ConfigError(table.location, "table " + table.name + ": the column " + table.symbol + " (" +
                                          *typeOf(table.symbol) + ") is not a VARCHAR, for the names of the symbols");
  }
  for (size_t i = 0; i < columns.size(); ++i) {
    const RecordSchema::Column &column = columns[i];
    const std::string &type = *typeOf(column.name);
    const std::optional<ColumnType> taken = takenType(type);
    try {
      if (!taken) {
        throw std::invalid_argument(type);
      }
      if (*taken != column.type) {
        table.columns->setType(i, *taken);
      }
    } catch (const std::invalid_argument &) {
      throw ConfigError(table.location, "table " + table.name + ": the column " + column.name + " (" + type +
                                            ") can't take " + RecordSchema::describe(column) + " of message " +
                                            table.message);
    }
  }
  if (table.mode == Mode::Latest) {
    // INSERT ... ON CONFLICT (symbol) needs a primary key, a unique constraint or a unique index of the column alone:
    // DuckDB checks it when it binds such an INSERT, of no row here
    const std::string symbol = sqlQuoted(table.symbol, '"');
    try {
      database.execute("INSERT INTO " + table.quoted + " (" + symbol + ") SELECT " + symbol + " FROM " + table.quoted +
                       " WHERE false ON CONFLICT (" + symbol + ") DO NOTHING");
    } catch (const std::invalid_argument &) {
      throw ConfigError(table.location, "table " + table.name +
                                            " has no primary key, unique constraint or unique index of the column " +
                                            table.symbol + " alone, which mode latest needs");
    }
  }
  if (_files) {
    // Parquet's INTERVAL has milliseconds, and none below 0: a duration goes in as its nanoseconds, a BIGINT, also
    // into kdb, as a timespan of q
    const bool kdb = !_files->kdb.empty();
    std::string timespans;
    for (const std::vector<std::string> &column : present) {
      const std::string name = sqlQuoted(column[0], '"');
      const bool nanoseconds = (_files->format == "parquet" || kdb) && column[1] == "INTERVAL";
      table.copied += (table.copied.empty() ? "" : ", ") + (nanoseconds ? "epoch_ns(" + name + ") AS " + name : name);
      if (kdb && nanoseconds) {
        timespans += (timespans.empty() ? "" : ",") + column[0] + ":timespan";
      }
      std::string lower = column[0];
      std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
      if (kdb && lower == "date") {
        throw ConfigError(table.location, "table " + table.name + " has a column " + column[0] +
                                              ": in kdb, the date of the partition, which the node adds");
      }
    }
    if (kdb) {
      const auto joined = [](const std::string &first, const std::string &next) {
        return first.empty() || next.empty() ? first + next : first + "," + next;
      };
      table.kdbOptions = ", symbol_columns " + sqlQuoted(joined(table.symbol, _files->symbolColumns), '\'');
      if (const std::string types = joined(timespans, _files->nativeTypes); !types.empty()) {
        table.kdbOptions += ", native_types " + sqlQuoted(types, '\'');
      }
    }
  }
  if (_files && table.mode == Mode::Append) {
    // In a file, rows of an earlier run that its files didn't take: in the next file
    table.unrolled = std::stoull(database.texts("SELECT count(*)::VARCHAR FROM " + table.quoted).at(0).at(0));
    table.fileStart = fileStart();
  }
  table.batch = table.columns->table(table.name);
  table.chunk = duck::createChunk(table.batch);
  try {
    openAppender(table);
  } catch (const std::invalid_argument &e) {
    throw ConfigError(table.location, e.what());
  }
}

void DuckDbPublisherNode::openAppender(Table &table) {
  const std::vector<engine::Table::Column> &columns = table.batch.columns();
  const auto failed = [&](duckdb_appender &appender) {
    const std::string what = "table " + table.name + ": " + duck::appenderError(appender);
    duckdb_appender_destroy(&appender);
    throw std::invalid_argument(what);
  };
  duckdb_appender appender = nullptr;
  if (table.mode == Mode::Append) {
    if (duckdb_appender_create_ext(_database->connection, table.catalog.empty() ? nullptr : table.catalog.c_str(),
                                   table.schema.empty() ? nullptr : table.schema.c_str(), table.relation.c_str(),
                                   &appender) == DuckDBError) {
      failed(appender);
    }
    // The columns it fills, by name: the table may have others, in another order
    for (const engine::Table::Column &column : columns) {
      if (duckdb_appender_add_column(appender, column.name.c_str()) == DuckDBError) {
        failed(appender);
      }
    }
  } else {
    std::string list;
    std::string set;
    for (const engine::Table::Column &column : columns) {
      const std::string quoted = sqlQuoted(column.name, '"');
      list += (list.empty() ? "" : ", ") + quoted;
      if (column.name != table.symbol) {
        set += (set.empty() ? "" : ", ") + quoted + " = EXCLUDED." + quoted;
      }
    }
    const std::string sql = "INSERT INTO " + table.quoted + " (" + list + ") SELECT " + list + " FROM nn_rows ON " +
                            "CONFLICT (" + sqlQuoted(table.symbol, '"') + ") DO " +
                            (set.empty() ? "NOTHING" : "UPDATE SET " + set);
    std::vector<duckdb_logical_type> types;
    std::vector<const char *> names;
    for (const engine::Table::Column &column : columns) {
      types.push_back(duckdb_create_logical_type(duck::typeOf(column.type)));
      names.push_back(column.name.c_str());
    }
    const duckdb_state state = duckdb_appender_create_query(_database->connection, sql.c_str(), columns.size(),
                                                            types.data(), "nn_rows", names.data(), &appender);
    for (duckdb_logical_type &type : types) {
      duckdb_destroy_logical_type(&type);
    }
    if (state == DuckDBError) {
      failed(appender);
    }
  }
  table.appender = appender;
}

void DuckDbPublisherNode::preStartReceive() {
  _reader.emplace(ownRing().addSubscriber("duckdb"));
  DisruptorNode::preStartReceive(); // checks, then starts the ring
  for (const std::string &message : _configured) {
    const bool carried = std::ranges::any_of(_tables, [&](const auto &t) { return t && t->message == message; });
    if (!carried) {
      NN_LOG_WARNING(logger(), "{}: message {} has no publisher: nothing is written into its table", label(), message);
    }
  }
  // On the node's thread, as the writes: a wrong table fails the start
  _database = std::make_unique<Database>(duck::databaseOf(engine().database()));
  if (!_file.empty()) {
    try {
      _database->execute("ATTACH IF NOT EXISTS " + sqlQuoted(_file, '\'') + " AS " + sqlQuoted(_catalog, '"'));
    } catch (const std::invalid_argument &e) {
      throw ConfigError(params()["file"].location(), "file " + _file + ": " + e.what());
    }
  }
  for (const auto &table : _tables) {
    if (table != nullptr) {
      prepare(*table);
    }
  }
  NN_LOG_INFO(logger(), "{}", describe());
}

void DuckDbPublisherNode::startReceive() {
  _poller = _io->addPoller([this] { return step(); });
  _polling = true;
  if (_files && _files->every.count() != 0) {
    _files->nextRoll = fileStart() + _files->every;
    const util::NanoDuration tick =
        std::clamp<util::NanoDuration>(_files->every / 10, std::chrono::milliseconds(1), std::chrono::seconds(1));
    _ticker = _io->startTimer(tick, [this] { rollDue(); });
  }
}

void DuckDbPublisherNode::stopReceive() {
  if (_ticker) {
    _ticker->close();
    _ticker.reset();
  }
  if (_polling) {
    _io->removePoller(_poller);
    _polling = false;
    step(); // what the publishers put in before they stopped
  }
  if (_files && _database) {
    for (const auto &table : _tables) {
      if (table != nullptr && table->unrolled != 0) {
        roll(*table); // the last files
      }
    }
  }
  for (const auto &table : _tables) {
    if (table != nullptr) {
      table->closeAppender();
    }
  }
  _database.reset();
}

bool DuckDbPublisherNode::step() {
  bool did = takeMessages();
  for (const auto &table : _tables) {
    if (table != nullptr && table->waiting()) {
      write(*table);
      did = true;
    }
  }
  return did;
}

bool DuckDbPublisherNode::takeMessages() {
  if (!_reader) {
    return false;
  }
  const uint64_t taken = _reader->poll([&](const util::Frame &frame) {
    Table *table = frame.type < _tables.size() ? _tables[frame.type].get() : nullptr;
    if (table == nullptr) {
      return;
    }
    const auto *data = static_cast<const std::byte *>(frame.data);
    SymbolId symbol;
    std::memcpy(&symbol, data, sizeof(symbol));
    const std::byte *record = data + sizeof(SymbolId);
    const uint32_t size = frame.size - uint32_t(sizeof(SymbolId)); // with its arrays
    const size_t words = (size_t(size) + 7) / 8;
    if (table->mode == Mode::Append) {
      const size_t word = table->words.size();
      table->words.resize(word + words);
      std::memcpy(table->words.data() + word, record, size);
      table->staged.push_back({word, size, symbol});
      return;
    }
    if (symbol == UndefinedSymbol) {
      _dropped.fetch_add(1, std::memory_order_relaxed);
      warnOnce("table " + table->name + " (latest): a message " + table->message + " without a symbol has no row");
      return;
    }
    if (table->latest.size() <= symbol) {
      table->latest.resize(size_t(symbol) + 1);
      table->isDirty.resize(size_t(symbol) + 1, 0);
    }
    Table::Latest &cell = table->latest[symbol];
    cell.words.resize(words);
    std::memcpy(cell.words.data(), record, size);
    cell.size = size;
    if (table->isDirty[symbol] == 0) {
      table->isDirty[symbol] = 1;
      table->dirty.push_back(uint32_t(symbol));
    }
  });
  return taken != 0;
}

std::string_view DuckDbPublisherNode::symbolName(SymbolId symbol, std::array<char, 20> &digits) const {
  if (symbol == UndefinedSymbol) {
    return {};
  }
  if (_store != nullptr) {
    if (symbol >= _store->size()) {
      return {};
    }
    const char *text = static_cast<const char *>(_store->slot(symbol)) + _symbolNameOffset;
    return {text, size_t(std::find(text, text + _symbolName->size, '\0') - text)};
  }
  const char *end = std::to_chars(digits.data(), digits.data() + digits.size(), symbol).ptr;
  return {digits.data(), size_t(end - digits.data())};
}

void DuckDbPublisherNode::write(Table &table) {
  const bool append = table.mode == Mode::Append;
  const size_t count = append ? table.staged.size() : table.dirty.size();
  table.rows.resize(count);
  table.digits.resize(count);
  for (size_t i = 0; i < count; ++i) {
    if (append) {
      const Table::Staged &staged = table.staged[i];
      table.rows[i] = {symbolName(staged.symbol, table.digits[i]), table.words.data() + staged.word, staged.size};
    } else {
      const uint32_t symbol = table.dirty[i];
      const Table::Latest &cell = table.latest[symbol];
      table.rows[i] = {symbolName(symbol, table.digits[i]), cell.words.data(), cell.size};
      table.isDirty[symbol] = 0;
    }
  }
  try {
    if (table.appender == nullptr) {
      openAppender(table); // after a batch that failed
    }
    table.columns->append(table.batch, table.rows);
    duck::appendRows(table.appender, table.batch, table.chunk);
    if (duckdb_appender_flush(table.appender) == DuckDBError) {
      throw std::invalid_argument("table " + table.name + ": " + duck::appenderError(table.appender));
    }
    _written.fetch_add(count, std::memory_order_relaxed);
    _commits.fetch_add(1, std::memory_order_relaxed);
    _lastError.clear();
    if (_files) {
      if (table.unrolled == 0) {
        table.fileStart = fileStart();
      }
      table.unrolled += count;
    }
  } catch (const std::exception &e) {
    _failed.fetch_add(count, std::memory_order_relaxed);
    warnOnce("a batch of " + std::to_string(count) + " rows failed: " + e.what()); // "table t: why"
    // Without the chunks of the batch it kept, which closing it would write; DuckDB may also have invalidated it:
    // another one at the next batch
    table.closeAppender();
  }
  table.batch.clearRows();
  table.words.clear();
  table.staged.clear();
  table.dirty.clear();
  if (_files && _files->rows != 0 && table.unrolled >= _files->rows) {
    roll(table);
  }
}

util::NanoTimestamp DuckDbPublisherNode::fileStart() const {
  const util::NanoTimestamp now = util::nanoNow();
  if (_files->every.count() == 0) {
    return now;
  }
  const util::NanoDuration since = now.time_since_epoch();
  return util::NanoTimestamp(since - (since % _files->every + _files->every) % _files->every); // of the period
}

void DuckDbPublisherNode::roll(Table &table) {
  if (!_files->kdb.empty()) {
    copyToKdb(table);
    return;
  }
  namespace fs = std::filesystem;
  const std::string start = util::formatTimestamp(table.fileStart); // 2026-12-27T10:30:00Z, maybe with decimals
  std::string path = _files->path;
  replaceAll(path, "{table}", table.name);
  replaceAll(path, "{date}", start.substr(0, 10));
  replaceAll(path, "{time}", start.substr(11, 2) + start.substr(14, 2) + start.substr(17, 2));
  fs::path target(path);
  for (int n = 1; fs::exists(target); ++n) { // never over a file of an earlier roll or run
    const fs::path named(path);
    target = named.parent_path() / (named.stem().string() + "-" + std::to_string(n) + named.extension().string());
  }
  const fs::path temporary = target.string() + ".tmp";
  Database &database = *_database;
  bool begun = false;
  try {
    if (target.has_parent_path()) {
      fs::create_directories(target.parent_path());
    }
    database.execute("BEGIN");
    begun = true;
    std::string copy = "COPY (SELECT " + table.copied + " FROM " + table.quoted + ") TO " + // a CSV gets a header
                       sqlQuoted(temporary.generic_string(), '\'') + " (FORMAT " + _files->format;
    for (const auto &[name, value] : _files->options) {
      copy += ", " + name + " " + value;
    }
    database.execute(copy + ")");
    if (table.mode == Mode::Append) {
      database.execute("DELETE FROM " + table.quoted);
    }
    fs::rename(temporary, target);
    // If the commit failed now, the rows would be in the file and still in the table: in the next file too
    database.execute("COMMIT");
    table.unrolled = 0;
    _filesWritten.fetch_add(1, std::memory_order_relaxed);
  } catch (const std::exception &e) {
    if (begun) {
      try {
        database.execute("ROLLBACK");
      } catch (const std::exception &) { // a failed COMMIT ended it
      }
    }
    std::error_code ignored;
    fs::remove(temporary, ignored);
    _fileErrors.fetch_add(1, std::memory_order_relaxed);
    warnOnce("table " + table.name + ": the file " + target.generic_string() + " failed, its rows wait: " + e.what());
  }
}

void DuckDbPublisherNode::copyToKdb(Table &table) {
  Database &database = *_database;
  const std::string date = util::formatTimestamp(table.fileStart).substr(0, 10);
  std::string copy = "COPY (SELECT DATE '" + date + "' AS \"date\", " + table.copied + " FROM " + table.quoted +
                     ") TO " + sqlQuoted(_files->path, '\'') + " (FORMAT " + sqlQuoted(_files->kdb, '\'') +
                     ", table_name " + sqlQuoted(table.relation, '\'') + ", partition_column 'date'" + table.kdbOptions;
  for (const auto &[name, value] : _files->options) {
    copy += ", " + name + " " + value;
  }
  bool begun = false;
  try {
    std::filesystem::create_directories(_files->path);
    database.execute("BEGIN");
    begun = true;
    try {
      database.execute(copy + ", on_exists 'append')");
    } catch (const std::invalid_argument &appending) {
      if (table.inKdb) {
        throw;
      }
      // Not in the database yet, maybe: a new table, which fails if it is there
      database.execute("ROLLBACK");
      begun = false;
      database.execute("BEGIN");
      begun = true;
      try {
        database.execute(copy + ")");
      } catch (const std::invalid_argument &creating) {
        throw std::invalid_argument(std::string(appending.what()) + "; as a new table: " + creating.what());
      }
    }
    table.inKdb = true;
    if (table.mode == Mode::Append) {
      database.execute("DELETE FROM " + table.quoted);
    }
    // If the commit failed now, the rows would be in the q database and still in the table: in the next roll too
    database.execute("COMMIT");
    table.unrolled = 0;
    _filesWritten.fetch_add(1, std::memory_order_relaxed);
  } catch (const std::exception &e) {
    if (begun) {
      try {
        database.execute("ROLLBACK");
      } catch (const std::exception &) { // a failed COMMIT ended it
      }
    }
    _fileErrors.fetch_add(1, std::memory_order_relaxed);
    warnOnce("table " + table.name + ": kdb " + _files->path + " failed, its rows wait: " + e.what());
  }
}

void DuckDbPublisherNode::rollDue() {
  if (util::nanoNow() < _files->nextRoll) {
    return;
  }
  step(); // what waits in the ring: rows of the period that ends
  for (const auto &table : _tables) {
    if (table != nullptr && table->unrolled != 0) {
      roll(*table);
    }
  }
  _files->nextRoll = fileStart() + _files->every;
}

void DuckDbPublisherNode::warnOnce(const std::string &why) {
  if (why != _lastError) { // once until another
    NN_LOG_WARNING(logger(), "{}: {}", label(), why);
    _lastError = why;
  }
}

} // namespace native::engine
