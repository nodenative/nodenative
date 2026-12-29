// PgSubscriber's reading of values (src/engine/PgWire.cpp): a row of a table of trades, the 15 columns PgPublisher
// creates for its record, read into the record from their text (setFieldFromText()) and from their binary values
// (binaryReader()). decode: pg::decode() of the pgoutput message of an insert; values: every value into its field, as
// PgSubscriber does; ns per row, the median of ROUNDS rounds.
//
// With CONNINFO, a server with wal_level=logical: PgSubscriber end to end, the server's work included. A table of ROWS
// rows: its snapshot, then ROWS rows inserted in one transaction (the changes, timed from the end of the INSERT), until
// a node of the engine has them all; in text and in binary, in turns. Rows per second, the median of ROUNDS rounds.
//
// usage: pg_decode_benchmark [ROUNDS [CONNINFO [ROWS]]]   (25 rounds, 5 with CONNINFO; 100000 rows). The machine must
// be idle: check uptime.

#include "../src/engine/PgWire.hpp" // internal

#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/PgNodes.hpp>
#include <native/engine/RecordText.hpp>

#include <libpq-fe.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using namespace native::engine;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace bench {

struct Inner {
  int32_t x;
  int32_t y;
  NN_FIELDS(Inner, x, y)
};

struct TradeMsg {
  NN_MSG("bench.Trade", 1)
  uint64_t id;
  int64_t price;
  double qty;
  float ratio;
  int16_t small;
  bool buy;
  uint64_t big;
  char note[24];
  NanoTimestamp time;
  NanoDuration age;
  Inner inner;
  int32_t levels[2];
  NN_FIELDS(TradeMsg, id, price, qty, ratio, small, buy, big, note, time, age, inner, levels)
};

} // namespace bench

NN_REGISTER_MSG(bench::TradeMsg)

namespace {

using bench::TradeMsg;

/// Counts the trades it gets, on the thread of the subscriber
class TradeCounter : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { engine().subscribeMsg<TradeMsg, MainSymbol, &TradeCounter::onTrade>(*this, "Trades"); }
  void onTrade(SymbolId, const TradeMsg &msg) {
    sum += msg.id;
    count.store(count.load(std::memory_order_relaxed) + 1, std::memory_order_release);
  }
  std::atomic<uint64_t> count{0};
  uint64_t sum = 0;
};
NN_REGISTER_NODE(TradeCounter)

/// A column of the table: its name, type, a value's text as PostgreSQL writes it (SessionOptions) and its binary value
struct Column {
  const char *name;
  uint32_t oid;
  std::string text;
  std::string binary;
};

template <typename T> std::string bigEndian(T value) {
  uint64_t bits = 0;
  if constexpr (std::is_same_v<T, double>) {
    bits = std::bit_cast<uint64_t>(value);
  } else if constexpr (std::is_same_v<T, float>) {
    bits = std::bit_cast<uint32_t>(value);
  } else {
    bits = uint64_t(value);
  }
  std::string out;
  for (int i = int(sizeof(T)) - 1; i >= 0; --i) {
    out += char(bits >> (i * 8));
  }
  return out;
}

/// numeric_send of an integer: its digits in base 10000, the first of weight weight
std::string numericBytes(int16_t weight, std::initializer_list<int16_t> digits) {
  std::string out =
      bigEndian<int16_t>(int16_t(digits.size())) + bigEndian(weight) + bigEndian<uint16_t>(0) + bigEndian<int16_t>(0);
  for (const int16_t digit : digits) {
    out += bigEndian(digit);
  }
  return out;
}

/// The row of trade 12 (the test's trade()): as text and in binary
std::vector<Column> row() {
  constexpr int64_t MicrosOf2000 = 946'684'800'000'000;
  return {
      {"symbol", pg::TextOid, "AAPL", "AAPL"},
      {"id", pg::NumericOid, "12", numericBytes(0, {12})},
      {"price", pg::Int8Oid, "-1200", bigEndian<int64_t>(-1200)},
      {"qty", pg::Float8Oid, "18", bigEndian(18.0)},
      {"ratio", pg::Float4Oid, "0.1", bigEndian(0.1F)},
      {"small", pg::Int2Oid, "-12", bigEndian<int16_t>(-12)},
      {"buy", pg::BoolOid, "f", std::string(1, '\0')},
      {"big", pg::NumericOid, "18446744073709551603", numericBytes(4, {1844, 6744, 737, 955, 1603})},
      {"note", pg::TextOid, "it's\t#12\\", "it's\t#12\\"},
      {"time", pg::TimestamptzOid, "2025-12-20 10:00:00.123468+00",
       bigEndian<int64_t>(1'766'224'800'123'468 - MicrosOf2000)},
      {"age", pg::IntervalOid, "PT-0.018S",
       bigEndian<int64_t>(-18'000) + bigEndian<int32_t>(0) + bigEndian<int32_t>(0)}, // micros, days, months
      {"inner.x", pg::Int4Oid, "12", bigEndian<int32_t>(12)},
      {"inner.y", pg::Int4Oid, "-12", bigEndian<int32_t>(-12)},
      {"levels.0", pg::Int4Oid, "7", bigEndian<int32_t>(7)},
      {"levels.1", pg::Int4Oid, "12", bigEndian<int32_t>(12)},
  };
}

/// The pgoutput message of an insert of the row: values of kind t or b
std::string insertMessage(const std::vector<Column> &columns, bool binary) {
  std::string out = "I" + bigEndian<uint32_t>(16384) + "N" + bigEndian<uint16_t>(uint16_t(columns.size()));
  for (const Column &column : columns) {
    const std::string &value = binary ? column.binary : column.text;
    out += binary ? 'b' : 't';
    out += bigEndian<uint32_t>(uint32_t(value.size())) + value;
  }
  return out;
}

/// The field of each column, and its reader: as PgSubscriber maps them (the symbol: none here, its text is a name)
struct Target {
  const Field *field = nullptr;
  uint32_t offset = 0;
  pg::BinaryReader reader = nullptr;
};

const char *typeName(uint32_t oid) {
  switch (oid) {
  case pg::TextOid:
    return "text";
  case pg::Int2Oid:
    return "smallint";
  case pg::Int4Oid:
    return "integer";
  case pg::Int8Oid:
    return "bigint";
  case pg::Float4Oid:
    return "real";
  case pg::Float8Oid:
    return "double";
  case pg::BoolOid:
    return "boolean";
  case pg::NumericOid:
    return "numeric";
  case pg::TimestamptzOid:
    return "timestamptz";
  case pg::IntervalOid:
    return "interval";
  default:
    return "?";
  }
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

template <class F> double nanosPerRow(int rows, F &&f) {
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < rows; ++i) {
    f();
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  return double(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) / rows;
}

int decodeBenchmark(int rounds) {
  const std::vector<Column> columns = row();
  std::vector<Target> targets(columns.size());
  for (const detail::RecordColumn &column : detail::recordColumns(msgInfo<TradeMsg>())) {
    for (size_t i = 0; i < columns.size(); ++i) {
      if (column.name == columns[i].name) {
        targets[i] = {column.field, column.offset, pg::binaryReader(*column.field, columns[i].oid, 0)};
      }
    }
  }
  for (size_t i = 1; i < columns.size(); ++i) {
    if (targets[i].reader == nullptr) {
      std::fprintf(stderr, "no reader for %s\n", columns[i].name);
      return 1;
    }
  }
  const std::string names[] = {"symbol", "id",   "price", "qty",     "ratio",   "small",    "buy",     "big",
                               "note",   "time", "age",   "inner.x", "inner.y", "levels.0", "levels.1"};
  pg::Change change;
  std::string error;
  TradeMsg msg{};
  uint64_t sum = 0;
  const auto values = [&](bool binary) {
    for (size_t i = 1; i < change.values.size(); ++i) { // the symbol: interned, the same for both
      const Target &target = targets[i];
      auto *p = reinterpret_cast<std::byte *>(&msg) + target.offset;
      if (binary) {
        target.reader(*target.field, p, change.values[i].text, columns[i].oid, names[i], nullptr);
      } else {
        pg::setFieldFromText(*target.field, p, change.values[i].text, columns[i].oid, names[i], nullptr);
      }
    }
    sum += msg.id + uint64_t(msg.time.time_since_epoch().count());
  };
  // Both give the same record
  TradeMsg fromText{};
  TradeMsg fromBinary{};
  for (const bool binary : {false, true}) {
    const std::string message = insertMessage(columns, binary);
    if (!pg::decode(std::as_bytes(std::span(message)), change, error)) {
      std::fprintf(stderr, "decode: %s\n", error.c_str());
      return 1;
    }
    std::memset(&msg, 0, sizeof(msg));
    values(binary);
    (binary ? fromBinary : fromText) = msg;
  }
  if (TradeMsg::ToJson(fromText) != TradeMsg::ToJson(fromBinary)) {
    std::fprintf(stderr, "other values:\n%s\n%s\n", TradeMsg::ToJson(fromText).c_str(),
                 TradeMsg::ToJson(fromBinary).c_str());
    return 1;
  }
  std::printf("%s\n\n", TradeMsg::ToJson(fromText).c_str());

  constexpr int Rows = 1 << 16;
  std::printf("%-8s %8s %16s %16s %16s\n", "values", "bytes", "decode (ns/row)", "values (ns/row)", "row (ns/row)");
  for (const bool binary : {false, true}) {
    const std::string message = insertMessage(columns, binary);
    const auto bytes = std::as_bytes(std::span(message));
    std::vector<double> decodes;
    std::vector<double> reads;
    std::vector<double> rows;
    for (int round = 0; round <= rounds; ++round) { // round 0 warms up
      const double d = nanosPerRow(Rows, [&] { sum += pg::decode(bytes, change, error) ? 1 : 0; });
      const double v = nanosPerRow(Rows, [&] { values(binary); });
      const double r = nanosPerRow(Rows, [&] {
        pg::decode(bytes, change, error);
        values(binary);
      });
      if (round > 0) {
        decodes.push_back(d);
        reads.push_back(v);
        rows.push_back(r);
      }
    }
    std::printf("%-8s %8zu %16.1f %16.1f %16.1f\n", binary ? "binary" : "text", message.size(), median(decodes),
                median(reads), median(rows));
  }

  // Each value alone
  std::printf("\n%-10s %-12s %14s %14s\n", "column", "type", "text (ns)", "binary (ns)");
  for (size_t i = 1; i < columns.size(); ++i) {
    const Target &target = targets[i];
    auto *p = reinterpret_cast<std::byte *>(&msg) + target.offset;
    std::vector<double> texts;
    std::vector<double> binaries;
    for (int round = 0; round <= rounds; ++round) {
      const double t = nanosPerRow(Rows, [&] {
        pg::setFieldFromText(*target.field, p, columns[i].text, columns[i].oid, names[i], nullptr);
        sum += msg.id;
      });
      const double b = nanosPerRow(Rows, [&] {
        target.reader(*target.field, p, columns[i].binary, columns[i].oid, names[i], nullptr);
        sum += msg.id;
      });
      if (round > 0) {
        texts.push_back(t);
        binaries.push_back(b);
      }
    }
    std::printf("%-10s %-12s %14.1f %14.1f\n", columns[i].name, typeName(columns[i].oid), median(texts),
                median(binaries));
  }
  std::printf("(checksum %llu)\n", static_cast<unsigned long long>(sum));
  return 0;
}

void exec(PGconn *conn, const std::string &sql) {
  PGresult *result = PQexec(conn, sql.c_str());
  const ExecStatusType status = PQresultStatus(result);
  const std::string message = PQresultErrorMessage(result);
  PQclear(result);
  if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
    throw std::runtime_error(sql.substr(0, 60) + ": " + message);
  }
}

/// The rows from first to last of the trades of the test
std::string insertRows(int64_t first, int64_t last) {
  return "INSERT INTO bench_trades SELECT 'S' || (i % 16), i, -i * 100, 1.5 * i, 0.1, -12, i % 2 = 1, "
         "18446744073709551615 - i, 'it''s #' || i, timestamptz '2025-12-20 10:00:00.123456+00' + i * interval '1 "
         "microsecond', i * interval '-1.5 milliseconds', i, -i, 7, i FROM generate_series(" +
         std::to_string(first) + ", " + std::to_string(last) + ") i";
}

bool waitFor(const std::atomic<uint64_t> &count, uint64_t value) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (count.load(std::memory_order_acquire) < value) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return true;
}

int serverBenchmark(int rounds, const std::string &conninfo, int64_t rows) {
  PGconn *conn = PQconnectdb(conninfo.c_str());
  if (PQstatus(conn) != CONNECTION_OK) {
    std::fprintf(stderr, "%s", PQerrorMessage(conn));
    return 1;
  }
  exec(conn, "SET client_min_messages = warning; DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE IF EXISTS "
             "bench_trades");
  exec(conn, "CREATE TABLE bench_trades (symbol text, id numeric(20,0) PRIMARY KEY, price bigint, qty double "
             "precision, ratio real, small smallint, buy boolean, big numeric(20,0), note text, time timestamptz, age "
             "interval, \"inner.x\" integer, \"inner.y\" integer, \"levels.0\" integer, \"levels.1\" integer)");
  exec(conn, insertRows(1, rows));
  exec(conn, "VACUUM ANALYZE bench_trades");
  std::printf("\nPostgreSQL %d, %lld rows (rows/s)\n", PQserverVersion(conn), static_cast<long long>(rows));
  std::printf("%-8s %16s %16s\n", "values", "snapshot", "changes");
  std::vector<double> snapshots[2];
  std::vector<double> changes[2];
  for (int round = 0; round <= rounds; ++round) { // round 0 warms up
    for (const bool binary : {false, true}) {
      Engine engine;
      engine.configure(parseYaml(R"(
symbols:
  - { type: main, capacity: 64 }
threads:
  - { name: in }
nodes:
  - { name: fromDb, type: PgSubscriber, thread: in, params: { connection: ")" +
                                     conninfo + R"(", tables: { bench_trades: { message: Trades, type: bench.Trade } },
      binary: )" + (binary ? "true" : "false") +
                                     R"( } }
  - { name: counter, type: TradeCounter, thread: in }
)",
                                 "bench.yaml"));
      const auto start = std::chrono::steady_clock::now();
      engine.start();
      auto &subscriber = dynamic_cast<PgSubscriberNode &>(*engine.findNode("fromDb"));
      auto &counter = dynamic_cast<TradeCounter &>(*engine.findNode("counter"));
      const bool read = waitFor(counter.count, uint64_t(rows));
      const auto snapshot = std::chrono::steady_clock::now() - start;
      while (read && !subscriber.streaming()) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
      exec(conn, insertRows(rows + 1, 2 * rows));
      const auto inserted = std::chrono::steady_clock::now();
      const bool streamed = read && waitFor(counter.count, 2 * uint64_t(rows));
      const auto stream = std::chrono::steady_clock::now() - inserted;
      if (!streamed || subscriber.dropped() != 0 || subscriber.binarySnapshot() != binary ||
          subscriber.binaryStream() != binary) {
        std::fprintf(stderr, "%s: %llu rows, %llu dropped, binary %d %d\n", binary ? "binary" : "text",
                     static_cast<unsigned long long>(counter.count.load()),
                     static_cast<unsigned long long>(subscriber.dropped()), subscriber.binarySnapshot(),
                     subscriber.binaryStream());
        return 1;
      }
      engine.stop();
      exec(conn, "DELETE FROM bench_trades WHERE id > " + std::to_string(rows));
      if (round > 0) {
        const auto seconds = [](auto duration) { return std::chrono::duration<double>(duration).count(); };
        snapshots[binary ? 1 : 0].push_back(double(rows) / seconds(snapshot));
        changes[binary ? 1 : 0].push_back(double(rows) / seconds(stream));
      }
    }
  }
  for (const bool binary : {false, true}) {
    std::printf("%-8s %16.0f %16.0f\n", binary ? "binary" : "text", median(snapshots[binary ? 1 : 0]),
                median(changes[binary ? 1 : 0]));
  }
  exec(conn, "DROP PUBLICATION IF EXISTS nn_fromdb; DROP TABLE bench_trades");
  PQfinish(conn);
  return 0;
}

} // namespace

int main(int argc, char **argv) {
  if (argc > 2) {
    return serverBenchmark(std::atoi(argv[1]), argv[2], argc > 3 ? std::atoll(argv[3]) : 100'000);
  }
  return decodeBenchmark(argc > 1 ? std::atoi(argv[1]) : 25);
}
