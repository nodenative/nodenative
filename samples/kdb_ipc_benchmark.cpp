// The IPC of kdb+ without a socket (src/engine/KdbIpc.cpp): what a publisher writes for a batch of trades,
// .u.upd[`trade; columns] as tick.q takes it, and what a subscriber reads of one: the message checked (check), then
// every value of its columns (read, the check included). Per row, for batches of 1, 16, 256 and 4096 rows. Then q's
// compression of the batch of 4096 rows and its expansion.
//
// usage: kdb_ipc_benchmark [ROUNDS]   (the median of ROUNDS, 25 by default). The machine must be idle: check uptime.

#include "../src/engine/KdbIpc.hpp" // internal

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace native::engine::kdb;

namespace {

struct Trade {
  int64_t time; ///< nanoseconds since 2000-01-01
  std::string_view sym;
  double price;
  int64_t size;
};

constexpr std::string_view Syms[] = {"AAPL", "MSFT", "IBM", "GOOG", "AMZN", "META", "NVDA", "TSLA"};
constexpr int RowsPerRound = 1 << 16; // each size: as many batches as make these rows

std::vector<Trade> trades(size_t count) {
  std::vector<Trade> rows;
  uint64_t state = 1;
  for (size_t i = 0; i < count; ++i) {
    state = state * 6364136223846793005u + 1442695040888963407u;
    rows.push_back({851558400000000000 + int64_t(i) * 1237, Syms[state >> 61], 100 + double(state >> 54) / 64,
                    int64_t(state >> 57) * 100});
  }
  return rows;
}

void write(std::string &out, std::span<const Trade> rows) {
  out.clear();
  Writer writer(out);
  writer.begin(MessageType::Async);
  writer.list(3);
  writer.chars(".u.upd");
  writer.symbol("trade");
  writer.list(4);
  const auto count = uint32_t(rows.size());
  std::byte *times = writer.vector(Type::Timestamp, count);
  for (uint32_t i = 0; i < count; ++i) {
    std::memcpy(times + 8 * i, &rows[i].time, 8);
  }
  writer.symbols(count);
  for (const Trade &row : rows) {
    writer.symbolItem(row.sym);
  }
  std::byte *prices = writer.vector(Type::Float, count);
  for (uint32_t i = 0; i < count; ++i) {
    std::memcpy(prices + 8 * i, &rows[i].price, 8);
  }
  std::byte *sizes = writer.vector(Type::Long, count);
  for (uint32_t i = 0; i < count; ++i) {
    std::memcpy(sizes + 8 * i, &rows[i].size, 8);
  }
  writer.end();
}

/// Every value of the columns, summed so that the compiler keeps the reads
int64_t read(std::span<const std::byte> message) {
  const Object update = readMessage(message);
  const Object columns = update.objects()[2];
  auto column = columns.objects().begin();
  int64_t sum = 0;
  for (uint32_t i = 0; i < column->size(); ++i) {
    sum += column->at<int64_t>(i);
  }
  ++column;
  for (const std::string_view sym : column->symbols()) {
    sum += int64_t(sym.size());
  }
  ++column;
  for (uint32_t i = 0; i < column->size(); ++i) {
    sum += int64_t(column->at<double>(i));
  }
  ++column;
  for (uint32_t i = 0; i < column->size(); ++i) {
    sum += column->at<int64_t>(i);
  }
  return sum;
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

template <class F> double nanosPerRow(int batches, size_t rows, F &&f) {
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < batches; ++i) {
    f();
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  return double(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) / double(batches * rows);
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 25;
  const std::vector<Trade> rows = trades(4096);
  std::string message;
  std::string other;
  int64_t sum = 0;
  std::printf("%-10s %8s %16s %16s %16s %12s\n", "rows", "bytes", "write (ns/row)", "check (ns/row)", "read (ns/row)",
              "read (ns)");
  for (const size_t size : {size_t(1), size_t(16), size_t(256), size_t(4096)}) {
    const std::span<const Trade> batch(rows.data(), size);
    const int batches = RowsPerRound / int(size);
    std::vector<double> written;
    std::vector<double> checks;
    std::vector<double> reads;
    for (int round = 0; round <= rounds; ++round) { // round 0 warms up
      const double w = nanosPerRow(batches, size, [&] { write(message, batch); });
      const double c =
          nanosPerRow(batches, size, [&] { sum += readMessage(std::as_bytes(std::span(message))).size(); });
      const double r = nanosPerRow(batches, size, [&] { sum += read(std::as_bytes(std::span(message))); });
      if (round > 0) {
        written.push_back(w);
        checks.push_back(c);
        reads.push_back(r);
      }
    }
    std::printf("%-10zu %8zu %16.2f %16.2f %16.2f %12.0f\n", size, message.size(), median(written), median(checks),
                median(reads), median(reads) * double(size));
  }

  write(message, rows);
  const std::span<const std::byte> plain = std::as_bytes(std::span(message));
  std::string compressed;
  if (!compress(plain, compressed)) {
    std::fprintf(stderr, "the batch doesn't compress to half\n");
    return 1;
  }
  const std::span<const std::byte> packed = std::as_bytes(std::span(compressed));
  constexpr int Batches = RowsPerRound / 4096;
  std::vector<double> compressions;
  std::vector<double> expansions;
  for (int round = 0; round <= rounds; ++round) {
    const double c = nanosPerRow(Batches, 4096, [&] { sum += compress(plain, other) ? 1 : 0; });
    const double u = nanosPerRow(Batches, 4096, [&] { uncompress(packed, other, plain.size()); });
    if (round > 0) {
      compressions.push_back(c);
      expansions.push_back(u);
    }
  }
  if (other != message) {
    std::fprintf(stderr, "the batch expands to other bytes\n");
    return 1;
  }
  const double bytesPerRow = double(plain.size()) / 4096;
  std::printf("\n4096 rows: %zu bytes compressed to %zu (%.0f%%)\n", plain.size(), compressed.size(),
              100.0 * double(compressed.size()) / double(plain.size()));
  std::printf("%-10s %18s %18s\n", "", "(ns/row)", "(MB/s)");
  std::printf("%-10s %18.2f %18.0f\n", "compress", median(compressions), bytesPerRow / median(compressions) * 1000);
  std::printf("%-10s %18.2f %18.0f\n", "uncompress", median(expansions), bytesPerRow / median(expansions) * 1000);
  std::printf("(checksum %lld)\n", static_cast<long long>(sum));
}
