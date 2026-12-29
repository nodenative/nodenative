#include "native/engine/Engine.hpp"

#include <algorithm>
#include <stdexcept>

namespace native::engine {

const Table &Engine::addTable(Table table) {
  if (_state != State::Created) {
    throw std::logic_error("table " + table.name() + " is added after the start");
  }
  if (table.name().empty()) {
    throw std::invalid_argument("a table without a name");
  }
  if (findTable(table.name()) != nullptr) {
    throw std::invalid_argument("two tables " + table.name());
  }
  _tables.push_back(std::make_unique<Table>(std::move(table)));
  const Table &added = *_tables.back();
  if (_database != nullptr) {
    std::lock_guard lock(_databaseLock);
    _database->add(added);
  }
  NN_LOG_INFO(_log, "table {}: {} rows, {} columns", added.name(), added.size(), added.columns().size());
  return added;
}

const Table &Engine::loadTable(const ConfigValue &entry) {
  if (entry.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(entry.location(), "a table is a map: {name: venues, csv: ref/venues.csv}");
  }
  const std::string &name = entry.at("name").asString();
  // Its format: the one key that names a format
  const Registry::TableFormat *format = nullptr;
  std::string formats;
  for (const Registry::TableFormat &known : _registry.tableFormats()) {
    formats += (formats.empty() ? "" : ", ") + known.name;
    if (entry.has(known.name)) {
      if (format != nullptr) {
        throw ConfigError(entry[known.name].location(),
                          "table " + name + " has two formats, " + format->name + " and " + known.name);
      }
      format = &known;
    }
  }
  if (format == nullptr) {
    throw ConfigError(entry.location(), "table " + name + " has no format: " + formats);
  }
  for (const std::string &key : entry.keys()) {
    if (key != "name" && key != "types" && key != "columns" && key != format->name &&
        std::ranges::find(format->options, key) == format->options.end()) {
      std::string keys = "name, " + format->name;
      for (const std::string &option : format->options) {
        keys += ", " + option;
      }
      throw ConfigError(entry[key].location(),
                        "unknown key " + key + " in table " + name + ": " + keys + ", columns, types");
    }
  }
  Table table;
  try {
    table = format->reader(TableSource{name, format->name, entry, entry[format->name], *this});
  } catch (const ConfigError &) {
    throw;
  } catch (const std::exception &e) {
    throw ConfigError(entry[format->name].location(), "table " + name + ": " + e.what());
  }
  table.setName(name);
  // Columns named for the fields that read them: {price: px} renames the column px to price, all at once, before types
  const ConfigValue &columns = entry["columns"];
  if (!columns.isNull()) {
    if (columns.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(columns.location(), "columns: a map of fields and their columns, e.g. {price: px}");
    }
    std::vector<std::pair<size_t, std::string>> names;
    for (const std::string &field : columns.keys()) {
      const ConfigValue &value = columns[field];
      const int index = table.find(value.asString());
      if (index < 0) {
        throw ConfigError(value.location(), "table " + name + " has no column " + value.asString());
      }
      names.emplace_back(size_t(index), field);
    }
    try {
      table.rename(names);
    } catch (const std::invalid_argument &e) {
      throw ConfigError(columns.location(), e.what());
    }
  }
  // The types of some columns
  const ConfigValue &types = entry["types"];
  if (!types.isNull()) {
    if (types.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(types.location(), "types: a map of columns and their types, {price: float}");
    }
    for (const std::string &column : types.keys()) {
      const ConfigValue &value = types[column];
      ColumnType type;
      if (!parseColumnType(value.asString(), type)) {
        throw ConfigError(value.location(),
                          "unknown type " + value.asString() + ": bool, int, uint, float, string, timestamp, duration");
      }
      const int index = table.find(column);
      if (index < 0) {
        throw ConfigError(value.location(), "table " + name + " has no column " + column);
      }
      try {
        table.convert(size_t(index), type);
      } catch (const std::invalid_argument &e) {
        throw ConfigError(value.location(), e.what());
      }
    }
  }
  try {
    return addTable(std::move(table));
  } catch (const std::invalid_argument &e) {
    throw ConfigError(entry.location(), e.what());
  }
}

const Table *Engine::findTable(std::string_view name) const {
  for (const std::unique_ptr<Table> &table : _tables) {
    if (table->name() == name) {
      return table.get();
    }
  }
  return nullptr;
}

const Table &Engine::table(std::string_view name) const {
  if (const Table *found = findTable(name)) {
    return *found;
  }
  std::string names;
  for (const std::unique_ptr<Table> &table : _tables) {
    names += (names.empty() ? "" : ", ") + table->name();
  }
  throw std::invalid_argument("no table " + std::string(name) + (names.empty() ? "" : ": the tables are " + names));
}

TableDatabase &Engine::database() {
  std::lock_guard lock(_databaseLock);
  if (_database == nullptr) {
    const Registry::TableDatabaseFactory factory = _registry.tableDatabase();
    if (factory == nullptr) {
      throw std::logic_error("SQL and Parquet need DuckDB: build nodenative with -DNNATIVE_DUCKDB=ON");
    }
    auto database = factory();
    for (const std::unique_ptr<Table> &table : _tables) {
      database->add(*table);
    }
    _database = std::move(database);
  }
  return *_database;
}

Table Engine::query(std::string_view sql, const std::string &dir, std::span<const std::string> params) {
  std::lock_guard lock(_databaseLock);
  return database().query(sql, dir, params);
}

void Engine::execute(std::string_view sql, const std::string &dir) {
  std::lock_guard lock(_databaseLock);
  database().execute(sql, dir);
}

std::vector<std::string> Engine::tableNames() const {
  std::vector<std::string> names;
  for (const std::unique_ptr<Table> &table : _tables) {
    names.push_back(table->name());
  }
  return names;
}

} // namespace native::engine
