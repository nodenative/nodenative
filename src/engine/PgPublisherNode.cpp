// PgPublisher: messages into tables of PostgreSQL, by COPY, on the node's thread (PgNodes.hpp)

#include "native/engine/PgNodes.hpp"
#include "native/engine/Table.hpp"

#include "NodeParams.hpp"
#include "PgLink.hpp"
#include "PgPath.hpp"
#include "PgWire.hpp"
#include "native/Timer.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/Symbol.hpp"
#include "native/log.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <stdexcept>
#include <thread>

namespace native::engine {

namespace {

const std::initializer_list<std::string_view> Keys = {
    "connection",           "messages",  "symbols",  "create",
    "maxPending",           "reconnect", "capacity", "fullDisruptorReport",
    "fullDisruptorInterval"};
/// The connection is retried, and the work of the stop waited for, in steps of this
constexpr auto Tick = std::chrono::milliseconds(100);
/// COPY data goes to libpq in pieces of this: it copies them into its buffer
constexpr size_t CopyPiece = 256 * 1024;
/// At the stop, the rows still waiting are written for this long at most
constexpr auto StopWait = std::chrono::seconds(5);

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

/// "md.quotes" as "md"."quotes"
std::string quoteTable(std::string_view name) {
  std::string out;
  size_t start = 0;
  for (;;) {
    const size_t dot = name.find('.', start);
    pg::appendIdentifier(out, name.substr(start, dot - start));
    if (dot == std::string_view::npos) {
      return out;
    }
    out += '.';
    start = dot + 1;
  }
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

} // namespace

struct PgPublisherNode::Table {
  std::string message;
  std::string name;   // as configured
  std::string quoted; // "md"."quotes"
  Mode mode = Mode::Append;
  std::string location; // of its entry in the config
  const MsgInfo *info = nullptr;
  std::vector<detail::RecordColumn> columns; // named as the table's: columns of the config
  std::vector<std::string> fields;           // the name of the field of each column
  std::vector<const SymbolStore *> names;    // of each column: the table of its symbols, if it is a SymbolIdOf
  std::vector<pg::Cast> casts;               // of each column: how its values go into the column's type
  std::vector<pg::Path> paths;               // the other columns of the config, after those: paths in the record
  std::vector<std::string> pathFields;       // their paths
  std::vector<std::string> pathColumns;      // and their columns
  std::string symbol = "symbol";             // the column of the symbol's name
  std::string columnList;                    // "symbol", "price", ...
  std::string stage;      // latest: the temporary table of the batch
  // Waiting for the next batch
  std::string rows; // append: COPY text
  uint64_t rowCount = 0;
  std::vector<std::vector<uint64_t>> latest; // latest: the record of each slot (0 without symbol, else symbol + 1),
                                             // with its arrays
  std::vector<uint32_t> dirty;               // the slots changed since the last batch
  std::vector<uint8_t> isDirty;

  /// The columns of the fields, then those of the paths
  std::vector<std::string> columnNames() const {
    std::vector<std::string> names;
    for (const detail::RecordColumn &column : columns) {
      names.push_back(column.name);
    }
    names.insert(names.end(), pathColumns.begin(), pathColumns.end());
    return names;
  }
};

struct PgPublisherNode::Batch {
  struct Part {
    const Table *table;
    std::string rows;
    uint64_t count;
  };
  std::vector<Part> parts;
  std::vector<std::string> queries; // a COPY for each part, then the end of the transaction
  enum class State { Send, Results, CopyData, CopyEnd, Rollback } state = State::Send;
  size_t query = 0;
  size_t copyOffset = 0;
  uint64_t rows = 0;
  bool failed = false;
  std::string error;

  void restart() {
    state = State::Send;
    query = 0;
    copyOffset = 0;
    failed = false;
    error.clear();
  }
};

PgPublisherNode::PgPublisherNode(Engine &engine, const NodeConfig &config)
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
  _conninfo = params.at("connection").asString();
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
  _create = !params.has("create") || params["create"].asBool();
  if (params.has("maxPending")) {
    _maxPending = params["maxPending"].asUnsigned();
  }
  _reconnect = readInterval(params, "reconnect", std::chrono::seconds(1));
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
  _link = std::make_unique<pg::Link>(*_io, logger(), _conninfo, "nodenative " + this->name(), false);
}

PgPublisherNode::~PgPublisherNode() = default;

std::string PgPublisherNode::describe() const {
  std::string text = "postgresql publisher " + name() + ":";
  bool first = true;
  for (const auto &table : _tables) {
    if (table != nullptr) {
      text += std::string(first ? " " : ", ") + table->message + " -> " + table->name +
              (table->mode == Mode::Latest ? " (latest)" : " (append)");
      first = false;
    }
  }
  return text + "; thread " + thread();
}

bool PgPublisherNode::carries(const Dispatcher &dispatcher) {
  if (!DisruptorNode::carries(dispatcher)) {
    return false;
  }
  const MsgInfo &info = dispatcher.info();
  if (info.fields == nullptr) {
    throw std::invalid_argument(label() + ": message " + std::string(dispatcher.name()) + " of type " +
                                std::string(info.type) + " has no NN_FIELDS: no columns for it");
  }
  return true; // the arrays of a vector message: in the columns that paths name, "legs[].qty"
}

void PgPublisherNode::subscribeCarried(Dispatcher &dispatcher, Carried &carried) {
  if (_tables.size() <= carried.index) {
    _tables.resize(carried.index + 1);
  }
  _tables[carried.index] = std::make_unique<Table>(tableOf(std::string(dispatcher.name()), dispatcher.info()));
  dispatcher.subscribe(dispatcher.info(), _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(),
                       fullReport().enabled ? &forwardAndWake<true> : &forwardAndWake<false>, &carried, this);
}

template <bool Report> void PgPublisherNode::forwardAndWake(void *context, SymbolId symbol, const void *msg) {
  forward<Report>(context, symbol, msg);
  static_cast<PgPublisherNode *>(static_cast<Carried *>(context)->node)->_io->wake();
}

PgPublisherNode::Table PgPublisherNode::tableOf(const std::string &message, const MsgInfo &info) {
  const ConfigValue &entry = params()["messages"][message];
  Table table;
  table.message = message;
  table.location = entry.location();
  if (entry.has("table")) {
    table.name = entry["table"].asString();
  } else {
    table.name = message;
    std::ranges::transform(table.name, table.name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  }
  table.quoted = quoteTable(table.name);
  table.mode = entry.has("mode") && entry["mode"].asString() == "latest" ? Mode::Latest : Mode::Append;
  table.info = &info;
  if (entry.has("symbol")) {
    table.symbol = entry["symbol"].asString();
    if (table.symbol.empty()) {
      throw ConfigError(entry["symbol"].location(), "symbol: the name of a column");
    }
  }
  table.columns = detail::recordColumns(info);
  for (const detail::RecordColumn &column : table.columns) {
    table.fields.push_back(column.name);
  }
  renameColumns(table.columns, entry["columns"], "message " + message, table.location, table.symbol,
                [&](const std::string &field, const std::string &column) {
                  table.paths.emplace_back(info, field, engine().symbolTables());
                  table.pathFields.push_back(field);
                  table.pathColumns.push_back(column);
                });
  table.names.resize(table.columns.size());
  table.casts.resize(table.columns.size(), pg::Cast::Text);
  for (size_t i = 0; i < table.columns.size(); ++i) {
    const detail::RecordColumn &column = table.columns[i];
    if (column.field->type == FieldType::SymbolIdOf) {
      const RecordInfo &type = column.field->symbol();
      table.names[i] = engine().symbolTables().find(type);
      if (table.names[i] == nullptr) {
        throw ConfigError(table.location, "message " + message + ": the column " + column.name + " names symbols " +
                                              std::string(type.type) + ", which have no table here");
      }
    }
  }
  pg::appendIdentifier(table.columnList, table.symbol);
  for (const std::string &column : table.columnNames()) {
    table.columnList += ", ";
    pg::appendIdentifier(table.columnList, column);
  }
  return table;
}

std::string PgPublisherNode::createSql(const Table &table) const {
  std::string sql = "CREATE TABLE IF NOT EXISTS " + table.quoted + " (";
  pg::appendIdentifier(sql, table.symbol);
  sql += " text NOT NULL";
  if (table.mode == Mode::Latest) {
    sql += " PRIMARY KEY";
  }
  for (const detail::RecordColumn &column : table.columns) {
    sql += ", ";
    pg::appendIdentifier(sql, column.name);
    sql += ' ';
    sql += pg::columnType(*column.field);
  }
  for (size_t i = 0; i < table.paths.size(); ++i) {
    sql += ", ";
    pg::appendIdentifier(sql, table.pathColumns[i]);
    sql += ' ';
    sql += table.paths[i].columnType();
  }
  return sql + ")";
}

void PgPublisherNode::checkTable(Table &table) {
  if (_create) {
    _link->execNow(createSql(table));
  }
  std::string sql = "to_regclass(";
  pg::appendLiteral(sql, table.quoted);
  sql += ")";
  const std::vector<std::pair<std::string, pg::ColumnType>> present = pg::columnTypes(*_link, sql);
  if (present.empty()) {
    throw ConfigError(table.location, "table " + table.name + " doesn't exist (create: false)");
  }
  const auto typeOf = [&](std::string_view column) -> const pg::ColumnType * {
    const auto found = std::ranges::find(present, column, &std::pair<std::string, pg::ColumnType>::first);
    return found == present.end() ? nullptr : &found->second;
  };
  std::string missing;
  for (const std::string &column : table.columnNames()) {
    if (typeOf(column) == nullptr) {
      missing += (missing.empty() ? "" : ", ") + column;
    }
  }
  if (typeOf(table.symbol) == nullptr) {
    missing = table.symbol + (missing.empty() ? "" : ", ") + missing;
  }
  if (!missing.empty()) {
    throw ConfigError(table.location,
                      "table " + table.name + " has no column " + missing + " for message " + table.message);
  }
  // The type of each column picks how its values go into it, or refuses them
  const auto refuse = [&](const std::string &column, const pg::ColumnType &type, const std::string &value) {
    throw ConfigError(table.location, "table " + table.name + ": the column " + column + " (" + type.name +
                                          ") can't take " + value + " of message " + table.message);
  };
  for (size_t i = 0; i < table.columns.size(); ++i) {
    const detail::RecordColumn &column = table.columns[i];
    const pg::ColumnType &type = *typeOf(column.name);
    if (!pg::writeCast(*column.field, type, false, table.casts[i])) {
      refuse(column.name, type, "the field " + table.fields[i] + " (" + pg::fieldTypeName(*column.field) + ")");
    }
  }
  for (size_t i = 0; i < table.paths.size(); ++i) {
    pg::Path &path = table.paths[i];
    const pg::ColumnType &type = *typeOf(table.pathColumns[i]);
    pg::Cast cast = pg::Cast::Text;
    if (!pg::writeCast(path.field(), type, path.many(), cast)) {
      refuse(table.pathColumns[i], type,
             table.pathFields[i] + " (" + pg::fieldTypeName(path.field()) + (path.many() ? "[]" : "") + ")");
    }
    path.setCast(cast);
  }
  if (table.mode == Mode::Latest) {
    // INSERT ... ON CONFLICT (symbol) needs a unique index of the column alone
    sql = "SELECT 1 FROM pg_index i JOIN pg_attribute a ON a.attrelid = i.indrelid AND a.attnum = i.indkey[0] "
          "WHERE i.indrelid = to_regclass(";
    pg::appendLiteral(sql, table.quoted);
    sql += ") AND i.indisunique AND i.indnatts = 1 AND a.attname = ";
    pg::appendLiteral(sql, table.symbol);
    if (PQntuples(_link->execNow(sql).get()) == 0) {
      throw ConfigError(table.location, "table " + table.name + " has no unique index of the column " + table.symbol +
                                            " alone, which mode latest needs");
    }
  }
}

std::string PgPublisherNode::setupSql() const {
  // The temporary tables of latest: they last as long as the session, and are emptied by each commit
  std::string sql;
  for (const auto &table : _tables) {
    if (table != nullptr && table->mode == Mode::Latest) {
      sql += "CREATE TEMPORARY TABLE IF NOT EXISTS " + table->stage + " (LIKE " + table->quoted +
             ") ON COMMIT DELETE ROWS;";
    }
  }
  return sql;
}

void PgPublisherNode::preStartReceive() {
  _reader.emplace(ownRing().addSubscriber("postgresql"));
  DisruptorNode::preStartReceive(); // checks, then starts the ring
  for (const std::string &message : _configured) {
    const bool carried = std::ranges::any_of(_tables, [&](const auto &t) { return t && t->message == message; });
    if (!carried) {
      NN_LOG_WARNING(logger(), "{}: message {} has no publisher: nothing is written into its table", label(), message);
    }
  }
  size_t index = 0;
  for (const auto &table : _tables) {
    if (table != nullptr && table->mode == Mode::Latest) {
      table->stage = "nn_stage_" + std::to_string(index++);
    }
  }
  // Checked now, waiting for the server: a wrong table or a database out of reach fails the start
  _io->call([this] {
    _link->connectNow();
    for (const auto &table : _tables) {
      if (table != nullptr) {
        checkTable(*table);
      }
    }
    if (const std::string sql = setupSql(); !sql.empty()) {
      _link->execNow(sql);
    }
    _link->goOn();
    _phase = Phase::Idle;
  });
  NN_LOG_INFO(logger(), "{}", describe());
}

void PgPublisherNode::startReceive() {
  _poller = _io->addPoller([this] { return step(); });
  _ticker = _io->startTimer(Tick, [this] { step(); });
}

void PgPublisherNode::stopReceive() {
  if (_ticker) {
    _io->removePoller(_poller);
    _ticker->close();
    _ticker.reset();
    // What the publishers put in before they stopped, written if the database lets us in time
    _stopping = true;
    const auto deadline = std::chrono::steady_clock::now() + StopWait;
    for (;;) {
      step();
      const bool waiting = _batch != nullptr || _pendingRows != 0 ||
                           std::ranges::any_of(_tables, [](const auto &t) { return t && !t->dirty.empty(); });
      if (!waiting || std::chrono::steady_clock::now() >= deadline) {
        if (waiting) {
          NN_LOG_WARNING(logger(), "{}: stopped with rows not written: {}", label(),
                         _phase == Phase::Disconnected ? "no connection" : "the database was too slow");
        }
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  _link->close();
}

bool PgPublisherNode::step() {
  const bool took = takeMessages();
  return drive() || took;
}

bool PgPublisherNode::takeMessages() {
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
    if (table->mode == Mode::Append) {
      if (_pendingRows >= _maxPending) {
        _dropped.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      encodeRow(table->rows, *table, symbol, record, size);
      ++table->rowCount;
      ++_pendingRows;
      return;
    }
    const size_t slot = symbol == UndefinedSymbol ? 0 : size_t(symbol) + 1;
    if (table->latest.size() <= slot) {
      table->latest.resize(slot + 1);
      table->isDirty.resize(slot + 1, 0);
    }
    std::vector<uint64_t> &cell = table->latest[slot];
    cell.resize(align8(size) / 8);
    std::memcpy(cell.data(), record, size);
    if (table->isDirty[slot] == 0) {
      table->isDirty[slot] = 1;
      table->dirty.push_back(uint32_t(slot));
    }
  });
  return taken != 0;
}

void PgPublisherNode::encodeRow(
    std::string &out, const Table &table, SymbolId symbol, const std::byte *record, uint64_t size) const {
  if (_store != nullptr && symbol != UndefinedSymbol && symbol < _store->size()) {
    pg::appendCopyValue(out, *_symbolName, static_cast<const std::byte *>(_store->slot(symbol)) + _symbolNameOffset);
  } else if (_store == nullptr && symbol != UndefinedSymbol) {
    out += std::to_string(symbol); // no symbol table: its ID
  }
  for (size_t i = 0; i < table.columns.size(); ++i) {
    const detail::RecordColumn &column = table.columns[i];
    out += '\t';
    if (table.casts[i] != pg::Cast::Text || column.field->type == FieldType::SymbolIdOf) [[unlikely]] {
      pg::appendCopyCast(out, *column.field, record + column.offset, table.casts[i], table.names[i]);
    } else {
      pg::appendCopyValue(out, *column.field, record + column.offset);
    }
  }
  for (const pg::Path &path : table.paths) {
    out += '\t';
    path.append(out, record, size);
  }
  out += '\n';
}

bool PgPublisherNode::drive() {
  bool did = false;
  for (;;) {
    switch (_phase) {
    case Phase::Disconnected:
      if (std::chrono::steady_clock::now() < _retryAt) {
        return did;
      }
      _link->connect();
      _phase = Phase::Connecting;
      did = true;
      break;
    case Phase::Connecting:
      _link->step();
      if (_link->state() == pg::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      if (_link->state() != pg::Link::State::Ready) {
        return did;
      }
      if (const std::string sql = setupSql(); sql.empty()) {
        _phase = Phase::Idle;
      } else if (_link->send(sql)) {
        _phase = Phase::Setup;
      }
      did = true;
      break;
    case Phase::Setup: {
      _link->step();
      bool done = false;
      while (_link->state() == pg::Link::State::Ready && _link->resultReady()) {
        pg::Result result = _link->nextResult();
        if (result == nullptr) {
          done = true;
          break;
        }
        if (PQresultStatus(result.get()) != PGRES_COMMAND_OK) {
          _link->fail(pg::Link::messageOf(result.get()));
        }
      }
      if (_link->state() == pg::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      if (!done) {
        return did;
      }
      _phase = Phase::Idle;
      did = true;
      break;
    }
    case Phase::Idle: {
      _link->step(); // a lost connection shows here
      if (_link->state() == pg::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      const bool waiting =
          _pendingRows != 0 || std::ranges::any_of(_tables, [](const auto &t) { return t && !t->dirty.empty(); });
      if (_batch == nullptr && !waiting) {
        return did;
      }
      if (_batch == nullptr) {
        startBatch();
      }
      _phase = Phase::Writing;
      did = true;
      break;
    }
    case Phase::Writing:
      did = advanceBatch() || did;
      if (_link->state() == pg::Link::State::Failed) {
        lose(_link->error());
        return true;
      }
      if (_phase == Phase::Writing) {
        return did;
      }
      break; // done: the next batch may wait already
    }
  }
}

void PgPublisherNode::startBatch() {
  auto batch = std::make_unique<Batch>();
  for (const auto &table : _tables) {
    if (table == nullptr) {
      continue;
    }
    Batch::Part part{table.get(), {}, 0};
    if (table->mode == Mode::Append) {
      if (table->rowCount == 0) {
        continue;
      }
      part.rows.swap(table->rows);
      part.count = table->rowCount;
      _pendingRows -= table->rowCount;
      table->rowCount = 0;
    } else {
      if (table->dirty.empty()) {
        continue;
      }
      for (const uint32_t slot : table->dirty) {
        const SymbolId symbol = slot == 0 ? UndefinedSymbol : SymbolId(slot - 1);
        const std::vector<uint64_t> &cell = table->latest[slot];
        encodeRow(part.rows, *table, symbol, reinterpret_cast<const std::byte *>(cell.data()), cell.size() * 8);
        table->isDirty[slot] = 0;
      }
      part.count = table->dirty.size();
      table->dirty.clear();
    }
    batch->rows += part.count;
    batch->parts.push_back(std::move(part));
  }
  std::string end;
  for (size_t i = 0; i < batch->parts.size(); ++i) {
    const Table &table = *batch->parts[i].table;
    std::string copy = i == 0 ? "BEGIN; COPY " : "COPY ";
    copy += (table.mode == Mode::Latest ? table.stage : table.quoted) + " (" + table.columnList + ") FROM STDIN";
    batch->queries.push_back(std::move(copy));
    if (table.mode == Mode::Latest) {
      end += "INSERT INTO " + table.quoted + " (" + table.columnList + ") SELECT " + table.columnList + " FROM " +
             table.stage + " ON CONFLICT (";
      pg::appendIdentifier(end, table.symbol);
      end += ") DO UPDATE SET ";
      bool first = true;
      for (const std::string &column : table.columnNames()) {
        end += first ? "" : ", ";
        pg::appendIdentifier(end, column);
        end += " = EXCLUDED.";
        pg::appendIdentifier(end, column);
        first = false;
      }
      if (first) { // no other column
        pg::appendIdentifier(end, table.symbol);
        end += " = EXCLUDED.";
        pg::appendIdentifier(end, table.symbol);
      }
      end += "; ";
    }
  }
  batch->queries.push_back(end + "COMMIT");
  _batch = std::move(batch);
}

bool PgPublisherNode::advanceBatch() {
  Batch &batch = *_batch;
  bool did = false;
  for (;;) {
    _link->step();
    if (_link->state() != pg::Link::State::Ready) {
      return true;
    }
    switch (batch.state) {
    case Batch::State::Send:
      if (!_link->send(batch.queries[batch.query])) {
        return true;
      }
      batch.state = Batch::State::Results;
      did = true;
      break;
    case Batch::State::Results:
    case Batch::State::Rollback: {
      if (!_link->resultReady()) {
        return did;
      }
      pg::Result result = _link->nextResult();
      did = true;
      if (result != nullptr) {
        const ExecStatusType status = PQresultStatus(result.get());
        if (status == PGRES_COPY_IN) {
          batch.state = Batch::State::CopyData;
          batch.copyOffset = 0;
        } else if (status != PGRES_COMMAND_OK && !batch.failed) {
          batch.failed = true;
          batch.error = pg::Link::messageOf(result.get());
        }
        break;
      }
      // The query ended
      if (batch.state == Batch::State::Rollback) {
        endBatch(false);
        return true;
      }
      if (batch.failed) {
        if (PQtransactionStatus(_link->get()) == PQTRANS_IDLE) {
          endBatch(false); // the COMMIT failed: nothing to roll back
          return true;
        }
        if (!_link->send("ROLLBACK")) {
          return true;
        }
        batch.state = Batch::State::Rollback;
        break;
      }
      if (++batch.query == batch.queries.size()) {
        endBatch(true);
        return true;
      }
      batch.state = Batch::State::Send;
      break;
    }
    case Batch::State::CopyData: {
      const std::string &rows = batch.parts[batch.query].rows;
      while (batch.copyOffset < rows.size()) {
        const size_t size = std::min(CopyPiece, rows.size() - batch.copyOffset);
        const pg::Link::Put put = _link->putCopyData(std::string_view(rows).substr(batch.copyOffset, size));
        if (put != pg::Link::Put::Queued) {
          return true; // Later: after libpq sent some; Error: the connection failed
        }
        batch.copyOffset += size;
      }
      batch.state = Batch::State::CopyEnd;
      did = true;
      break;
    }
    case Batch::State::CopyEnd: {
      const pg::Link::Put put = _link->putCopyEnd();
      if (put != pg::Link::Put::Queued) {
        return true;
      }
      batch.state = Batch::State::Results;
      did = true;
      break;
    }
    }
  }
}

void PgPublisherNode::endBatch(bool committed) {
  if (committed) {
    _written.fetch_add(_batch->rows, std::memory_order_relaxed);
    _transactions.fetch_add(1, std::memory_order_relaxed);
    _lastError.clear();
  } else {
    _failed.fetch_add(_batch->rows, std::memory_order_relaxed);
    if (_batch->error != _lastError) { // once until another error
      NN_LOG_WARNING(logger(), "{}: a transaction of {} rows failed: {}", label(), _batch->rows, _batch->error);
      _lastError = _batch->error;
    }
  }
  _batch.reset();
  _phase = Phase::Idle;
}

void PgPublisherNode::lose(const std::string &why) {
  if (why != _lastError) {
    NN_LOG_WARNING(logger(), "{}: {}; again in {}", label(), why, util::formatDuration(_reconnect));
    _lastError = why;
  }
  _disconnections.fetch_add(1, std::memory_order_relaxed);
  _link->close();
  _phase = Phase::Disconnected;
  _retryAt = std::chrono::steady_clock::now() + _reconnect;
  if (_batch != nullptr) {
    _batch->restart(); // written again after the reconnect: whether it was committed is unknown
  }
}

} // namespace native::engine
