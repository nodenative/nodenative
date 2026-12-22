// The HTTP plugin of the tables of the engine: Table, which runs only the queries of the config

#include "HttpJson.hpp"
#include "native/engine/HttpServerNode.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/worker.hpp"
#include "native/worker.ipp"

#include <cmath>
#include <map>
#include <unordered_map>

namespace native::engine {

namespace {

using httpjson::sendError;

/// A row as a JSON object: a key for each of the columns
void appendRow(std::string &out, const Table &table, size_t row, const std::vector<size_t> &columns) {
  out += '{';
  for (size_t i = 0; i < columns.size(); ++i) {
    const size_t column = columns[i];
    if (i > 0) {
      out += ',';
    }
    httpjson::appendString(out, table.columns()[column].name);
    out += ':';
    if (table.null(row, column)) {
      out += "null";
      continue;
    }
    switch (table.columns()[column].type) {
    case ColumnType::Bool:
    case ColumnType::Int:
    case ColumnType::UInt:
      out += table.toText(row, column);
      break;
    case ColumnType::Float:
      out += std::isfinite(table.number(row, column)) ? table.toText(row, column) : "null";
      break;
    case ColumnType::String:
    case ColumnType::Timestamp:
    case ColumnType::Duration:
      httpjson::appendString(out, table.toText(row, column));
      break;
    }
  }
  out += '}';
}

std::vector<size_t> allColumns(const Table &table) {
  std::vector<size_t> columns(table.columns().size());
  for (size_t i = 0; i < columns.size(); ++i) {
    columns[i] = i;
  }
  return columns;
}

/// The parameters of a request joined, as a key of the index
constexpr char KeySeparator = '\x1f';

/** Params: queries, a map of names to the queries it runs (the request names one, it never gives SQL):
 *
 *   venues: venues                                  # every row of the table venues
 *   venue: {table: venues, key: [code], columns: [code, name]}   # the rows whose key columns have the values of the
 *                                                   # request's parameters: GET {path}/venue?code=XNYS
 *   fees: {sql: "SELECT * FROM fees WHERE venue = $1 AND tier = $2", params: [venue, tier]}   # DuckDB
 *
 * GET {path}/{name}: a JSON array of objects, a key for each column. The answers of a table are made at the start, so
 * a request costs a lookup. SQL runs on the thread pool, one query at a time, with the parameters of the request as
 * the values of $1, $2...: values, never SQL. 400 without a parameter, or for a value the query refuses; 404 for a
 * name that isn't in queries.
 */
class TablePlugin : public HttpPlugin {
public:
  TablePlugin(HttpServerNode &node, const ConfigValue &entry) : _engine(node.engine()) {
    const ConfigValue &queries = entry.has("queries") ? entry["queries"] : ConfigValue();
    if (queries.kind() != ConfigValue::Kind::Map || queries.size() == 0) {
      throw ConfigError(entry.location(), "Table needs queries: a map of names to a table, {table, key, columns} or "
                                          "{sql, params}");
    }
    for (const std::string &name : queries.keys()) {
      const ConfigValue &query = queries[name];
      Query result;
      if (query.kind() == ConfigValue::Kind::String) {
        prepareTable(result, query, nullptr, nullptr);
      } else if (query.kind() == ConfigValue::Kind::Map && query.has("table")) {
        for (const std::string &key : query.keys()) {
          if (key != "table" && key != "key" && key != "columns") {
            throw ConfigError(query[key].location(), "unknown key " + key +
                                                         " in a query of a table: table, key, "
                                                         "columns");
          }
        }
        prepareTable(result, query["table"], query.has("key") ? &query["key"] : nullptr,
                     query.has("columns") ? &query["columns"] : nullptr);
      } else if (query.kind() == ConfigValue::Kind::Map && query.has("sql")) {
        for (const std::string &key : query.keys()) {
          if (key != "sql" && key != "params") {
            throw ConfigError(query[key].location(), "unknown key " + key + " in a query of SQL: sql, params");
          }
        }
        if (_engine.registry().tableDatabase() == nullptr) {
          throw ConfigError(query["sql"].location(), "sql needs nodenative built with DuckDB (-DNNATIVE_DUCKDB=ON)");
        }
        result.sql = query["sql"].asString();
        result.dir = configDir(query["sql"]);
        result.params = names(query.has("params") ? &query["params"] : nullptr);
      } else {
        throw ConfigError(query.location(), "a query is a table, {table, key, columns} or {sql, params}");
      }
      _queries.emplace(name, std::move(result));
    }
  }

  void setup(http::ServerPlugin &router, size_t) override {
    std::shared_ptr<Loop> loop = router.getLoop();
    auto resolved = std::make_shared<Future<void>>(Promise<void>::Resolve(loop));
    router.get("/:name", [this, loop, resolved](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      const UriTemplateValue *value = connection->getRequest().getUriTemplateValues().find("name");
      const std::string name = value == nullptr ? std::string() : http::decodeUrl(value->getString(), false);
      const auto found = _queries.find(name);
      if (found == _queries.end()) {
        sendError(*connection, 404, "no query " + name + " here");
        return *resolved;
      }
      const Query &query = found->second;
      std::vector<std::string> values(query.params.size());
      const std::string requestQuery = connection->getRequest().url().query();
      for (size_t i = 0; i < query.params.size(); ++i) {
        if (!httpjson::queryValue(requestQuery, query.params[i], values[i])) {
          sendError(*connection, 400, "the query " + name + " needs the parameter " + query.params[i]);
          return *resolved;
        }
      }
      if (query.sql.empty()) {
        std::string key;
        for (const std::string &part : values) {
          key += part + KeySeparator;
        }
        const auto rows = query.answers.find(key);
        httpjson::send(*connection, 200, rows == query.answers.end() ? std::string("[]\n") : rows->second);
        return *resolved;
      }
      return worker(loop,
                    [engine = &_engine, sql = query.sql, dir = query.dir, values = std::move(values)]() {
                      Answer answer;
                      try {
                        const Table table = engine->query(sql, dir, values);
                        const std::vector<size_t> columns = allColumns(table);
                        answer.body = "[";
                        for (size_t row = 0; row < table.size(); ++row) {
                          if (row > 0) {
                            answer.body += ',';
                          }
                          appendRow(answer.body, table, row, columns);
                        }
                        answer.body += "]\n";
                      } catch (const std::exception &error) {
                        answer.ok = false;
                        answer.body = error.what();
                      }
                      return answer;
                    })
          .then([connection](Answer answer) {
            if (answer.ok) {
              httpjson::send(*connection, 200, std::move(answer.body));
            } else {
              sendError(*connection, 400, answer.body);
            }
          });
    });
  }

private:
  struct Query {
    std::vector<std::string> params; // of the request: the key columns, or the values of $1, $2...
    // A table: the answer of each key, made at the start
    std::unordered_map<std::string, std::string> answers;
    // SQL
    std::string sql;
    std::string dir;
  };
  struct Answer {
    bool ok = true;
    std::string body;
  };

  static std::vector<std::string> names(const ConfigValue *list) {
    std::vector<std::string> result;
    if (list == nullptr) {
      return result;
    }
    if (list->kind() != ConfigValue::Kind::List) {
      result.push_back(list->asString());
      return result;
    }
    for (size_t i = 0; i < list->size(); ++i) {
      result.push_back((*list)[i].asString());
    }
    return result;
  }

  /// Makes the answer of each key
  void prepareTable(Query &query, const ConfigValue &name, const ConfigValue *keyList, const ConfigValue *columnList) {
    const Table *table = _engine.findTable(name.asString());
    if (table == nullptr) {
      throw ConfigError(name.location(), "no table " + name.asString() + ": add it to tables");
    }
    const auto columnsOf = [table](const ConfigValue *list) {
      std::vector<size_t> columns;
      for (const std::string &column : names(list)) {
        const int index = table->find(column);
        if (index < 0) {
          throw ConfigError(list->location(), "the table " + table->name() + " has no column " + column);
        }
        columns.push_back(size_t(index));
      }
      return columns;
    };
    const std::vector<size_t> keys = columnsOf(keyList);
    const std::vector<size_t> columns = columnList != nullptr ? columnsOf(columnList) : allColumns(*table);
    query.params = names(keyList);
    for (size_t row = 0; row < table->size(); ++row) {
      std::string key;
      for (const size_t column : keys) {
        key += table->toText(row, column) + KeySeparator;
      }
      std::string &answer = query.answers[key];
      answer += answer.empty() ? '[' : ',';
      appendRow(answer, *table, row, columns);
    }
    for (auto &[key, answer] : query.answers) {
      answer += "]\n";
    }
    if (keys.empty() && query.answers.empty()) {
      query.answers[""] = "[]\n";
    }
  }

  Engine &_engine;
  std::map<std::string, Query, std::less<>> _queries;
};

} // namespace

std::unique_ptr<HttpPlugin> createTable(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<TablePlugin>(node, entry);
}

} // namespace native::engine
