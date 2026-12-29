// PgSubscriber: the rows of tables of PostgreSQL, then their changes by logical replication (pgoutput), on the
// node's thread (PgNodes.hpp)

#include "native/engine/PgNodes.hpp"
#include "native/engine/Table.hpp"

#include "NodeParams.hpp"
#include "PgLink.hpp"
#include "PgWire.hpp"
#include "native/Timer.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/Symbol.hpp"
#include "native/log.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <stdexcept>
#include <unistd.h>

namespace native::engine {

namespace {

const std::initializer_list<std::string_view> Keys = {"connection",  "tables",    "symbols", "unknownSymbols",
                                                      "publication", "reconnect", "status",  "binary"};
constexpr auto Tick = std::chrono::milliseconds(100);

/// The column of a table that is not a field: the symbol, or none
constexpr int32_t SymbolColumn = -2;
constexpr int32_t NoField = -1;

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

/// nn_ and the node's name in lower case letters, digits and _: a name SQL needs no quotes for
std::string plainName(std::string_view node) {
  std::string name = "nn_";
  for (const char c : node.substr(0, 40)) {
    name += std::isalnum(static_cast<unsigned char>(c)) ? char(std::tolower(static_cast<unsigned char>(c))) : '_';
  }
  return name;
}

/// "0/17617A0" as a number
uint64_t parseLsn(std::string_view text) {
  const size_t slash = text.find('/');
  if (slash == std::string_view::npos) {
    return 0;
  }
  const auto hex = [](std::string_view part) {
    uint64_t value = 0;
    for (const char c : part) {
      value =
          value * 16 + uint64_t(std::isdigit(static_cast<unsigned char>(c)) ? c - '0' : (std::toupper(c) - 'A' + 10));
    }
    return value;
  };
  return hex(text.substr(0, slash)) << 32 | hex(text.substr(slash + 1));
}

} // namespace

struct PgSubscriberNode::Source {
  std::string table, quoted, message, symbolColumn, location;
  const MsgInfo *info = nullptr;
  Publisher publisher;
  std::vector<detail::RecordColumn> columns; // named as the table's: columns of the config
  std::vector<std::string> fields;           // the name of the field of each column
  std::vector<std::string> named;            // the columns the config names: the table must have them
  uint32_t oid = 0;                          // of the table: the relation of pgoutput
  // The table's columns, in its order: the record column of each (NoField, SymbolColumn), its type and name
  std::vector<int32_t> map;
  std::vector<uint32_t> types;
  std::vector<std::string> names;
  std::vector<pg::BinaryReader> readers; // of each column of a field: nullptr if it has none (read as text)
  bool mapped = false;
  bool binary = false;                                // every column of a field has a reader: the snapshot in binary
  const Field *symbolField = nullptr;                 // of the symbol column: the name of the store's records
  std::vector<std::pair<uint32_t, uint32_t>> domains; // of the columns at the start: the type of each, its base type
  std::vector<std::pair<uint32_t, char>> categories;  // of the types of the columns at the start (S, E: texts)

  /// types: the server's, those of the domains too, read as their base types
  void setColumns(const std::vector<std::string> &tableColumns, const std::vector<uint32_t> &tableTypes) {
    map.assign(tableColumns.size(), NoField);
    types = tableTypes;
    for (uint32_t &type : types) {
      const auto domain = std::ranges::find(domains, type, &std::pair<uint32_t, uint32_t>::first);
      type = domain == domains.end() ? type : domain->second;
    }
    names = tableColumns;
    for (size_t i = 0; i < tableColumns.size(); ++i) {
      if (tableColumns[i] == symbolColumn) {
        map[i] = SymbolColumn;
        continue;
      }
      for (size_t k = 0; k < columns.size(); ++k) {
        if (columns[k].name == tableColumns[i]) {
          map[i] = int32_t(k);
          break;
        }
      }
    }
    // A field of a symbol's parent without a column of its name, e.g. h.name: the column of its short name, name, as
    // tables read it
    for (size_t k = 0; k < columns.size(); ++k) {
      if (columns[k].alias.empty() || std::ranges::find(map, int32_t(k)) != map.end()) {
        continue;
      }
      for (size_t i = 0; i < tableColumns.size(); ++i) {
        if (map[i] == NoField && tableColumns[i] == columns[k].alias) {
          map[i] = int32_t(k);
          break;
        }
      }
    }
    readers.assign(map.size(), nullptr);
    for (size_t i = 0; i < map.size(); ++i) {
      if (map[i] != NoField) {
        const auto category = std::ranges::find(categories, types[i], &std::pair<uint32_t, char>::first);
        readers[i] = pg::binaryReader(map[i] == SymbolColumn ? *symbolField : *columns[size_t(map[i])].field, types[i],
                                      category == categories.end() ? '\0' : category->second);
      }
    }
    mapped = true;
  }

  /// The first column of a field without a reader, or -1
  int32_t textColumn() const {
    for (size_t i = 0; i < map.size(); ++i) {
      if (map[i] != NoField && readers[i] == nullptr) {
        return int32_t(i);
      }
    }
    return -1;
  }
};

PgSubscriberNode::PgSubscriberNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _change(std::make_unique<pg::Change>()) {
  const ConfigValue &params = readParams(config, config.type, Keys);
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a " + config.type + " publishes from a thread of its own: give the node a thread");
  }
  _conninfo = params.at("connection").asString();
  const ConfigValue &tables = params.at("tables");
  if (tables.kind() != ConfigValue::Kind::Map || tables.size() == 0) {
    throw ConfigError(tables.location(), "tables: a map of tables to {message, type, symbol}, e.g. "
                                         "instruments: {message: Instruments, type: ref.Instrument, symbol: name}");
  }
  for (const std::string &table : tables.keys()) {
    const ConfigValue &entry = tables[table];
    if (entry.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(entry.location(), "tables: " + table + ": {message, type, symbol, columns}");
    }
    for (const std::string &key : entry.keys()) {
      if (key != "message" && key != "type" && key != "symbol" && key != "columns") {
        throw ConfigError(entry[key].location(),
                          "tables: " + table + ": unknown key " + key + " (message, type, symbol, columns)");
      }
    }
    auto source = std::make_unique<Source>();
    source->table = table;
    source->quoted = quoteTable(table);
    source->message = entry.at("message").asString();
    source->symbolColumn = entry.has("symbol") ? entry["symbol"].asString() : "symbol";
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
    _sources.push_back(std::move(source));
  }
  _publication = params.has("publication") ? params["publication"].asString() : plainName(name());
  _reconnect = readInterval(params, "reconnect", std::chrono::seconds(1));
  _status = readInterval(params, "status", std::chrono::seconds(10));
  _binary = !params.has("binary") || params["binary"].asBool();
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
  for (const detail::RecordColumn &column : detail::recordColumns(_store->info())) {
    if ((column.alias.empty() ? column.name : column.alias) == "name" && column.field->type == FieldType::String) {
      _symbolName = column.field;
      _symbolNameOffset = column.offset;
    }
  }
  if (_symbolName == nullptr) {
    throw ConfigError(params.has("symbols") ? params["symbols"].location() : params.location(),
                      "symbols: the type " + std::string(_store->info().type) + " has no text field name");
  }
  _unknownSymbols = readUnknownSymbols(params);
  for (const auto &source : _sources) {
    source->symbolField = _symbolName;
  }
  _symbolKey.resize(align8(_store->info().size) / 8);
  size_t largest = 0;
  for (const auto &source : _sources) {
    largest = std::max<size_t>(largest, source->info->size);
  }
  _row.resize(align8(largest) / 8);
  _slot = plainName(name()) + "_" + std::to_string(::getpid()); // a temporary slot, unique on the server
  _io = engineThread();
  _stream = std::make_unique<pg::Link>(*_io, logger(), _conninfo, "nodenative " + name(), true);
  _query = std::make_unique<pg::Link>(*_io, logger(), _conninfo, "nodenative " + name(), false);
}

PgSubscriberNode::~PgSubscriberNode() = default;

void PgSubscriberNode::init() {
  for (const auto &source : _sources) {
    source->publisher = engine().registerMsg(*this, source->message, *source->info, MsgSymbols::ofOrNone(*_store), {});
  }
}

void PgSubscriberNode::checkSources() {
  // The tables, their publication, and wal_level: what the server would refuse later, refused at the start
  _query->connectNow();
  if (std::string_view(PQgetvalue(_query->execNow("SHOW wal_level").get(), 0, 0)) != "logical") {
    throw std::runtime_error("postgresql: the server has no logical replication: set wal_level = logical");
  }
  for (const auto &source : _sources) {
    std::string sql = "SELECT to_regclass(";
    pg::appendLiteral(sql, source->quoted);
    sql += ")::oid";
    const pg::Result result = _query->execNow(sql);
    if (PQgetisnull(result.get(), 0, 0)) {
      throw ConfigError(source->location, "table " + source->table + " doesn't exist");
    }
    source->oid = uint32_t(std::stoul(PQgetvalue(result.get(), 0, 0)));
    const std::vector<std::pair<std::string, pg::ColumnType>> present =
        pg::columnTypes(*_query, std::to_string(source->oid));
    // The columns the config names: a column that the table doesn't have is a mistake, not a field left at 0
    std::string missing;
    for (const std::string &column : source->named) {
      if (std::ranges::find(present, column, &std::pair<std::string, pg::ColumnType>::first) == present.end()) {
        missing += (missing.empty() ? "" : ", ") + column;
      }
    }
    if (!missing.empty()) {
      throw ConfigError(source->location, "table " + source->table + " has no column " + missing);
    }
    // A column of a type that its field can't take: refused now, not row by row
    source->domains.clear();
    source->categories.clear();
    std::vector<std::string> names;
    std::vector<uint32_t> types;
    for (const auto &[name, type] : present) {
      if (type.declared != type.oid) {
        source->domains.emplace_back(type.declared, type.oid);
      }
      source->categories.emplace_back(type.oid, type.category);
      names.push_back(name);
      types.push_back(type.declared);
      for (size_t k = 0; k < source->columns.size(); ++k) {
        const detail::RecordColumn &column = source->columns[k];
        if (column.name == name && !pg::readable(*column.field, type)) {
          throw ConfigError(source->location, "table " + source->table + ": the field " + source->fields[k] + " (" +
                                                  detail::fieldTypeName(*column.field) + ") can't take the column " + name +
                                                  " (" + type.name + ")");
        }
      }
    }
    // In binary if each column of a field has a reader, and the server has a binary form for every column (a type
    // of an extension may have none: the snapshot, all columns in binary, would fail), or as text
    source->setColumns(names, types);
    const int32_t text = source->textColumn();
    source->binary = _binary && text < 0;
    if (_binary && text >= 0) {
      const pg::ColumnType &type = present[size_t(text)].second;
      NN_LOG_INFO(logger(), "postgresql subscriber {}: table {}: the column {} ({}) is read as text, the table too",
                  name(), source->table, present[size_t(text)].first, type.name);
    }
    if (source->binary) {
      const pg::Result result = _query->execNow(
          "SELECT a.attname, format_type(a.atttypid, NULL) FROM pg_attribute a JOIN pg_type t ON t.oid = a.atttypid "
          "WHERE a.attrelid = " +
          std::to_string(source->oid) + " AND a.attnum > 0 AND NOT a.attisdropped AND t.typsend = 0 LIMIT 1");
      if (PQntuples(result.get()) > 0) {
        source->binary = false;
        NN_LOG_INFO(logger(),
                    "postgresql subscriber {}: table {}: the column {} ({}) has no binary form, the table is "
                    "read as text",
                    name(), source->table, PQgetvalue(result.get(), 0, 0), PQgetvalue(result.get(), 0, 1));
      }
    }
  }
  std::string sql = "SELECT 1 FROM pg_publication WHERE pubname = ";
  pg::appendLiteral(sql, _publication);
  if (PQntuples(_query->execNow(sql).get()) == 0) {
    sql = "CREATE PUBLICATION ";
    pg::appendIdentifier(sql, _publication);
    sql += " FOR TABLE ";
    for (size_t i = 0; i < _sources.size(); ++i) {
      sql += (i == 0 ? "" : ", ") + _sources[i]->quoted;
    }
    _query->execNow(sql);
    NN_LOG_INFO(logger(), "postgresql subscriber {}: created the publication {}", name(), _publication);
  } else {
    for (const auto &source : _sources) {
      sql = "SELECT 1 FROM pg_publication_rel r JOIN pg_publication p ON p.oid = r.prpubid WHERE p.pubname = ";
      pg::appendLiteral(sql, _publication);
      sql += " AND r.prrelid = " + std::to_string(source->oid) + " UNION SELECT 1 FROM pg_publication WHERE pubname = ";
      pg::appendLiteral(sql, _publication);
      sql += " AND puballtables";
      if (PQntuples(_query->execNow(sql).get()) == 0) {
        throw ConfigError(source->location,
                          "the publication " + _publication + " doesn't have the table " + source->table);
      }
    }
  }
  _query->close();
}

void PgSubscriberNode::preStartPublish() {
  _io->call([this] { checkSources(); });
  std::string tables;
  for (const auto &source : _sources) {
    tables += (tables.empty() ? "" : ", ") + source->table + " -> " + source->message;
  }
  NN_LOG_INFO(logger(), "postgresql subscriber {}: {}; publication {}; thread {}", name(), tables, _publication,
              thread());
}

void PgSubscriberNode::startPublish() {
  _retryAt = std::chrono::steady_clock::now();
  _poller = _io->addPoller([this] { return step(); });
  _ticker = _io->startTimer(Tick, [this] { step(); });
}

void PgSubscriberNode::preStopPublish() {
  if (_ticker) {
    _io->removePoller(_poller);
    _ticker->close();
    _ticker.reset();
  }
  _stream->close();
  _query->close();
  _streaming.store(false, std::memory_order_release);
}

bool PgSubscriberNode::step() { return drive(); }

bool PgSubscriberNode::drive() {
  bool did = false;
  for (;;) {
    for (pg::Link *link : {_stream.get(), _query.get()}) {
      link->step();
      if (link->state() == pg::Link::State::Failed) {
        lose(link->error());
        return true;
      }
    }
    switch (_phase) {
    case Phase::Disconnected:
      if (std::chrono::steady_clock::now() < _retryAt) {
        return did;
      }
      _stream->connect();
      _query->connect();
      _phase = Phase::Connecting;
      did = true;
      continue;
    case Phase::Connecting: {
      if (_stream->state() != pg::Link::State::Ready || _query->state() != pg::Link::State::Ready) {
        return did;
      }
      std::string sql = "CREATE_REPLICATION_SLOT ";
      pg::appendIdentifier(sql, _slot);
      sql += " TEMPORARY LOGICAL pgoutput EXPORT_SNAPSHOT";
      if (!_stream->send(sql)) {
        continue;
      }
      _phase = Phase::Slot;
      did = true;
      continue;
    }
    case Phase::Slot:
      if (!readSlot()) {
        return did;
      }
      did = true;
      continue;
    case Phase::Snapshot:
      if (!readSnapshot()) {
        return did;
      }
      did = true;
      continue;
    case Phase::StartStream: {
      if (!_stream->resultReady()) {
        return did;
      }
      const pg::Result result = _stream->nextResult();
      if (result == nullptr || PQresultStatus(result.get()) != PGRES_COPY_BOTH) {
        lose(result == nullptr ? "START_REPLICATION ended" : pg::Link::messageOf(result.get()));
        return true;
      }
      _phase = Phase::Streaming;
      _streaming.store(true, std::memory_order_release);
      _statusAt = std::chrono::steady_clock::now() + _status;
      did = true;
      continue;
    }
    case Phase::Streaming:
      did = readStream() || did;
      if (_phase == Phase::Streaming && std::chrono::steady_clock::now() >= _statusAt) {
        did = sendStatus() || did;
      }
      return did;
    }
  }
}

bool PgSubscriberNode::readSlot() {
  if (!_stream->resultReady()) {
    return false;
  }
  pg::Result result = _stream->nextResult();
  if (result == nullptr) {
    return false; // the end of the command, after its row
  }
  if (PQresultStatus(result.get()) != PGRES_TUPLES_OK || PQntuples(result.get()) != 1) {
    lose("CREATE_REPLICATION_SLOT: " + pg::Link::messageOf(result.get()));
    return true;
  }
  _committed = parseLsn(PQgetvalue(result.get(), 0, 1));
  _acknowledged = 0;
  _binarySnapshot.store(true, std::memory_order_relaxed); // until a table's rows come as text
  const std::string snapshot = PQgetvalue(result.get(), 0, 2);
  while (_stream->resultReady()) { // the end of the command
    if (_stream->nextResult() == nullptr) {
      break;
    }
  }
  // The rows as the slot starts: the snapshot it exported, which a command on the replication connection would end
  std::string sql = "BEGIN ISOLATION LEVEL REPEATABLE READ, READ ONLY; SET TRANSACTION SNAPSHOT ";
  pg::appendLiteral(sql, snapshot);
  if (_query->send(sql)) {
    _phase = Phase::Snapshot;
    _snapshotStep = 0;
  }
  return true;
}

bool PgSubscriberNode::readSnapshot() {
  bool did = false;
  while (_query->resultReady()) {
    pg::Result result = _query->nextResult();
    did = true;
    if (result == nullptr) {
      // A query ended: the next one
      ++_snapshotStep;
      if (_snapshotStep <= _sources.size()) {
        Source &source = *_sources[_snapshotStep - 1];
        source.mapped = false;
        if (!_query->send("SELECT * FROM " + source.quoted, source.binary) || PQsetSingleRowMode(_query->get()) == 0) {
          lose("the snapshot of " + source.table + " can't be read");
          return true;
        }
      } else if (_snapshotStep == _sources.size() + 1) {
        _query->send("COMMIT");
      } else {
        // Read: the changes since the slot's start
        _snapshots.fetch_add(1, std::memory_order_relaxed);
        _query->close();
        std::string sql = "START_REPLICATION SLOT ";
        pg::appendIdentifier(sql, _slot);
        sql += " LOGICAL 0/0 (proto_version '1', publication_names ";
        std::string names;
        pg::appendIdentifier(names, _publication);
        pg::appendLiteral(sql, names);
        // The changes in binary (PostgreSQL 14): if every table can, as pgoutput's option is for all
        const bool binary = PQserverVersion(_stream->get()) >= 140000 &&
                            std::ranges::all_of(_sources, [](const auto &source) { return source->binary; });
        sql += binary ? ", binary 'true')" : ")";
        _binaryStream.store(false, std::memory_order_relaxed);
        _streamKnown = false;
        if (_stream->send(sql)) {
          _phase = Phase::StartStream;
        }
      }
      return true;
    }
    const ExecStatusType status = PQresultStatus(result.get());
    if (status == PGRES_SINGLE_TUPLE && _snapshotStep >= 1 && _snapshotStep <= _sources.size()) {
      Source &source = *_sources[_snapshotStep - 1];
      const int fields = PQnfields(result.get());
      const char kind = PQfformat(result.get(), 0) == 1 ? 'b' : 't';
      if (!source.mapped) {
        if (kind != 'b') {
          _binarySnapshot.store(false, std::memory_order_relaxed);
        }
        std::vector<std::string> names;
        std::vector<uint32_t> types;
        for (int i = 0; i < fields; ++i) {
          names.emplace_back(PQfname(result.get(), i));
          types.push_back(PQftype(result.get(), i));
        }
        source.setColumns(names, types);
      }
      _values.resize(size_t(fields));
      for (int i = 0; i < fields; ++i) {
        _values[size_t(i)].kind = PQgetisnull(result.get(), 0, i) ? 'n' : kind;
        _values[size_t(i)].text = {PQgetvalue(result.get(), 0, i), size_t(PQgetlength(result.get(), 0, i))};
      }
      publishRow(source, _values);
    } else if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
      lose("the snapshot: " + pg::Link::messageOf(result.get()));
      return true;
    }
  }
  return did;
}

bool PgSubscriberNode::readStream() {
  bool did = false;
  for (;;) {
    char *buffer = nullptr;
    const int size = PQgetCopyData(_stream->get(), &buffer, 1);
    if (size == 0) {
      return did; // nothing more now
    }
    if (size < 0) {
      lose(size == -1 ? "the server ended the replication" : PQerrorMessage(_stream->get()));
      return true;
    }
    did = true;
    pg::StreamMessage message;
    const std::span<const std::byte> bytes(reinterpret_cast<const std::byte *>(buffer), size_t(size));
    if (pg::readStreamMessage(bytes, message)) {
      if (message.kind == pg::StreamMessage::Kind::XLogData) {
        std::string error;
        if (pg::decode(message.data, *_change, error)) {
          apply(*_change);
        } else {
          PQfreemem(buffer);
          lose("pgoutput: " + error);
          return true;
        }
      } else if (message.replyRequested) {
        _statusAt = {}; // now
      }
    }
    PQfreemem(buffer);
  }
}

void PgSubscriberNode::apply(const pg::Change &change) {
  switch (change.kind) {
  case pg::Change::Kind::Relation:
    for (const auto &source : _sources) {
      if (source->oid == change.described.id) {
        std::vector<std::string> names;
        std::vector<uint32_t> types;
        for (const pg::Column &column : change.described.columns) {
          names.push_back(column.name);
          types.push_back(column.type);
        }
        source->setColumns(names, types);
      }
    }
    break;
  case pg::Change::Kind::Insert:
  case pg::Change::Kind::Update:
    if (!_streamKnown) {
      // What the changes come in: the first value of the first one
      const auto value =
          std::ranges::find_if(change.values, [](const pg::Value &v) { return v.kind == 't' || v.kind == 'b'; });
      _streamKnown = value != change.values.end();
      _binaryStream.store(_streamKnown && value->kind == 'b', std::memory_order_relaxed);
    }
    for (const auto &source : _sources) {
      if (source->oid == change.relation) {
        if (!source->mapped || source->map.size() != change.values.size()) {
          _dropped.fetch_add(1, std::memory_order_relaxed); // no Relation before: the server always sends one
        } else {
          publishRow(*source, change.values);
        }
      }
    }
    break;
  case pg::Change::Kind::Delete:
  case pg::Change::Kind::Truncate:
    _deleted.fetch_add(1, std::memory_order_relaxed);
    break;
  case pg::Change::Kind::Commit:
    _committed = change.endLsn;
    break;
  case pg::Change::Kind::Begin:
  case pg::Change::Kind::Other:
    break;
  }
}

void PgSubscriberNode::publishRow(Source &source, const std::vector<pg::Value> &values) {
  auto *record = reinterpret_cast<std::byte *>(_row.data());
  setDefaults(*source.info, record, 0); // a column that the table doesn't have, or NULL, leaves its default
  SymbolId symbol = UndefinedSymbol;
  try {
    for (size_t i = 0; i < values.size() && i < source.map.size(); ++i) {
      const pg::Value &value = values[i];
      const int32_t target = source.map[i];
      if (value.kind != 't' && value.kind != 'b') {
        // null: the default (0 in a symbol), UndefinedSymbol for a SymbolIdOf; unchanged TOAST (a large text of an
        // update): not sent, its default too
        if (value.kind == 'n' && target >= 0) {
          const detail::RecordColumn &column = source.columns[size_t(target)];
          if (column.field->type == FieldType::SymbolIdOf) {
            std::memcpy(record + column.offset, &UndefinedSymbol, 8);
          }
        }
        continue;
      }
      if (target == SymbolColumn) {
        const RecordInfo &info = _store->info();
        auto *key = reinterpret_cast<std::byte *>(_symbolKey.data());
        std::memset(key, 0, info.size);
        if (value.kind == 'b') {
          readBinary(source, i, *_symbolName, key + _symbolNameOffset, value.text, source.symbolColumn);
        } else {
          detail::setFieldText(*_symbolName, key + _symbolNameOffset, value.text, source.symbolColumn);
        }
        if (_unknownSymbols == UnknownSymbols::Add) {
          symbol = _store->intern(key, info.size, info.symbolHash(key), info.symbolEqual);
          if (symbol == UndefinedSymbol) {
            throw std::invalid_argument("the symbol table " + std::string(info.type) + " is full");
          }
        } else if ((symbol = _store->find(key, info.symbolHash(key), info.symbolEqual)) == UndefinedSymbol) {
          // the name read, also from a binary value
          const std::string type(info.type);
          std::string text;
          detail::appendTextValue(text, *_symbolName, key + _symbolNameOffset);
          throw UnknownSymbolError(source.symbolColumn + ": no symbol " + text + " in the table " + type,
                                   type + " " + text);
        }
      } else if (target >= 0) {
        const detail::RecordColumn &column = source.columns[size_t(target)];
        if (value.kind == 'b') {
          readBinary(source, i, *column.field, record + column.offset, value.text, source.names[i]);
        } else {
          pg::setFieldFromText(*column.field, record + column.offset, value.text, source.types[i], source.names[i],
                               &engine().symbolTables());
        }
      }
    }
  } catch (const UnknownSymbolError &e) {
    // A text of a symbol ID field is never added: with add, its row is dropped as one whose value doesn't fit
    if (_unknownSymbols == UnknownSymbols::Add) {
      drop(source, e.what());
    } else {
      unknown(source, e.symbol());
    }
    return;
  } catch (const std::invalid_argument &e) {
    drop(source, e.what());
    return;
  }
  source.publisher.publish(symbol, record);
  _received.fetch_add(1, std::memory_order_relaxed);
}

void PgSubscriberNode::drop(const Source &source, std::string_view what) {
  _dropped.fetch_add(1, std::memory_order_relaxed);
  const std::string why = "a row of " + source.table + " not published: " + std::string(what);
  if (why != _lastError) {
    NN_LOG_WARNING(logger(), "postgresql subscriber {}: {}", name(), why);
    _lastError = why;
  }
}

void PgSubscriberNode::unknown(const Source &source, const std::string &symbol) {
  _unknown.fetch_add(1, std::memory_order_relaxed);
  if (_unknownSymbols == UnknownSymbols::Fail) {
    engine().fail(*this, "a row of " + source.table + " names the symbol " + symbol +
                             ", which our table doesn't have (unknownSymbols: fail)");
  }
}

void PgSubscriberNode::readBinary(
    const Source &source, size_t i, const Field &field, std::byte *p, std::string_view bytes, const std::string &path) {
  const pg::BinaryReader reader = source.readers[i];
  if (reader == nullptr) {
    // A table changed since the start: a column of another type
    throw std::invalid_argument(path + ": a binary value of the type " + std::to_string(source.types[i]) +
                                " into a field of " + detail::fieldTypeName(field) + ": read in text after a restart");
  }
  reader(field, p, bytes, source.types[i], path, &engine().symbolTables());
}

bool PgSubscriberNode::sendStatus() {
  _statusAt = std::chrono::steady_clock::now() + _status;
  const std::string status = pg::standbyStatus(_committed, pg::pgNow());
  if (_stream->putCopyData(status) == pg::Link::Put::Error) {
    lose(_stream->error());
    return true;
  }
  _acknowledged = _committed;
  return true;
}

void PgSubscriberNode::lose(const std::string &why) {
  if (why != _lastError) {
    NN_LOG_WARNING(logger(), "postgresql subscriber {}: {}; again in {}", name(), why,
                   util::formatDuration(_reconnect));
    _lastError = why;
  }
  _disconnections.fetch_add(1, std::memory_order_relaxed);
  _stream->close();
  _query->close();
  _phase = Phase::Disconnected;
  _streaming.store(false, std::memory_order_release);
  _retryAt = std::chrono::steady_clock::now() + _reconnect;
}

} // namespace native::engine
