// The tables in DuckDB, with -DNNATIVE_DUCKDB=ON: its C API, without the deprecated functions
#include "native/engine/Table.hpp"

#define DUCKDB_API_ALLOW_DEPRECATED 0
#include <duckdb.h>

#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

namespace native::engine {

namespace {

constexpr int64_t NanosPerDay = 86400LL * 1000000000LL;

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
    execute(create + ")");
    duckdb_appender appender = nullptr;
    const duckdb_state created = duckdb_appender_create(_connection, nullptr, table.name().c_str(), &appender);
    // Destroyed even when it failed
    std::unique_ptr<duckdb_appender, void (*)(duckdb_appender *)> guard(
        &appender, [](duckdb_appender *a) { duckdb_appender_destroy(a); });
    if (created == DuckDBError) {
      fail(appender, "table " + table.name());
    }
    for (size_t row = 0; row < table.size(); ++row) {
      for (size_t column = 0; column < table.columns().size(); ++column) {
        duckdb_state state = DuckDBSuccess;
        if (table.null(row, column)) {
          state = duckdb_append_null(appender);
        } else {
          switch (table.columns()[column].type) {
          case ColumnType::Bool:
            state = duckdb_append_bool(appender, table.boolean(row, column));
            break;
          case ColumnType::Int:
            state = duckdb_append_int64(appender, table.integer(row, column));
            break;
          case ColumnType::UInt:
            state = duckdb_append_uint64(appender, table.unsignedInteger(row, column));
            break;
          case ColumnType::Float:
            state = duckdb_append_double(appender, table.number(row, column));
            break;
          case ColumnType::String: {
            const std::string_view text = table.text(row, column);
            state = duckdb_append_varchar_length(appender, text.data(), text.size());
            break;
          }
          case ColumnType::Timestamp: {
            duckdb_value value = duckdb_create_timestamp_ns(duckdb_timestamp_ns{table.integer(row, column)});
            state = duckdb_append_value(appender, value);
            duckdb_destroy_value(&value);
            break;
          }
          case ColumnType::Duration: {
            const int64_t nanos = table.integer(row, column);
            state = duckdb_append_interval(appender, duckdb_interval{0, 0, nanos / 1000}); // microseconds in DuckDB
            break;
          }
          }
        }
        if (state == DuckDBError) {
          fail(appender, "table " + table.name());
        }
      }
      if (duckdb_appender_end_row(appender) == DuckDBError) {
        fail(appender, "table " + table.name());
      }
    }
    if (duckdb_appender_close(appender) == DuckDBError) {
      fail(appender, "table " + table.name());
    }
  }

  Table query(std::string_view sql, const std::string &dir, std::span<const std::string> params) override {
    execute("SET file_search_path = " + sqlQuoted(dir, '\''));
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
    for (;;) {
      duckdb_data_chunk chunk = duckdb_fetch_chunk(result);
      if (chunk == nullptr) {
        break;
      }
      std::unique_ptr<duckdb_data_chunk, void (*)(duckdb_data_chunk *)> chunkGuard(&chunk, &duckdb_destroy_data_chunk);
      const idx_t rows = duckdb_data_chunk_get_size(chunk);
      const size_t first = table.size();
      for (idx_t row = 0; row < rows; ++row) {
        table.addRow();
      }
      for (idx_t i = 0; i < columns.size(); ++i) {
        duckdb_vector vector = duckdb_data_chunk_get_vector(chunk, i);
        const void *data = duckdb_vector_get_data(vector);
        uint64_t *validity = duckdb_vector_get_validity(vector);
        for (idx_t row = 0; row < rows; ++row) {
          if (validity == nullptr || duckdb_validity_row_is_valid(validity, row)) {
            set(table, first + row, i, columns[i], data, row);
          }
        }
      }
    }
    return table;
  }

private:
  void execute(const std::string &sql) {
    duckdb_result result;
    if (duckdb_query(_connection, sql.c_str(), &result) == DuckDBError) {
      const std::string what = duckdb_result_error(&result);
      duckdb_destroy_result(&result);
      throw std::invalid_argument(what);
    }
    duckdb_destroy_result(&result);
  }

  [[noreturn]] static void fail(duckdb_appender appender, const std::string &what) {
    duckdb_error_data error = duckdb_appender_error_data(appender);
    const std::string message = error != nullptr ? duckdb_error_data_message(error) : "can't append";
    duckdb_destroy_error_data(&error);
    throw std::invalid_argument(what + ": " + message);
  }

  static void set(Table &table, size_t row, size_t index, const ResultColumn &column, const void *data, idx_t at) {
    switch (column.type) {
    case DUCKDB_TYPE_BOOLEAN:
      table.setBool(row, index, load<bool>(data, at));
      break;
    case DUCKDB_TYPE_TINYINT:
    case DUCKDB_TYPE_SMALLINT:
    case DUCKDB_TYPE_INTEGER:
    case DUCKDB_TYPE_BIGINT:
    case DUCKDB_TYPE_UTINYINT:
    case DUCKDB_TYPE_USMALLINT:
    case DUCKDB_TYPE_UINTEGER:
      table.setInt(row, index, integer(column.type, data, at));
      break;
    case DUCKDB_TYPE_UBIGINT:
      table.setUInt(row, index, load<uint64_t>(data, at));
      break;
    case DUCKDB_TYPE_FLOAT:
      table.setFloat(row, index, load<float>(data, at));
      break;
    case DUCKDB_TYPE_DOUBLE:
      table.setFloat(row, index, load<double>(data, at));
      break;
    case DUCKDB_TYPE_HUGEINT:
      table.setFloat(row, index, hugeint(data, at));
      break;
    case DUCKDB_TYPE_UHUGEINT: {
      const auto value = load<duckdb_uhugeint>(data, at);
      table.setFloat(row, index, double(value.upper) * 18446744073709551616.0 + double(value.lower));
      break;
    }
    case DUCKDB_TYPE_DECIMAL: {
      const double value =
          column.internal == DUCKDB_TYPE_HUGEINT ? hugeint(data, at) : double(integer(column.internal, data, at));
      double scale = 1;
      for (uint8_t i = 0; i < column.scale; ++i) {
        scale *= 10;
      }
      table.setFloat(row, index, value / scale);
      break;
    }
    case DUCKDB_TYPE_VARCHAR: {
      auto value = load<duckdb_string_t>(data, at);
      table.setText(row, index, {duckdb_string_t_data(&value), duckdb_string_t_length(value)});
      break;
    }
    case DUCKDB_TYPE_ENUM: {
      const auto code = uint64_t(integer(column.internal, data, at));
      table.setText(row, index, code < column.dictionary.size() ? column.dictionary[code] : std::string());
      break;
    }
    case DUCKDB_TYPE_TIMESTAMP:
    case DUCKDB_TYPE_TIMESTAMP_TZ:
      table.setTimestamp(row, index, util::NanoTimestamp(util::NanoDuration(load<int64_t>(data, at) * 1000)));
      break;
    case DUCKDB_TYPE_TIMESTAMP_S:
      table.setTimestamp(row, index, util::NanoTimestamp(util::NanoDuration(load<int64_t>(data, at) * 1000000000)));
      break;
    case DUCKDB_TYPE_TIMESTAMP_MS:
      table.setTimestamp(row, index, util::NanoTimestamp(util::NanoDuration(load<int64_t>(data, at) * 1000000)));
      break;
    case DUCKDB_TYPE_TIMESTAMP_NS:
      table.setTimestamp(row, index, util::NanoTimestamp(util::NanoDuration(load<int64_t>(data, at))));
      break;
    case DUCKDB_TYPE_DATE:
      table.setTimestamp(row, index, util::NanoTimestamp(util::NanoDuration(load<int32_t>(data, at) * NanosPerDay)));
      break;
    case DUCKDB_TYPE_TIME:
      table.setDuration(row, index, util::NanoDuration(load<int64_t>(data, at) * 1000));
      break;
    case DUCKDB_TYPE_INTERVAL: {
      const auto value = load<duckdb_interval>(data, at);
      if (value.months != 0) {
        throw std::invalid_argument("column " + table.columns()[index].name + ", row " + std::to_string(row + 1) +
                                    ": an interval of months has no fixed duration");
      }
      table.setDuration(row, index, util::NanoDuration(value.days * NanosPerDay + value.micros * 1000));
      break;
    }
    default:
      break;
    }
  }

  duckdb_database _database = nullptr;
  duckdb_connection _connection = nullptr;
};

} // namespace

std::unique_ptr<TableDatabase> createDuckDbTables() { return std::make_unique<DuckDbTables>(); }

} // namespace native::engine
