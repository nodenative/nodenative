#include "NodeParams.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/Node.hpp"

#include <algorithm>
#include <initializer_list>

namespace native::engine {

namespace {

void checkKeys(const ConfigValue &map, std::initializer_list<std::string_view> allowed, const std::string &what) {
  if (map.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(map.location(), "expected " + what + " (a map), found " + std::string(map.kindName()));
  }
  for (const std::string &key : map.keys()) {
    if (std::ranges::find(allowed, key) == allowed.end()) {
      std::string text = "unknown key " + key + " in " + what + ": ";
      for (const std::string_view name : allowed) {
        text += std::string(name) + (name == *(allowed.end() - 1) ? "" : ", ");
      }
      throw ConfigError(map[key].location(), text);
    }
  }
}

const ConfigValue &listOf(const ConfigValue &root, const char *key) {
  const ConfigValue &list = root[key];
  if (!list.isNull() && list.kind() != ConfigValue::Kind::List) {
    throw ConfigError(list.location(), std::string(key) + " is a list, found " + std::string(list.kindName()));
  }
  return list;
}

/// Capacities of the arrays of a type: a list in the order of the arrays, or a map by array name
std::vector<uint32_t> capacitiesOf(const ConfigValue &value, const RecordInfo &info, const std::string &what) {
  std::vector<uint32_t> capacities;
  if (value.isNull()) {
    return capacities;
  }
  if (value.kind() == ConfigValue::Kind::List) {
    if (value.size() != info.dims) {
      throw ConfigError(value.location(), what + ": " + std::string(info.type) + " has " + std::to_string(info.dims) +
                                              " arrays, " + std::to_string(value.size()) + " capacities given");
    }
    for (size_t k = 0; k < value.size(); ++k) {
      capacities.push_back(uint32_t(value[k].asUnsigned(UINT32_MAX)));
    }
    return capacities;
  }
  if (value.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(value.location(), what + ": capacities are a list or a map by array name, found " +
                                            std::string(value.kindName()));
  }
  capacities.assign(info.dims, 0);
  for (const std::string &key : value.keys()) {
    const auto name = std::find(info.dimName.begin(), info.dimName.begin() + info.dims, key);
    if (name == info.dimName.begin() + info.dims) {
      std::string names;
      for (uint32_t k = 0; k < info.dims; ++k) {
        names += (k == 0 ? "" : ", ") + std::string(info.dimName[k]);
      }
      throw ConfigError(value[key].location(), what + ": " + std::string(info.type) + " has no array " + key +
                                                   (info.dims > 0 ? ", only " + names : std::string()));
    }
    capacities[size_t(name - info.dimName.begin())] = uint32_t(value[key].asUnsigned(UINT32_MAX));
  }
  for (uint32_t k = 0; k < info.dims; ++k) {
    if (capacities[k] == 0) {
      throw ConfigError(value.location(), what + ": no capacity for the array " + std::string(info.dimName[k]));
    }
  }
  return capacities;
}

/// Runs f and gives its errors the location of the entry
template <typename F> void at(const ConfigValue &entry, F &&f) {
  try {
    f();
  } catch (const ConfigError &) {
    throw;
  } catch (const std::invalid_argument &e) {
    throw ConfigError(entry.location(), e.what());
  }
}

} // namespace

void Engine::configure(const ConfigValue &config) {
  checkKeys(
      config,
      {"$schema", "vars", "logging", "shm", "duckdb", "threads", "latency", "tables", "symbols", "messages", "nodes"},
      "the config");

  // shm: true, or a map {dir: /dev/shm}
  const ConfigValue &shm = config["shm"];
  if (shm.kind() == ConfigValue::Kind::Map || (!shm.isNull() && shm.asBool())) {
    std::string dir;
    if (shm.kind() == ConfigValue::Kind::Map) {
      checkKeys(shm, {"dir"}, "shm");
      dir = shm.has("dir") ? shm["dir"].asString() : std::string();
    }
    try {
      shareMemory(dir);
    } catch (const std::exception &e) {
      throw ConfigError(shm.location(), e.what());
    }
  }

  // duckdb: {setup: [SQL]}, before the tables, which a statement may read (a sql table reads what it made)
  const ConfigValue &duckdb = config["duckdb"];
  if (!duckdb.isNull()) {
    checkKeys(duckdb, {"setup"}, "duckdb");
    const ConfigValue &setup = listOf(duckdb, "setup");
    for (size_t i = 0; i < setup.size(); ++i) {
      const ConfigValue &statement = setup[i];
      try {
        execute(statement.asString(), configDir(statement));
      } catch (const ConfigError &) {
        throw;
      } catch (const std::exception &e) {
        throw ConfigError(statement.location(), "duckdb: setup: " + std::string(e.what()));
      }
    }
  }

  const ConfigValue &tables = listOf(config, "tables");
  for (size_t i = 0; i < tables.size(); ++i) {
    loadTable(tables[i]);
  }

  const ConfigValue &symbols = listOf(config, "symbols");
  for (size_t i = 0; i < symbols.size(); ++i) {
    const ConfigValue &entry = symbols[i];
    checkKeys(entry, {"type", "capacity", "maxDims", "version", "table"}, "a symbol table");
    const std::string &type = entry.at("type").asString();
    const uint32_t version = entry.has("version") ? uint32_t(entry["version"].asUnsigned(UINT32_MAX)) : 0;
    const RecordInfo *info = version == 0 ? _registry.symbol(type) : _registry.symbol(type, version);
    if (info == nullptr) {
      throw ConfigError(entry["type"].location(), version == 0 || _registry.symbol(type) == nullptr
                                                      ? "unknown symbol type " + type
                                                      : "symbol type " + type + " has no version " +
                                                            std::to_string(version));
    }
    const std::vector<uint32_t> maxDims = capacitiesOf(entry["maxDims"], *info, "maxDims of " + type);
    SymbolStore *store = nullptr;
    at(entry, [&] { store = &addSymbolTable(type, entry.at("capacity").asUnsigned(), maxDims, version); });
    if (entry.has("table")) {
      // Its symbols: a row each
      const ConfigValue &name = entry["table"];
      at(name, [&] { addSymbols(*store, table(name.asString()), &symbolTables()); });
    }
  }

  const ConfigValue &messages = listOf(config, "messages");
  for (size_t i = 0; i < messages.size(); ++i) {
    const ConfigValue &entry = messages[i];
    checkKeys(entry, {"name", "type", "capacity", "version", "symbols"}, "a message");
    const std::string &name = entry.at("name").asString();
    const std::string &type = entry.at("type").asString();
    const uint32_t version = entry.has("version") ? uint32_t(entry["version"].asUnsigned(UINT32_MAX)) : 0;
    const RecordInfo *info = version == 0 ? _registry.message(type) : _registry.message(type, version);
    if (info == nullptr) {
      throw ConfigError(entry["type"].location(), version == 0 || _registry.message(type) == nullptr
                                                      ? "message " + name + " has an unknown type " + type
                                                      : "message " + name + ": type " + type + " has no version " +
                                                            std::to_string(version));
    }
    const std::vector<uint32_t> capacities = capacitiesOf(entry["capacity"], *info, "capacity of " + name);
    at(entry, [&] { addMessage(name, type, capacities, version); });
    if (entry.has("symbols")) {
      // The symbol type of the message, or none: checked at the start with its publishers and subscribers
      const std::string &symbolType = entry["symbols"].asString();
      MsgSymbols symbols = MsgSymbols::none();
      if (symbolType != "none") {
        const RecordInfo *symbolInfo = _registry.symbol(symbolType);
        if (symbolInfo == nullptr) {
          throw ConfigError(entry["symbols"].location(), "unknown symbol type " + symbolType);
        }
        symbols = MsgSymbols::of(*symbolInfo);
      }
      addReader(nullptr, name, symbols);
    }
  }

  readThreads(listOf(config, "threads"));
  const ConfigValue &latency = config["latency"];
  if (!latency.isNull()) {
    // {interval: 10s, thread: latency, message: Latency}
    checkKeys(latency, {"interval", "thread", "message", "startOffset", "bucketSize", "bucketCount"}, "latency");
    LatencyConfig options;
    if (latency.has("interval")) {
      options.interval = latency["interval"].asDuration();
      if (options.interval < std::chrono::milliseconds(1)) {
        throw ConfigError(latency["interval"].location(), "interval: 1ms at least");
      }
    }
    if (latency.has("thread")) {
      const ConfigValue &thread = latency["thread"];
      options.thread =
          thread.kind() == ConfigValue::Kind::Int ? std::to_string(thread.asUnsigned()) : thread.asString();
    }
    if (latency.has("message")) {
      options.message = latency["message"].asString();
    }
    readLatencyBuckets(latency, options.buckets);
    at(latency, [&] { setLatencyConfig(std::move(options)); });
  }
  const ConfigValue &nodes = listOf(config, "nodes");
  for (size_t i = 0; i < nodes.size(); ++i) {
    addNode(nodes[i]);
  }
  addLatencyMonitor(); // here, so that a thread of the threads section can be its own
  if (!_threadLocations.empty()) {
    const auto &[name, location] = *_threadLocations.begin();
    throw ConfigError(location, "no node runs on thread " + name + ": give a node thread: " + name);
  }
}

void Engine::readThreads(const ConfigValue &threads) {
  for (size_t i = 0; i < threads.size(); ++i) {
    const ConfigValue &entry = threads[i];
    checkKeys(entry, {"name", "io", "cpu", "interval", "spin"}, "a thread");
    const ConfigValue &name = entry.at("name");
    const std::string text =
        name.kind() == ConfigValue::Kind::Int ? std::to_string(name.asUnsigned()) : name.asString();
    if (text.empty()) {
      throw ConfigError(name.location(), "a thread name can't be empty");
    }
    if (_threadOptions.contains(text)) {
      throw ConfigError(name.location(), "two threads are named " + text);
    }
    ThreadOptions options;
    if (entry.has("io")) {
      const ConfigValue &io = entry["io"];
      if (io.asString() == "busy") {
        options.mode = ThreadMode::Busy;
      } else if (io.asString() != "libuv") {
        throw ConfigError(io.location(), "io: libuv (waits for its events) or busy (never waits, a core of its own)");
      }
    }
    if (entry.has("cpu")) {
      options.cpu = int(entry["cpu"].asUnsigned(4096));
    }
    if (entry.has("interval")) {
      const ConfigValue &interval = entry["interval"];
      options.interval = interval.asDuration();
      const bool busy = options.mode == ThreadMode::Busy;
      if (options.interval < (busy ? util::NanoDuration::zero() : util::NanoDuration(std::chrono::milliseconds(1)))) {
        throw ConfigError(interval.location(), busy ? "interval: 0 (the loop in every round) or more"
                                                    : "interval: 1ms at least, the timer of libuv counts milliseconds");
      }
    }
    if (entry.has("spin")) {
      const ConfigValue &spin = entry["spin"];
      if (options.mode == ThreadMode::Busy) {
        throw ConfigError(spin.location(), "spin: only for io: libuv, a busy thread never sleeps");
      }
      options.spin = spin.asDuration();
      if (options.spin < util::NanoDuration::zero()) {
        throw ConfigError(spin.location(), "spin: 0 (sleep at once) or more");
      }
    }
    at(entry, [&] { setThreadOptions(text, options); });
    _threadLocations.emplace(text, entry.location());
  }
}

} // namespace native::engine
