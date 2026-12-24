// The HTTP plugin of the engine's symbol tables: Symbols (their capacities, their symbols, and the IDs of symbols)

#include "HttpJson.hpp"
#include "native/engine/Engine.hpp"
#include "native/engine/HttpServerNode.hpp"
#include "native/engine/Log.hpp"
#include "native/engine/Registry.hpp"
#include "native/engine/Symbol.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace native::engine {

namespace {

using httpjson::appendString;

/// What a key whose fields end at `end` fills of a symbol type: the struct of the least detailed level that holds them,
/// never above the type that tells symbols apart
uint32_t levelSize(const RecordInfo &info, uint32_t end) {
  uint32_t size = info.size;
  for (const RecordInfo *level = &info; level != nullptr && level->size >= end; level = level->parent) {
    size = level->size;
    if (level->id == info.identity) {
      break;
    }
  }
  return size;
}
using httpjson::sendError;

enum Operation : uint32_t { Info = 1, List = 2, Get = 4, Find = 8, Create = 16 };

/** Params: symbols (a symbol type, or a list of them: the tables it serves), operations (what it answers: info, list,
 * get, find, create; all but create by default), maxList (the most symbols of an answer, 1000).
 *
 * info:   GET {path} gives the tables, GET {path}/{type} one of them: {"type", "version", "parents", "identity",
 *         "size", "capacity", "arrays": {name: capacity}}.
 * list:   GET {path}/{type}/symbols?from=0&limit=100: {"size", "symbols": [{"id", "symbol"}...], "next"}, next only
 *         when more follow.
 * get:    GET {path}/{type}/symbols/{name} (findSymbolText(): a name, else an ID), GET {path}/{type}/ids/{id}:
 *         {"id", "symbol"}, 404 for none.
 * find:   POST {path}/{type}/find with the JSON of a symbol: {"id"}, 404 for none; with an array of them: an array of
 *         {"id"}, null for one that is not there.
 * create: POST {path}/{type}/symbols with the JSON of a symbol, or an array: {"id", "created"} for each, the ID of the
 *         symbol equal to it, added if there is none (its arrays too, up to the capacities of the table). 507 when
 *         the table has no room for all of them: then none is added. The levels whose fields the JSON names are
 *         filled, once, like getIndex() at that level: a symbol given by its name only leaves the levels below to
 *         fill, and one that is there gets the levels it didn't have filled.
 *
 * The tables are read and written from any thread (SymbolStore): every thread of the server answers.
 */
class Symbols : public HttpPlugin {
public:
  Symbols(HttpServerNode &node, const ConfigValue &entry)
      : _log(node.logger()), _tables(&node.engine().symbolTables()) {
    if (!entry.has("symbols")) {
      throw ConfigError(entry.location(), "Symbols needs symbols: the symbol types whose tables it serves");
    }
    forEach(entry["symbols"], [&](const ConfigValue &type) { addType(node.engine(), type); });
    if (entry.has("operations")) {
      _operations = 0;
      forEach(entry["operations"], [&](const ConfigValue &value) { _operations |= operationOf(value); });
    }
    if (entry.has("maxList")) {
      _maxList = entry["maxList"].asUnsigned(UINT32_MAX);
      if (_maxList == 0) {
        throw ConfigError(entry["maxList"].location(), "maxList is at least 1");
      }
    }
  }

  void setup(http::ServerPlugin &router, size_t) override {
    const Future<void> resolved = Promise<void>::Resolve(router.getLoop());
    using Connection = std::shared_ptr<http::ServerConnection>;
    if ((_operations & Info) != 0) {
      router.get("/", [this, resolved](Connection connection) -> Future<void> {
        std::string body = "[";
        for (const Type &type : _types) {
          body += body.size() > 1 ? "," : "";
          appendInfo(body, type);
        }
        httpjson::send(*connection, 200, body + "]\n");
        return resolved;
      });
      router.get("/:type", [this, resolved](Connection connection) -> Future<void> {
        if (const Type *type = typeOf(*connection)) {
          std::string body;
          appendInfo(body, *type);
          httpjson::send(*connection, 200, body + "\n");
        }
        return resolved;
      });
    }
    if ((_operations & List) != 0) {
      router.get("/:type/symbols", [this, resolved](Connection connection) -> Future<void> {
        if (const Type *type = typeOf(*connection)) {
          list(*connection, *type);
        }
        return resolved;
      });
    }
    if ((_operations & Get) != 0) {
      router.get("/:type/symbols/:symbol", [this, resolved](Connection connection) -> Future<void> {
        if (const Type *type = typeOf(*connection)) {
          const std::string text = pathValue(*connection, "symbol");
          sendSymbol(*connection, *type, findSymbolText(*type->store, text), text);
        }
        return resolved;
      });
      router.get("/:type/ids/:id", [this, resolved](Connection connection) -> Future<void> {
        if (const Type *type = typeOf(*connection)) {
          const std::string text = pathValue(*connection, "id");
          SymbolId id = UndefinedSymbol;
          const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), id);
          if (error != std::errc() || end != text.data() + text.size() || text.empty()) {
            id = UndefinedSymbol;
          }
          sendSymbol(*connection, *type, id, text);
        }
        return resolved;
      });
    }
    if ((_operations & Find) != 0) {
      router.post("/:type/find", [this, resolved](Connection connection) -> Future<void> {
        if (const Type *type = typeOf(*connection)) {
          findOrCreate(*connection, *type, false);
        }
        return resolved;
      });
    }
    if ((_operations & Create) != 0) {
      router.post("/:type/symbols", [this, resolved](Connection connection) -> Future<void> {
        if (const Type *type = typeOf(*connection)) {
          findOrCreate(*connection, *type, true);
        }
        return resolved;
      });
    }
  }

private:
  struct Type {
    std::string name; // of the path: the symbol type
    SymbolStore *store;
    std::array<uint32_t, MaxDims> maxDims{};
  };

  template <typename F> static void forEach(const ConfigValue &value, F &&f) {
    if (value.kind() == ConfigValue::Kind::List) {
      for (size_t i = 0; i < value.size(); ++i) {
        f(value[i]);
      }
    } else {
      f(value);
    }
  }

  void addType(Engine &engine, const ConfigValue &value) {
    const std::string &name = value.asString();
    const RecordInfo *info = engine.registry().symbol(name);
    if (info == nullptr) {
      throw ConfigError(value.location(), "unknown symbol type " + name);
    }
    SymbolStore *store = engine.findSymbolStore(info->id);
    if (store == nullptr) {
      throw ConfigError(value.location(), "no symbol table " + name + ": add it to the symbols of the config");
    }
    if (store->info().fields == nullptr) {
      throw ConfigError(value.location(), "the symbol type " + name + " has no NN_FIELDS: its symbols have no JSON");
    }
    for (const Type &type : _types) {
      if (type.store == store) {
        throw ConfigError(value.location(), "the symbol type " + name + " is there twice");
      }
    }
    Type &type = _types.emplace_back(Type{name, store, {}});
    for (uint32_t k = 0; k < store->info().dims; ++k) {
      type.maxDims[k] = store->maxDim(k);
    }
  }

  static uint32_t operationOf(const ConfigValue &value) {
    const std::string &name = value.asString();
    for (const auto &[text, operation] : {std::pair{"info", Info}, std::pair{"list", List}, std::pair{"get", Get},
                                          std::pair{"find", Find}, std::pair{"create", Create}}) {
      if (name == text) {
        return operation;
      }
    }
    throw ConfigError(value.location(), "unknown operation " + name + ": info, list, get, find or create");
  }

  static std::string pathValue(http::ServerConnection &connection, std::string_view name) {
    const UriTemplateValue *value = connection.getRequest().getUriTemplateValues().find(name);
    return value == nullptr ? std::string() : http::decodeUrl(value->getString(), false);
  }

  /// The table of the path; nullptr after a 404
  const Type *typeOf(http::ServerConnection &connection) const {
    const std::string name = pathValue(connection, "type");
    for (const Type &type : _types) {
      if (type.name == name) {
        return &type;
      }
    }
    sendError(connection, 404, "no symbol table " + name + " here");
    return nullptr;
  }

  static void appendInfo(std::string &out, const Type &type) {
    const SymbolStore &store = *type.store;
    const RecordInfo &info = store.info();
    out += "{\"type\":";
    appendString(out, info.type);
    out += ",\"version\":" + std::to_string(info.version) + ",\"parents\":[";
    for (const RecordInfo *parent = info.parent; parent != nullptr; parent = parent->parent) {
      out += parent == info.parent ? "" : ",";
      appendString(out, parent->type);
    }
    out += "],\"identity\":";
    appendString(out, symbolLevel(info, info.identity)->type);
    out += ",\"size\":" + std::to_string(store.size()) + ",\"capacity\":" + std::to_string(store.capacity()) +
           ",\"arrays\":{";
    for (uint32_t k = 0; k < info.dims; ++k) {
      out += k == 0 ? "" : ",";
      appendString(out, info.dimName[k]);
      out += ":" + std::to_string(store.maxDim(k));
    }
    out += "}}";
  }

  /// The fields filled, the others 0, and the arrays: the first getIndex() of a level, on a node's thread, may write
  /// its fields meanwhile. buffer: for the copy.
  void appendSymbol(std::string &out, const SymbolStore &store, SymbolId id, std::vector<uint64_t> &buffer) const {
    const RecordInfo &info = store.info();
    const void *slot = store.slot(id);
    uint32_t counts[MaxDims];
    for (uint32_t k = 0; k < info.dims; ++k) {
      counts[k] = dimsOf(info, slot)[k].count;
    }
    buffer.resize((requiredSize(info, counts) + 7) / 8); // aligned to 8, as convertRecord needs
    convertRecord(store.filled(id), info, slot, buffer.data());
    out += "{\"id\":" + std::to_string(id) + ",\"symbol\":";
    out += toJson(info, buffer.data(), _tables);
    out += '}';
  }

  static bool unsignedValue(const std::string &query, std::string_view name, uint64_t &value) {
    std::string text;
    if (!httpjson::queryValue(query, name, text)) {
      return true;
    }
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc() && end == text.data() + text.size() && !text.empty();
  }

  void list(http::ServerConnection &connection, const Type &type) const {
    const std::string query = connection.getRequest().url().query();
    uint64_t from = 0;
    uint64_t limit = _maxList;
    if (!unsignedValue(query, "from", from) || !unsignedValue(query, "limit", limit)) {
      sendError(connection, 400, "from and limit are numbers");
      return;
    }
    const SymbolStore &store = *type.store;
    const uint64_t size = store.size(); // the symbols below it are written
    const uint64_t begin = std::min(from, size);
    const uint64_t end = begin + std::min({limit, _maxList, size - begin});
    std::string body = "{\"size\":" + std::to_string(size) + ",\"symbols\":[";
    std::vector<uint64_t> buffer;
    for (SymbolId id = begin; id < end; ++id) {
      body += id == begin ? "" : ",";
      appendSymbol(body, store, id, buffer);
    }
    body += ']';
    if (end < size) {
      body += ",\"next\":" + std::to_string(end);
    }
    httpjson::send(connection, 200, body + "}\n");
  }

  void sendSymbol(http::ServerConnection &connection, const Type &type, SymbolId id, const std::string &text) const {
    if (id >= type.store->size()) {
      sendError(connection, 404, "no symbol " + text + " in " + type.name);
      return;
    }
    std::string body;
    std::vector<uint64_t> buffer;
    appendSymbol(body, *type.store, id, buffer);
    httpjson::send(connection, 200, body + "\n");
  }

  void findOrCreate(http::ServerConnection &connection, const Type &type, bool create) const {
    SymbolStore &store = *type.store;
    const RecordInfo &info = store.info();
    std::vector<std::string> items;
    bool isArray = false;
    if (!httpjson::jsonItems(connection.getRequest().getBody(), items, isArray)) {
      sendError(connection, 400, "the body is the JSON of a symbol, or an array of them");
      return;
    }
    // Every symbol is read before any is added
    std::vector<RecordBuffer> symbols;
    std::vector<uint32_t> levels; // levelSize() of each: what it fills
    symbols.reserve(items.size());
    levels.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
      try {
        const uint32_t end = fromJson(info, items[i], symbols.emplace_back(info, type.maxDims.data()).data(), _tables);
        levels.push_back(levelSize(info, end));
      } catch (const std::invalid_argument &error) {
        sendError(connection, 400, (isArray ? "[" + std::to_string(i) + "] " : std::string()) + error.what());
        return;
      }
    }
    std::vector<SymbolId> ids;
    ids.reserve(symbols.size());
    std::unordered_multimap<uint64_t, size_t> added; // the new symbols by hash: one given twice is added once
    for (size_t i = 0; i < symbols.size(); ++i) {
      const void *symbol = symbols[i].data();
      const uint64_t hash = info.symbolHash(symbol);
      ids.push_back(store.find(symbol, hash, info.symbolEqual));
      if (ids.back() == UndefinedSymbol) {
        const auto [first, last] = added.equal_range(hash);
        if (std::none_of(first, last,
                         [&](const auto &other) { return info.symbolEqual(symbols[other.second].data(), symbol); })) {
          added.emplace(hash, i);
        }
      }
    }
    const uint64_t missing = added.size();
    std::vector<bool> created(ids.size(), false);
    if (create) {
      // Other threads may add symbols meanwhile: then the last ones may find no room
      if (missing > store.capacity() - store.size()) {
        sendError(connection, 507,
                  "the symbol table " + type.name + " has room for " + std::to_string(store.capacity() - store.size()) +
                      " symbols, not " + std::to_string(missing));
        return;
      }
      std::vector<uint64_t> key((info.size + 7) / 8);
      for (size_t i = 0; i < ids.size(); ++i) {
        // Also a symbol that is there, or that another thread added meanwhile: the levels it names, once
        const uint64_t before = store.size();
        ids[i] = store.internRecord(symbols[i].data(), levels[i], key.data());
        if (ids[i] == UndefinedSymbol) {
          sendError(connection, 507, "the symbol table " + type.name + " is full");
          return;
        }
        created[i] = ids[i] >= before;
        if (created[i]) {
          const http::Principal *user = connection.getRequest().getPrincipal();
          NN_LOG_INFO(_log, "{} added the symbol {} to {}, ID {}", user != nullptr ? user->name : "a request",
                      symbolName(info, store.slot(ids[i])), type.name, ids[i]);
        }
      }
    }
    if (!isArray && ids[0] == UndefinedSymbol) {
      sendError(connection, 404, "no such symbol in " + type.name);
      return;
    }
    std::string body = isArray ? "[" : "";
    for (size_t i = 0; i < ids.size(); ++i) {
      body += i == 0 ? "" : ",";
      body += ids[i] == UndefinedSymbol ? std::string("{\"id\":null") : "{\"id\":" + std::to_string(ids[i]);
      body += create ? (created[i] ? ",\"created\":true}" : ",\"created\":false}") : "}";
    }
    httpjson::send(connection, 200, body + (isArray ? "]\n" : "\n"));
  }

  log::Logger *_log;
  std::vector<Type> _types;
  const SymbolTables *_tables; // for the SymbolRef fields of the symbols
  uint32_t _operations = Info | List | Get | Find;
  uint64_t _maxList = 1000;
};

} // namespace

std::unique_ptr<HttpPlugin> createSymbols(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<Symbols>(node, entry);
}

} // namespace native::engine
