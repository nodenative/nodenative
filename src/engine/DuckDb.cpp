// The tables in DuckDB, with -DNNATIVE_DUCKDB=ON: its C API, without the deprecated functions
#include "DuckDb.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace native::engine {

namespace duck {

std::string sqlQuoted(std::string_view text, char quote) {
  std::string out(1, quote);
  for (const char c : text) {
    out += c;
    if (c == quote) {
      out += c;
    }
  }
  return out + quote;
}

std::string_view sqlType(ColumnType type) {
  switch (type) {
  case ColumnType::Bool:
    return "BOOLEAN";
  case ColumnType::Int:
    return "BIGINT";
  case ColumnType::UInt:
    return "UBIGINT";
  case ColumnType::Float:
    return "DOUBLE";
  case ColumnType::String:
    return "VARCHAR";
  case ColumnType::Timestamp:
    return "TIMESTAMP_NS";
  case ColumnType::Duration:
    return "INTERVAL";
  }
  return "VARCHAR";
}

duckdb_type typeOf(ColumnType type) {
  switch (type) {
  case ColumnType::Bool:
    return DUCKDB_TYPE_BOOLEAN;
  case ColumnType::Int:
    return DUCKDB_TYPE_BIGINT;
  case ColumnType::UInt:
    return DUCKDB_TYPE_UBIGINT;
  case ColumnType::Float:
    return DUCKDB_TYPE_DOUBLE;
  case ColumnType::String:
    return DUCKDB_TYPE_VARCHAR;
  case ColumnType::Timestamp:
    return DUCKDB_TYPE_TIMESTAMP_NS;
  case ColumnType::Duration:
    return DUCKDB_TYPE_INTERVAL;
  }
  return DUCKDB_TYPE_VARCHAR;
}

duckdb_data_chunk createChunk(const Table &table) {
  const size_t columns = table.columns().size();
  std::vector<duckdb_logical_type> types(columns);
  for (size_t column = 0; column < columns; ++column) {
    types[column] = duckdb_create_logical_type(typeOf(table.columns()[column].type));
  }
  duckdb_data_chunk chunk = duckdb_create_data_chunk(types.data(), columns);
  for (duckdb_logical_type &type : types) {
    duckdb_destroy_logical_type(&type);
  }
  return chunk;
}

void appendRows(duckdb_appender appender, const Table &table, duckdb_data_chunk chunk) {
  const size_t capacity = duckdb_vector_size();
  for (size_t first = 0; first < table.size(); first += capacity) {
    const size_t rows = std::min(capacity, table.size() - first);
    duckdb_data_chunk_reset(chunk);
    for (size_t column = 0; column < table.columns().size(); ++column) {
      fillVector(table, column, first, rows, duckdb_data_chunk_get_vector(chunk, column));
    }
    duckdb_data_chunk_set_size(chunk, rows);
    if (duckdb_append_data_chunk(appender, chunk) == DuckDBError) {
      throw std::invalid_argument("table " + table.name() + ": " + appenderError(appender));
    }
  }
}

void fillVector(const Table &table, size_t column, size_t first, size_t rows, duckdb_vector vector) {
  void *out = duckdb_vector_get_data(vector);
  const std::span<const uint64_t> valid = table.validity(column);
  const auto has = [&](size_t row) { return valid.empty() || (valid[row / 64] >> (row % 64) & 1) != 0; };
  switch (table.columns()[column].type) {
  case ColumnType::Bool:
    std::memcpy(out, table.cells<bool>(column).data() + first, rows); // 0 or 1, as DuckDB's
    break;
  case ColumnType::Int:
  case ColumnType::Timestamp:
    std::memcpy(out, table.cells<int64_t>(column).data() + first * 8, rows * 8);
    break;
  case ColumnType::UInt:
    std::memcpy(out, table.cells<uint64_t>(column).data() + first * 8, rows * 8);
    break;
  case ColumnType::Float:
    std::memcpy(out, table.cells<double>(column).data() + first * 8, rows * 8);
    break;
  case ColumnType::String: {
    const ColumnCells<std::string_view> texts = table.cells<std::string_view>(column);
    for (size_t row = 0; row < rows; ++row) {
      if (!has(first + row)) {
        continue;
      }
      const std::string_view text = texts[first + row];
      if (duckdb_error_data error = duckdb_valid_utf8_check(text.data(), text.size()); error != nullptr) {
        const bool bad = duckdb_error_data_has_error(error);
        const std::string message = bad ? duckdb_error_data_message(error) : "";
        duckdb_destroy_error_data(&error);
        if (bad) {
          throw std::invalid_argument("table " + table.name() + ", row " + std::to_string(first + row + 1) +
                                      ", column " + table.columns()[column].name + ": " + message);
        }
      }
      duckdb_unsafe_vector_assign_string_element_len(vector, row, text.data(), text.size());
    }
    break;
  }
  case ColumnType::Duration: {
    const ColumnCells<int64_t> nanos = table.cells<int64_t>(column);
    auto *intervals = static_cast<duckdb_interval *>(out);
    for (size_t row = 0; row < rows; ++row) {
      intervals[row] = duckdb_interval{0, 0, nanos[first + row] / 1000};
    }
    break;
  }
  }
  if (!valid.empty()) {
    duckdb_vector_ensure_validity_writable(vector);
    uint64_t *validity = duckdb_vector_get_validity(vector);
    for (size_t row = 0; row < rows; ++row) {
      if (!has(first + row)) {
        duckdb_validity_set_row_invalid(validity, row);
      }
    }
  }
}

std::string appenderError(duckdb_appender appender) {
  duckdb_error_data error = duckdb_appender_error_data(appender);
  const std::string message = error != nullptr ? duckdb_error_data_message(error) : "can't append";
  duckdb_destroy_error_data(&error);
  return message;
}

} // namespace duck

namespace {

using duck::sqlQuoted;
using duck::sqlType;

constexpr int64_t NanosPerDay = 86400LL * 1000000000LL;

/// A column of a result: its type in DuckDB and in the table
struct ResultColumn {
  duckdb_type type;
  ColumnType column;
  duckdb_type internal = DUCKDB_TYPE_INVALID; // of a DECIMAL or an ENUM
  uint8_t scale = 0;                          // of a DECIMAL
  std::vector<std::string> dictionary;        // of an ENUM
};

bool columnOf(duckdb_logical_type logical, ResultColumn &column) {
  column.type = duckdb_get_type_id(logical);
  switch (column.type) {
  case DUCKDB_TYPE_BOOLEAN:
    column.column = ColumnType::Bool;
    return true;
  case DUCKDB_TYPE_TINYINT:
  case DUCKDB_TYPE_SMALLINT:
  case DUCKDB_TYPE_INTEGER:
  case DUCKDB_TYPE_BIGINT:
  case DUCKDB_TYPE_UTINYINT:
  case DUCKDB_TYPE_USMALLINT:
  case DUCKDB_TYPE_UINTEGER:
    column.column = ColumnType::Int;
    return true;
  case DUCKDB_TYPE_UBIGINT:
    column.column = ColumnType::UInt;
    return true;
  case DUCKDB_TYPE_FLOAT:
  case DUCKDB_TYPE_DOUBLE:
  case DUCKDB_TYPE_HUGEINT:
  case DUCKDB_TYPE_UHUGEINT:
    column.column = ColumnType::Float;
    return true;
  case DUCKDB_TYPE_DECIMAL:
    column.column = ColumnType::Float;
    column.internal = duckdb_decimal_internal_type(logical);
    column.scale = duckdb_decimal_scale(logical);
    return true;
  case DUCKDB_TYPE_VARCHAR:
    column.column = ColumnType::String;
    return true;
  case DUCKDB_TYPE_ENUM:
    column.column = ColumnType::String;
    column.internal = duckdb_enum_internal_type(logical);
    for (uint32_t i = 0; i < duckdb_enum_dictionary_size(logical); ++i) {
      char *value = duckdb_enum_dictionary_value(logical, i);
      column.dictionary.emplace_back(value);
      duckdb_free(value);
    }
    return true;
  case DUCKDB_TYPE_TIMESTAMP:
  case DUCKDB_TYPE_TIMESTAMP_S:
  case DUCKDB_TYPE_TIMESTAMP_MS:
  case DUCKDB_TYPE_TIMESTAMP_NS:
  case DUCKDB_TYPE_TIMESTAMP_TZ:
  case DUCKDB_TYPE_DATE:
    column.column = ColumnType::Timestamp;
    return true;
  case DUCKDB_TYPE_TIME:
  case DUCKDB_TYPE_INTERVAL:
    column.column = ColumnType::Duration;
    return true;
  default:
    return false;
  }
}

template <typename T> T load(const void *data, idx_t row) {
  T value;
  std::memcpy(&value, static_cast<const std::byte *>(data) + row * sizeof(T), sizeof(T));
  return value;
}

double hugeint(const void *data, idx_t row) {
  const auto value = load<duckdb_hugeint>(data, row);
  if (value.upper < 0) {
    // That of its opposite: upper * 2^64 + lower would cancel out once rounded (-1 is upper -1, lower 2^64 - 1)
    const uint64_t lower = ~value.lower + 1;
    const uint64_t upper = ~uint64_t(value.upper) + (lower == 0 ? 1 : 0);
    return -(double(upper) * 18446744073709551616.0 + double(lower));
  }
  return double(value.upper) * 18446744073709551616.0 + double(value.lower);
}

/// An integer of an internal type
int64_t integer(duckdb_type type, const void *data, idx_t row) {
  switch (type) {
  case DUCKDB_TYPE_TINYINT:
    return load<int8_t>(data, row);
  case DUCKDB_TYPE_SMALLINT:
    return load<int16_t>(data, row);
  case DUCKDB_TYPE_INTEGER:
    return load<int32_t>(data, row);
  case DUCKDB_TYPE_UTINYINT:
    return load<uint8_t>(data, row);
  case DUCKDB_TYPE_USMALLINT:
    return load<uint16_t>(data, row);
  case DUCKDB_TYPE_UINTEGER:
    return load<uint32_t>(data, row);
  default:
    return load<int64_t>(data, row);
  }
}

class DuckDbTables final : public TableDatabase {
public:
  DuckDbTables() {
    duckdb_config config;
    if (duckdb_create_config(&config) == DuckDBError) {
      throw std::runtime_error("DuckDB: no config");
    }
    // One thread: reference data is small, and a query runs at the start. Nothing downloaded.
    duckdb_set_config(config, "threads", "1");
    duckdb_set_config(config, "autoinstall_known_extensions", "false");
    duckdb_set_config(config, "autoload_known_extensions", "false");
    char *error = nullptr;
    const duckdb_state state = duckdb_open_ext(nullptr, &_database, config, &error);
    duckdb_destroy_config(&config);
    if (state == DuckDBError) {
      const std::string what = error != nullptr ? error : "can't open";
      duckdb_free(error);
      throw std::runtime_error("DuckDB: " + what);
    }
    if (duckdb_connect(_database, &_connection) == DuckDBError) {
      duckdb_close(&_database);
      throw std::runtime_error("DuckDB: can't connect");
    }
  }

  ~DuckDbTables() override {
    duckdb_disconnect(&_connection);
    duckdb_close(&_database);
  }

  void add(const Table &table) override {
    if (table.columns().empty()) {
      return; // DuckDB has no table without a column
    }
    std::string create = "CREATE OR REPLACE TABLE " + sqlQuoted(table.name(), '"') + " (";
    for (const Table::Column &column : table.columns()) {
      create += (&column == &table.columns().front() ? "" : ", ") + sqlQuoted(column.name, '"') + " " +
                std::string(sqlType(column.type));
    }
    run(create + ")");
    duckdb_appender appender = nullptr;
    const duckdb_state created = duckdb_appender_create(_connection, nullptr, table.name().c_str(), &appender);
    // Destroyed even when it failed
    std::unique_ptr<duckdb_appender, void (*)(duckdb_appender *)> guard(
        &appender, [](duckdb_appender *a) { duckdb_appender_destroy(a); });
    if (created == DuckDBError) {
      fail(appender, "table " + table.name());
    }
    // By chunks of columns: the cells of the types that DuckDB keeps as the table does are copied as they are
    duckdb_data_chunk chunk = duck::createChunk(table);
    std::unique_ptr<duckdb_data_chunk, void (*)(duckdb_data_chunk *)> chunkGuard(&chunk, &duckdb_destroy_data_chunk);
    duck::appendRows(appender, table, chunk);
    if (duckdb_appender_close(appender) == DuckDBError) {
      fail(appender, "table " + table.name());
    }
  }

  Table query(std::string_view sql, const std::string &dir, std::span<const std::string> params) override {
    run("SET file_search_path = " + sqlQuoted(dir, '\''));
    duckdb_result result;
    const std::string text(sql);
    if (params.empty()) {
      if (duckdb_query(_connection, text.c_str(), &result) == DuckDBError) {
        const std::string what = duckdb_result_error(&result);
        duckdb_destroy_result(&result);
        throw std::invalid_argument(what);
      }
    } else {
      duckdb_prepared_statement statement = nullptr;
      std::unique_ptr<duckdb_prepared_statement, void (*)(duckdb_prepared_statement *)> statementGuard(
          &statement, &duckdb_destroy_prepare);
      if (duckdb_prepare(_connection, text.c_str(), &statement) == DuckDBError) {
        throw std::invalid_argument(duckdb_prepare_error(statement));
      }
      if (duckdb_nparams(statement) != params.size()) {
        throw std::invalid_argument("the query has " + std::to_string(duckdb_nparams(statement)) + " parameters, and " +
                                    std::to_string(params.size()) + " values are given");
      }
      for (size_t i = 0; i < params.size(); ++i) {
        if (duckdb_bind_varchar_length(statement, idx_t(i + 1), params[i].data(), idx_t(params[i].size())) ==
            DuckDBError) {
          throw std::invalid_argument("can't bind the value of $" + std::to_string(i + 1));
        }
      }
      if (duckdb_execute_prepared(statement, &result) == DuckDBError) {
        const std::string what = duckdb_result_error(&result);
        duckdb_destroy_result(&result);
        throw std::invalid_argument(what);
      }
    }
    std::unique_ptr<duckdb_result, void (*)(duckdb_result *)> guard(&result, &duckdb_destroy_result);
    Table table;
    std::vector<ResultColumn> columns(duckdb_column_count(&result));
    for (idx_t i = 0; i < columns.size(); ++i) {
      const std::string name = duckdb_column_name(&result, i);
      duckdb_logical_type logical = duckdb_column_logical_type(&result, i);
      const bool known = columnOf(logical, columns[i]);
      duckdb_destroy_logical_type(&logical);
      if (!known) {
        throw std::invalid_argument("column " + name +
                                    " has a type that a table doesn't have (a list, a struct, a blob...): cast it, to "
                                    "VARCHAR for example");
      }
      if (table.find(name) >= 0) {
        throw std::invalid_argument("two columns " + name + " in the result: rename one (AS)");
      }
      table.addColumn(name, columns[i].column);
    }
    Scratch scratch;
    for (;;) {
      duckdb_data_chunk chunk = duckdb_fetch_chunk(result);
      if (chunk == nullptr) {
        break;
      }
      std::unique_ptr<duckdb_data_chunk, void (*)(duckdb_data_chunk *)> chunkGuard(&chunk, &duckdb_destroy_data_chunk);
      const idx_t rows = duckdb_data_chunk_get_size(chunk);
      const size_t first = table.addRows(rows);
      for (idx_t i = 0; i < columns.size(); ++i) {
        setColumn(table, first, i, columns[i], duckdb_data_chunk_get_vector(chunk, i), rows, scratch);
      }
    }
    return table;
  }

  void execute(std::string_view sql, const std::string &dir) override {
    run("SET file_search_path = " + sqlQuoted(dir, '\''));
    run(std::string(sql));
  }

private:
  void run(const std::string &sql) {
    duckdb_result result;
    if (duckdb_query(_connection, sql.c_str(), &result) == DuckDBError) {
      const std::string what = duckdb_result_error(&result);
      duckdb_destroy_result(&result);
      throw std::invalid_argument(what);
    }
    duckdb_destroy_result(&result);
  }

  [[noreturn]] static void fail(duckdb_appender appender, const std::string &what) {
    throw std::invalid_argument(what + ": " + duck::appenderError(appender));
  }

  /// What the cells of a chunk become before they go into the table, when DuckDB doesn't keep them as the table does
  struct Scratch {
    std::vector<int64_t> integers;
    std::vector<double> numbers;
    std::vector<std::string_view> texts;
  };

  /// The cells of a column of a chunk, into the table from the row first: as they are when DuckDB keeps them as the
  /// table does (BOOLEAN, BIGINT, UBIGINT, DOUBLE, TIMESTAMP_NS), else converted. A null cell is not read: DuckDB
  /// leaves anything in it.
  static void setColumn(Table &table,
                        size_t first,
                        size_t index,
                        const ResultColumn &column,
                        duckdb_vector vector,
                        idx_t rows,
                        Scratch &scratch) {
    void *data = duckdb_vector_get_data(vector);
    uint64_t *valid = duckdb_vector_get_validity(vector); // nullptr: no null
    const auto has = [valid](idx_t row) { return valid == nullptr || duckdb_validity_row_is_valid(valid, row); };
    const auto integers = [&](auto &&of) {
      scratch.integers.resize(rows);
      for (idx_t row = 0; row < rows; ++row) {
        scratch.integers[row] = has(row) ? of(row) : 0;
      }
      table.setCells(index, first, std::span<const int64_t>(scratch.integers.data(), rows), valid);
    };
    const auto numbers = [&](auto &&of) {
      scratch.numbers.resize(rows);
      for (idx_t row = 0; row < rows; ++row) {
        scratch.numbers[row] = has(row) ? of(row) : 0;
      }
      table.setCells(index, first, std::span<const double>(scratch.numbers.data(), rows), valid);
    };
    const auto texts = [&](auto &&of) {
      scratch.texts.resize(rows);
      for (idx_t row = 0; row < rows; ++row) {
        scratch.texts[row] = has(row) ? of(row) : std::string_view();
      }
      table.setCells(index, first, std::span<const std::string_view>(scratch.texts.data(), rows), valid);
    };
    switch (column.type) {
    case DUCKDB_TYPE_BOOLEAN:
      table.setCells(index, first, std::span<const bool>(static_cast<const bool *>(data), rows), valid);
      break;
    case DUCKDB_TYPE_BIGINT:
    case DUCKDB_TYPE_TIMESTAMP_NS:
      table.setCells(index, first, std::span<const int64_t>(static_cast<const int64_t *>(data), rows), valid);
      break;
    case DUCKDB_TYPE_UBIGINT:
      table.setCells(index, first, std::span<const uint64_t>(static_cast<const uint64_t *>(data), rows), valid);
      break;
    case DUCKDB_TYPE_DOUBLE:
      table.setCells(index, first, std::span<const double>(static_cast<const double *>(data), rows), valid);
      break;
    case DUCKDB_TYPE_TINYINT:
    case DUCKDB_TYPE_SMALLINT:
    case DUCKDB_TYPE_INTEGER:
    case DUCKDB_TYPE_UTINYINT:
    case DUCKDB_TYPE_USMALLINT:
    case DUCKDB_TYPE_UINTEGER:
      integers([&](idx_t row) { return integer(column.type, data, row); });
      break;
    case DUCKDB_TYPE_FLOAT:
      numbers([&](idx_t row) { return double(load<float>(data, row)); });
      break;
    case DUCKDB_TYPE_HUGEINT:
      numbers([&](idx_t row) { return hugeint(data, row); });
      break;
    case DUCKDB_TYPE_UHUGEINT:
      numbers([&](idx_t row) {
        const auto value = load<duckdb_uhugeint>(data, row);
        return double(value.upper) * 18446744073709551616.0 + double(value.lower);
      });
      break;
    case DUCKDB_TYPE_DECIMAL: {
      double scale = 1;
      for (uint8_t i = 0; i < column.scale; ++i) {
        scale *= 10;
      }
      numbers([&](idx_t row) {
        return (column.internal == DUCKDB_TYPE_HUGEINT ? hugeint(data, row)
                                                       : double(integer(column.internal, data, row))) /
               scale;
      });
      break;
    }
    case DUCKDB_TYPE_VARCHAR: {
      // An inlined string is in the duckdb_string_t of the vector: a view of it lives as long as the chunk
      auto *strings = static_cast<duckdb_string_t *>(data);
      texts([&](idx_t row) {
        return std::string_view(duckdb_string_t_data(&strings[row]), duckdb_string_t_length(strings[row]));
      });
      break;
    }
    case DUCKDB_TYPE_ENUM:
      texts([&](idx_t row) {
        const auto code = uint64_t(integer(column.internal, data, row));
        return code < column.dictionary.size() ? std::string_view(column.dictionary[code]) : std::string_view();
      });
      break;
    case DUCKDB_TYPE_TIMESTAMP:
    case DUCKDB_TYPE_TIMESTAMP_TZ:
      integers([&](idx_t row) { return load<int64_t>(data, row) * 1000; });
      break;
    case DUCKDB_TYPE_TIMESTAMP_S:
      integers([&](idx_t row) { return load<int64_t>(data, row) * 1000000000; });
      break;
    case DUCKDB_TYPE_TIMESTAMP_MS:
      integers([&](idx_t row) { return load<int64_t>(data, row) * 1000000; });
      break;
    case DUCKDB_TYPE_DATE:
      integers([&](idx_t row) { return load<int32_t>(data, row) * NanosPerDay; });
      break;
    case DUCKDB_TYPE_TIME:
      integers([&](idx_t row) { return load<int64_t>(data, row) * 1000; });
      break;
    case DUCKDB_TYPE_INTERVAL:
      integers([&](idx_t row) {
        const auto value = load<duckdb_interval>(data, row);
        if (value.months != 0) {
          throw std::invalid_argument("column " + table.columns()[index].name + ", row " +
                                      std::to_string(first + row + 1) +
                                      ": an interval of months has no fixed duration");
        }
        return value.days * NanosPerDay + value.micros * 1000;
      });
      break;
    default:
      break;
    }
  }

  duckdb_database _database = nullptr;
  duckdb_connection _connection = nullptr;

  friend duckdb_database duck::databaseOf(TableDatabase &database);
};

} // namespace

duckdb_database duck::databaseOf(TableDatabase &database) {
  auto *tables = dynamic_cast<DuckDbTables *>(&database);
  if (tables == nullptr) {
    throw std::logic_error("the database of the engine's tables is not DuckDB's (Registry::setTableDatabase())");
  }
  return tables->_database;
}

std::unique_ptr<TableDatabase> createDuckDbTables() { return std::make_unique<DuckDbTables>(); }

} // namespace native::engine
