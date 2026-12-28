#pragma once

// DuckDB, with -DNNATIVE_DUCKDB=ON: what the engine's tables (DuckDb.cpp) and the DuckDbPublisher share. Internal: not
// installed with the headers, and duckdb.h only in the files built with DuckDB.

#include "native/engine/Table.hpp"

#define DUCKDB_API_ALLOW_DEPRECATED 0
#include <duckdb.h>

#include <string>
#include <string_view>

namespace native::engine::duck {

/// text in quotes, those inside doubled: an identifier with '"', a literal with '\''
std::string sqlQuoted(std::string_view text, char quote);
/// The type of DuckDB that keeps the values of a column of a table: BIGINT, VARCHAR, TIMESTAMP_NS, INTERVAL...
std::string_view sqlType(ColumnType type);
duckdb_type typeOf(ColumnType type);

/// A data chunk of the types of the columns of a table (typeOf()), to destroy with duckdb_destroy_data_chunk
duckdb_data_chunk createChunk(const Table &table);
/// Appends the rows of a table, by chunks of duckdb_vector_size() rows filled column by column (fillVector()). chunk:
/// from createChunk() of a table of the same columns. Throws std::invalid_argument "table t: " and the error of DuckDB,
/// or "table t, row 2, column s: " for a text that isn't UTF-8.
void appendRows(duckdb_appender appender, const Table &table, duckdb_data_chunk chunk);
/// The cells of rows [first, first + rows) of a column into a vector of a chunk: as they are, but the texts (checked
/// as UTF-8) and the durations (microseconds in DuckDB)
void fillVector(const Table &table, size_t column, size_t first, size_t rows, duckdb_vector vector);
/// The error of an appender, or "can't append"
std::string appenderError(duckdb_appender appender);

/// The database of an engine's tables (Engine::database()). Throws std::logic_error if it is not DuckDB's.
duckdb_database databaseOf(TableDatabase &database);

} // namespace native::engine::duck
