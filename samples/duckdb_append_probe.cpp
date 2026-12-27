// DuckDB alone, what DuckDbPublisher decided on: a batch of rows into a table by an appender, which runs a statement
// planned again at each flush, or by an INSERT prepared once over a table function of the C API that gives the batch.
// 12 columns, like samples/duckdb_publisher_benchmark.cpp, into a table without a key (append) and into one with
// the symbol as primary key (latest: INSERT ... ON CONFLICT DO UPDATE). us per batch, 3 rounds; the table function's
// binds and inits are counted: a statement that DuckDB binds again at each execution has one bind per batch.
//
// usage: duckdb_append_probe [THREADS] [BATCHES]   (1; with BATCHES: only latest by the appender, a row per batch,
//                                                   to sample it)
#include <duckdb.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static duckdb_connection con;
static int binds = 0, inits = 0;

static void q(const std::string &sql) {
  duckdb_result r;
  if (duckdb_query(con, sql.c_str(), &r) == DuckDBError) {
    std::printf("ERR %s: %s\n", sql.c_str(), duckdb_result_error(&r));
  }
  duckdb_destroy_result(&r);
}

static const duckdb_type Types[] = {DUCKDB_TYPE_VARCHAR,      DUCKDB_TYPE_UBIGINT,  DUCKDB_TYPE_BIGINT,
                                    DUCKDB_TYPE_DOUBLE,       DUCKDB_TYPE_BOOLEAN,  DUCKDB_TYPE_VARCHAR,
                                    DUCKDB_TYPE_TIMESTAMP_NS, DUCKDB_TYPE_INTERVAL, DUCKDB_TYPE_INTEGER,
                                    DUCKDB_TYPE_INTEGER,      DUCKDB_TYPE_INTEGER,  DUCKDB_TYPE_INTEGER};
static const char *Names[] = {"symbol", "id", "price", "qty", "buy", "note", "time", "age", "x", "y", "l0", "l1"};
static const char *Sql[] = {"VARCHAR",      "UBIGINT",  "BIGINT",  "DOUBLE",  "BOOLEAN", "VARCHAR",
                            "TIMESTAMP_NS", "INTERVAL", "INTEGER", "INTEGER", "INTEGER", "INTEGER"};
constexpr int Columns = 12;

struct Batch {
  int rows = 0;
  uint64_t base = 0;
};
static Batch batch;

static void fill(duckdb_data_chunk chunk, int rows, uint64_t base) {
  for (int c = 0; c < Columns; ++c) {
    duckdb_vector v = duckdb_data_chunk_get_vector(chunk, c);
    void *data = duckdb_vector_get_data(v);
    for (int r = 0; r < rows; ++r) {
      const uint64_t id = base + r;
      switch (c) {
      case 0: {
        char name[16];
        const int n = std::snprintf(name, sizeof name, "S%llu", (unsigned long long)(id % 4096));
        duckdb_vector_assign_string_element_len(v, r, name, n);
        break;
      }
      case 1:
        static_cast<uint64_t *>(data)[r] = id;
        break;
      case 2:
        static_cast<int64_t *>(data)[r] = int64_t(id % 1000) * 100;
        break;
      case 3:
        static_cast<double *>(data)[r] = 1.5 * double(id % 100);
        break;
      case 4:
        static_cast<bool *>(data)[r] = id % 2;
        break;
      case 5:
        duckdb_vector_assign_string_element_len(v, r, "order 12345", 11);
        break;
      case 6:
        static_cast<int64_t *>(data)[r] = 1'766'224'800'000'000'000 + int64_t(id) * 1000;
        break;
      case 7:
        static_cast<duckdb_interval *>(data)[r] = {0, 0, int64_t(id % 1000)};
        break;
      default:
        static_cast<int32_t *>(data)[r] = int32_t(id);
        break;
      }
    }
  }
  duckdb_data_chunk_set_size(chunk, rows);
}

static void bind(duckdb_bind_info info) {
  ++binds;
  for (int c = 0; c < Columns; ++c) {
    duckdb_logical_type t = duckdb_create_logical_type(Types[c]);
    duckdb_bind_add_result_column(info, Names[c], t);
    duckdb_destroy_logical_type(&t);
  }
}
static void init(duckdb_init_info info) {
  ++inits;
  duckdb_init_set_init_data(info, new int(0), [](void *p) { delete static_cast<int *>(p); });
}
static void function(duckdb_function_info info, duckdb_data_chunk output) {
  int *done = static_cast<int *>(duckdb_function_get_init_data(info));
  if (*done) {
    duckdb_data_chunk_set_size(output, 0);
    return;
  }
  *done = 1;
  fill(output, batch.rows, batch.base);
}

using Clock = std::chrono::steady_clock;
static double since(Clock::time_point start, int n) {
  return std::chrono::duration<double, std::micro>(Clock::now() - start).count() / n;
}

static std::string columnsSql(bool key) {
  std::string s;
  for (int c = 0; c < Columns; ++c) {
    s += std::string(c ? ", " : "") + Names[c] + " " + Sql[c] + (c == 0 && key ? " PRIMARY KEY" : "");
  }
  return s;
}
static std::string updateSql() {
  std::string s = " ON CONFLICT (symbol) DO UPDATE SET ";
  for (int c = 1; c < Columns; ++c) {
    s += std::string(c > 1 ? ", " : "") + Names[c] + " = EXCLUDED." + Names[c];
  }
  return s;
}

static double appender(const char *table, int rows, int n, bool latest) {
  duckdb_logical_type types[Columns];
  for (int c = 0; c < Columns; ++c)
    types[c] = duckdb_create_logical_type(Types[c]);
  duckdb_appender a;
  if (latest) {
    std::string sql = std::string("INSERT INTO ") + table + " SELECT * FROM nn_rows" + updateSql();
    duckdb_appender_create_query(con, sql.c_str(), Columns, types, "nn_rows", Names, &a);
  } else {
    duckdb_appender_create(con, nullptr, table, &a);
  }
  duckdb_data_chunk chunk = duckdb_create_data_chunk(types, Columns);
  uint64_t base = 0;
  const auto start = Clock::now();
  for (int i = 0; i < n; ++i) {
    duckdb_data_chunk_reset(chunk);
    fill(chunk, rows, base);
    base += rows;
    duckdb_append_data_chunk(a, chunk);
    if (duckdb_appender_flush(a) == DuckDBError)
      std::printf("flush: %s\n", duckdb_appender_error(a));
  }
  const double us = since(start, n);
  duckdb_destroy_data_chunk(&chunk);
  duckdb_appender_destroy(&a);
  for (auto &t : types)
    duckdb_destroy_logical_type(&t);
  return us;
}

static double prepared(const char *table, int rows, int n, bool latest) {
  std::string sql = std::string("INSERT INTO ") + table + " SELECT * FROM nn_batch()" + (latest ? updateSql() : "");
  duckdb_prepared_statement st;
  if (duckdb_prepare(con, sql.c_str(), &st) == DuckDBError)
    std::printf("prepare: %s\n", duckdb_prepare_error(st));
  uint64_t base = 0;
  const auto start = Clock::now();
  for (int i = 0; i < n; ++i) {
    batch = {rows, base};
    base += rows;
    duckdb_result r;
    if (duckdb_execute_prepared(st, &r) == DuckDBError)
      std::printf("execute: %s\n", duckdb_result_error(&r));
    duckdb_destroy_result(&r);
  }
  const double us = since(start, n);
  duckdb_destroy_prepare(&st);
  return us;
}

int main(int argc, char **argv) {
  duckdb_config config;
  duckdb_create_config(&config);
  duckdb_set_config(config, "threads", argc > 1 ? argv[1] : "1");
  duckdb_database db;
  char *err = nullptr;
  duckdb_open_ext(nullptr, &db, config, &err);
  duckdb_connect(db, &con);
  q("CREATE TABLE t (" + columnsSql(false) + ")");
  q("CREATE TABLE u (" + columnsSql(true) + ")");
  duckdb_table_function f = duckdb_create_table_function();
  duckdb_table_function_set_name(f, "nn_batch");
  duckdb_table_function_set_bind(f, bind);
  duckdb_table_function_set_init(f, init);
  duckdb_table_function_set_function(f, function);
  if (duckdb_register_table_function(con, f) == DuckDBError)
    std::printf("register failed\n");
  duckdb_destroy_table_function(&f);

  if (argc > 2) { // one case, to sample it
    q("DELETE FROM u");
    std::printf("latest appender 1 row: %.1f us\n", appender("u", 1, std::atoi(argv[2]), true));
    return 0;
  }
  for (int round = 0; round < 3; ++round) {
    for (int rows : {1, 16, 256, 2048}) {
      const int n = std::max(20, 20000 / rows);
      q("DELETE FROM t");
      const double a = appender("t", rows, n, false);
      q("DELETE FROM t");
      const double p = prepared("t", rows, n, false);
      q("DELETE FROM u");
      const double la = appender("u", rows, n, true);
      q("DELETE FROM u");
      const double lp = prepared("u", rows, n, true);
      std::printf("round %d rows %4d: append: appender %8.1f us, prepared %8.1f us; latest: appender %8.1f us, "
                  "prepared %8.1f us per batch\n",
                  round + 1, rows, a, p, la, lp);
    }
  }
  std::printf("binds %d, inits %d\n", binds, inits);
  duckdb_disconnect(&con);
  duckdb_close(&db);
}
