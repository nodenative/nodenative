// Tables of reference data: what loading a table, reading it and handing it to DuckDB cost, and the memory it holds.
// A table of ROWS rows (200000) and 8 columns: symbol (a text of 9 bytes), venue (4 bytes), note (40 bytes, longer than
// the texts that a std::string keeps inside), price (float), qty (int), limit (int, null in one row of 10), active
// (bool) and traded (timestamp):
//   csv      parseCsv() of its CSV text, then convert() of traded to a timestamp
//   scan     every cell with the getter of its column: null(), then text(), number(), integer() or boolean()
//   columns  the same sums by column, with cells<T>() and the bits of validity(): no call per cell
//   rows     rows<T>(): each row into a record
//   schema   the records of rows<T>() back into a table, by the columns of their type (RecordSchema), one per call
//   batch    the same, 1000 records per call
//   add      TableDatabase::add(): the table into DuckDB (-DNNATIVE_DUCKDB=ON, else not run)
//   query    TableDatabase::query("SELECT * FROM t"): from DuckDB into a table
//   kdb      the table as q sends it (the texts as symbols, note as strings, the times from 2000): its message
//            checked, then read into a table that keeps it, kdb::toTable() of the table format kdb
//   kdbcopy  the same, every column copied (no message given)
//   kdbcols  columns, on the table of kdb: cells read in place, not aligned
// The times are per row. The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min
// and max of each case. The bytes that the table holds are counted once (operator new), and printed per row. An A/B
// runs one case at a time (FILTER): the heap that the cases before leave changes the times of the next ones.
//
// usage: table_benchmark [ROUNDS] [ROWS] [FILTER]   (5, 200000; FILTER: the cases whose name has it, e.g. add)
// The machine must be idle: check uptime before and after.

#include "../src/engine/KdbTable.hpp"
#include "../src/engine/RecordSchema.hpp"

#include <native/engine/Config.hpp>
#include <native/engine/Fields.hpp>
#include <native/engine/Registry.hpp>
#include <native/engine/Table.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <vector>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

namespace {

/// The bytes allocated with operator new and not freed yet, as the allocator counts them
std::atomic<int64_t> liveBytes{0};

size_t allocatedSize(void *p) {
#if defined(__APPLE__)
  return malloc_size(p);
#elif defined(_WIN32)
  return _msize(p);
#else
  return malloc_usable_size(p);
#endif
}

void *allocate(size_t size) {
  void *p = std::malloc(size == 0 ? 1 : size);
  if (p == nullptr) {
    throw std::bad_alloc();
  }
  liveBytes.fetch_add(int64_t(allocatedSize(p)), std::memory_order_relaxed);
  return p;
}

void release(void *p) {
  if (p != nullptr) {
    liveBytes.fetch_sub(int64_t(allocatedSize(p)), std::memory_order_relaxed);
    std::free(p);
  }
}

} // namespace

void *operator new(size_t size) { return allocate(size); }
void *operator new[](size_t size) { return allocate(size); }
void *operator new(size_t size, const std::nothrow_t &) noexcept {
  try {
    return allocate(size);
  } catch (...) {
    return nullptr;
  }
}
void *operator new[](size_t size, const std::nothrow_t &tag) noexcept { return operator new(size, tag); }
void operator delete(void *p) noexcept { release(p); }
void operator delete[](void *p) noexcept { release(p); }
void operator delete(void *p, size_t) noexcept { release(p); }
void operator delete[](void *p, size_t) noexcept { release(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { release(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { release(p); }

using namespace native::engine;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct BenchRow {
  char symbol[16];
  char venue[8];
  char note[48];
  double price;
  int64_t qty;
  int64_t limit;
  bool active;
  native::util::NanoTimestamp traded;
  NN_FIELDS(BenchRow, symbol, venue, note, price, qty, limit, active, traded)
};

std::string csvOf(size_t rows) {
  static const char *venues[] = {"XNAS", "XNYS", "ARCX", "BATS"};
  std::string text = "symbol,venue,note,price,qty,limit,active,traded\n";
  char line[256];
  for (size_t i = 0; i < rows; ++i) {
    const std::string limit = i % 10 == 3 ? std::string() : std::to_string(1000 + i % 977);
    std::snprintf(line, sizeof(line),
                  "SYM%06zu,%s,a note of forty bytes about symbol %06zu,%zu.%02zu,%zu,%s,%s,"
                  "2026-12-27T%02zu:%02zu:%02zu.123456789Z\n",
                  i, venues[i % 4], i, 10 + i % 500, i % 100, 100 * (1 + i % 50), limit.c_str(),
                  i % 3 == 0 ? "true" : "false", 8 + i % 9, i % 60, (i / 60) % 60);
    text += line;
  }
  return text;
}

Table load(const std::string &csv) {
  Table table = parseCsv("t", csv);
  table.convert(size_t(table.find("traded")), ColumnType::Timestamp);
  return table;
}

uint64_t sink = 0; // what the reads gave, so that none is optimized away

uint64_t scan(const Table &table) {
  uint64_t kept = 0;
  const size_t columns = table.columns().size();
  for (size_t row = 0; row < table.size(); ++row) {
    for (size_t column = 0; column < columns; ++column) {
      if (table.null(row, column)) {
        ++kept;
        continue;
      }
      switch (table.columns()[column].type) {
      case ColumnType::String:
        kept += table.text(row, column).size();
        break;
      case ColumnType::Float:
        kept += uint64_t(table.number(row, column));
        break;
      case ColumnType::Bool:
        kept += table.boolean(row, column) ? 1 : 0;
        break;
      default:
        kept += uint64_t(table.integer(row, column));
        break;
      }
    }
  }
  return kept;
}

uint64_t scanColumns(const Table &table) {
  uint64_t kept = 0;
  for (size_t column = 0; column < table.columns().size(); ++column) {
    const std::span<const uint64_t> valid = table.validity(column); // empty: no null
    const auto sum = [&](const auto &cells, auto &&of) {
      for (size_t row = 0; row < cells.size(); ++row) {
        kept += valid.empty() || (valid[row / 64] >> (row % 64) & 1) != 0 ? of(cells[row]) : 1;
      }
    };
    switch (table.columns()[column].type) {
    case ColumnType::String:
      sum(table.cells<std::string_view>(column), [](std::string_view text) { return uint64_t(text.size()); });
      break;
    case ColumnType::Float:
      sum(table.cells<double>(column), [](double value) { return uint64_t(value); });
      break;
    case ColumnType::Bool:
      sum(table.cells<bool>(column), [](bool value) { return uint64_t(value ? 1 : 0); });
      break;
    case ColumnType::UInt:
      sum(table.cells<uint64_t>(column), [](uint64_t value) { return value; });
      break;
    default:
      sum(table.cells<int64_t>(column), [](int64_t value) { return uint64_t(value); });
      break;
    }
  }
  return kept;
}

/// The table as q sends it: a response of a table, its texts symbols but note a list of strings, its times from 2000
std::string qMessageOf(const Table &table) {
  constexpr int64_t Epoch = 946'684'800'000'000'000; // 2000-01-01
  const auto rows = uint32_t(table.size());
  std::string out;
  kdb::Writer writer(out);
  writer.begin(kdb::MessageType::Response);
  writer.table();
  writer.symbols(uint32_t(table.columns().size()));
  for (const Table::Column &column : table.columns()) {
    writer.symbolItem(column.name);
  }
  writer.list(uint32_t(table.columns().size()));
  for (size_t c = 0; c < table.columns().size(); ++c) {
    const auto put = [&](kdb::Type type, auto &&valueOf) {
      using T = decltype(valueOf(size_t(0)));
      std::byte *at = writer.vector(type, rows);
      for (size_t row = 0; row < rows; ++row) {
        const T value = valueOf(row);
        std::memcpy(at + row * sizeof(T), &value, sizeof(T));
      }
    };
    switch (table.columns()[c].type) {
    case ColumnType::String:
      if (table.columns()[c].name == "note") {
        writer.list(rows);
        for (size_t row = 0; row < rows; ++row) {
          writer.chars(table.text(row, c));
        }
      } else {
        writer.symbols(rows);
        for (size_t row = 0; row < rows; ++row) {
          writer.symbolItem(table.text(row, c));
        }
      }
      break;
    case ColumnType::Float:
      put(kdb::Type::Float, [&](size_t row) { return table.null(row, c) ? std::nan("") : table.number(row, c); });
      break;
    case ColumnType::Bool:
      put(kdb::Type::Boolean, [&](size_t row) { return uint8_t(table.boolean(row, c) ? 1 : 0); });
      break;
    case ColumnType::Timestamp:
      put(kdb::Type::Timestamp, [&](size_t row) { return table.integer(row, c) - Epoch; });
      break;
    default:
      put(kdb::Type::Long,
          [&](size_t row) { return table.null(row, c) ? std::numeric_limits<int64_t>::min() : table.integer(row, c); });
      break;
    }
  }
  writer.end();
  return out;
}

Table fromQ(const std::shared_ptr<const std::string> &message, bool keep) {
  const kdb::Object answer = kdb::readMessage({reinterpret_cast<const std::byte *>(message->data()), message->size()});
  return kdb::toTable("t", answer, keep ? message : nullptr);
}

/// No symbol tables: BenchRow has no SymbolIdOf
class NoTables : public SymbolTables {
public:
  const SymbolStore *find(const RecordInfo &) const override { return nullptr; }
};

enum class Kind { Csv, Scan, Columns, Rows, Schema, Batch, Add, Query, Kdb, KdbCopy, KdbColumns };
const char *Names[] = {"csv", "scan",  "columns", "rows",    "schema", "batch",
                       "add", "query", "kdb",     "kdbcopy", "kdbcols"};

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const size_t rows = argc > 2 ? size_t(std::atoll(argv[2])) : 200000;
  const std::string filter = argc > 3 ? argv[3] : "";
  const auto factory = Registry::instance().tableDatabase();
  std::vector<Kind> cases;
  for (Kind kind : {Kind::Csv, Kind::Scan, Kind::Columns, Kind::Rows, Kind::Schema, Kind::Batch, Kind::Add, Kind::Query,
                    Kind::Kdb, Kind::KdbCopy, Kind::KdbColumns}) {
    if ((kind != Kind::Add && kind != Kind::Query) || factory != nullptr) {
      if (filter.empty() || std::string(Names[int(kind)]).find(filter) != std::string::npos) {
        cases.push_back(kind);
      }
    }
  }
  const std::string csv = csvOf(rows);
  {
    const int64_t before = liveBytes.load();
    const Table table = load(csv);
    const int64_t bytes = liveBytes.load() - before;
    std::printf("table of %zu rows, %zu columns: %lld bytes, %.1f per row\n", table.size(), table.columns().size(),
                (long long)bytes, double(bytes) / double(rows));
    if (scan(table) != scanColumns(table)) {
      std::fprintf(stderr, "scan and columns read other values\n");
      return 1;
    }
  }
  // Only for the cases of kdb: the message changes the heap, and so the times of the other cases (glibc's threshold of
  // mmap, the page faults of the records of rows)
  const bool kdb = std::any_of(cases.begin(), cases.end(), [](Kind kind) { return kind >= Kind::Kdb; });
  const auto message = kdb ? std::make_shared<const std::string>(qMessageOf(load(csv))) : nullptr;
  for (const bool keep : {true, false}) {
    if (!kdb) {
      break;
    }
    const int64_t before = liveBytes.load();
    const Table table = fromQ(message, keep);
    const int64_t bytes = liveBytes.load() - before;
    std::printf("from q, %s: %lld bytes, %.1f per row, and the message: %.1f per row\n", keep ? "in place" : "copied",
                (long long)bytes, double(bytes) / double(rows), double(message->size()) / double(rows));
    if (scanColumns(table) != scanColumns(load(csv))) {
      std::fprintf(stderr, "the table from q has other values\n");
      return 1;
    }
  }
  std::unique_ptr<TableDatabase> database = factory != nullptr ? factory() : nullptr;
  const NoTables noTables;
  const RecordSchema schema(RecordInfoOf<BenchRow>::get(), ConfigValue(), noTables, "type BenchRow", "");
  std::vector<BenchRow> records;
  std::vector<RecordSchema::Row> batch;
  std::vector<std::vector<double>> results(cases.size());
  for (int round = 0; round < rounds; ++round) {
    std::printf("round %d:", round + 1);
    for (size_t c = 0; c < cases.size(); ++c) {
      Table table = cases[c] == Kind::Csv || cases[c] == Kind::Kdb || cases[c] == Kind::KdbCopy ? Table()
                    : cases[c] == Kind::KdbColumns                                              ? fromQ(message, true)
                                                                                                : load(csv);
      if (cases[c] == Kind::Query) {
        database->add(table);
      }
      if (cases[c] == Kind::Schema || cases[c] == Kind::Batch) {
        records = table.rows<BenchRow>();
        batch.clear();
        for (const BenchRow &record : records) {
          batch.push_back({{}, &record, sizeof(record)});
        }
      }
      const int64_t start = now();
      switch (cases[c]) {
      case Kind::Csv:
        table = load(csv);
        break;
      case Kind::Scan:
        sink += scan(table);
        break;
      case Kind::Columns:
        sink += scanColumns(table);
        break;
      case Kind::Rows:
        sink += table.rows<BenchRow>().size();
        break;
      case Kind::Schema: {
        Table written = schema.table("t");
        for (const BenchRow &record : records) {
          schema.append(written, {}, &record, sizeof(record));
        }
        sink += written.size();
        break;
      }
      case Kind::Batch: {
        Table written = schema.table("t");
        for (size_t first = 0; first < batch.size(); first += 1000) {
          schema.append(written, std::span(batch).subspan(first, std::min<size_t>(1000, batch.size() - first)));
        }
        sink += written.size();
        break;
      }
      case Kind::Add:
        database->add(table);
        break;
      case Kind::Query:
        sink += database->query("SELECT * FROM t", "").size();
        break;
      case Kind::Kdb:
      case Kind::KdbCopy:
        table = fromQ(message, cases[c] == Kind::Kdb);
        break;
      case Kind::KdbColumns:
        sink += scanColumns(table);
        break;
      }
      const double perRow = double(now() - start) / double(rows);
      results[c].push_back(perRow);
      std::printf(" %s %.1f", Names[int(cases[c])], perRow);
    }
    std::printf("\n");
  }
  std::printf("%-8s %10s %10s %10s   (ns per row)\n", "case", "median", "min", "max");
  for (size_t c = 0; c < cases.size(); ++c) {
    std::vector<double> sorted = results[c];
    std::sort(sorted.begin(), sorted.end());
    std::printf("%-8s %10.1f %10.1f %10.1f\n", Names[int(cases[c])], sorted[sorted.size() / 2], sorted.front(),
                sorted.back());
  }
  return sink == 42 ? 1 : 0;
}
