#pragma once

#include "DisruptorNode.hpp"
#include "Node.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Nodes between the engine and DuckDB, with -DNNATIVE_DUCKDB=ON, see doc/engine/duckdb.md:
///
///   DuckDbPublisher  writes the messages of its names into tables of DuckDB: every message, or the latest of each
///                    symbol
///
/// A table has the columns of RecordSchema (doc/engine/tables.md), as PgPublisher's: symbol, the name of the message's
/// symbol, then a column per value of the record ("price", "inner.x", "levels.0"), then a column per path that
/// `columns` adds.

namespace native::engine {

class SymbolStore;

/// Writes messages into tables of DuckDB: of the engine's database, which Engine::query(), the sql tables and the
/// Table plugin of the HTTP server read, or of a file. Params: messages (a map of message names to {table, mode,
/// symbol, columns}, as PgPublisher's: append writes every message, latest keeps one row per symbol; table is the name
/// in lower case by default, and may have a schema: "md.quotes"), file (a .duckdb file, relative to the config file,
/// attached to the engine's database as the name of the file without its extension, and created if it doesn't exist),
/// symbols (the type of the symbol table that names the symbols, main by default), create (true: creates the tables
/// that don't exist), capacity (ring slots, 4096), fullDisruptorReport, fullDisruptorInterval.
///
/// Messages go into a ring on the thread of their publisher; the node's thread (give it one) takes those there,
/// appends them to their tables by chunks, and commits each table. While it writes, the next batch waits in the ring:
/// batches grow when DuckDB is slow. latest writes the latest message of each symbol of the batch, with INSERT ... ON
/// CONFLICT (symbol) DO UPDATE. A batch that DuckDB refuses (a value out of the range of its column, a constraint) is
/// logged and its rows counted as failed.
class DuckDbPublisherNode : public DisruptorNode {
public:
  DuckDbPublisherNode(Engine &engine, const NodeConfig &config);
  ~DuckDbPublisherNode() override;

  /// Rows committed
  uint64_t written() const { return _written.load(std::memory_order_relaxed); }
  /// Commits: one per table of a batch
  uint64_t commits() const { return _commits.load(std::memory_order_relaxed); }
  /// Rows of batches that DuckDB refused
  uint64_t failed() const { return _failed.load(std::memory_order_relaxed); }
  /// Messages of latest without a symbol: they have no row
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// "duckdb publisher toDuck: Executions -> executions (append), Positions -> positions (latest); thread db"
  std::string describe() const override;
  const char *kindName() const override { return "duckdb publisher"; }

protected:
  bool carries(const Dispatcher &dispatcher) override;
  bool needsSubscribers() const override { return false; }
  void subscribeCarried(Dispatcher &dispatcher, Carried &carried) override;
  void preStartReceive() override;
  void startReceive() override;
  void stopReceive() override;
  std::string ownReaderThread() const override { return thread(); }

private:
  struct Table;
  struct Database;
  enum class Mode { Append, Latest };

  template <bool Report> static void forwardAndWake(void *context, SymbolId symbol, const void *msg);
  std::unique_ptr<Table> tableOf(const std::string &message, const MsgInfo &info);
  /// Creates the table, or checks the types of its columns, and opens its appender
  void prepare(Table &table);
  void openAppender(Table &table);
  /// The poller: messages from the ring, then a batch into each table
  bool step();
  bool takeMessages();
  void write(Table &table);
  /// The name of a symbol: the field name of the symbol table, its ID without one, empty (null) for none
  std::string_view symbolName(SymbolId symbol, std::array<char, 20> &digits) const;
  void warnOnce(const std::string &why);

  std::vector<std::unique_ptr<Table>> _tables; // by Carried index (nullptr: none)
  std::vector<std::string> _configured;        // message names of the config, in order
  std::string _file;                           // empty: the engine's database
  std::string _catalog;                        // of the file
  SymbolStore *_store = nullptr;
  const Field *_symbolName = nullptr; // the field name of the store's records
  uint32_t _symbolNameOffset = 0;
  bool _create = true;

  EngineThread *_io = nullptr;
  std::unique_ptr<Database> _database;
  std::optional<util::Disruptor::Subscriber> _reader;
  uint64_t _poller = 0;
  bool _polling = false;
  std::string _lastError; // logged once until another

  std::atomic<uint64_t> _written{0}, _commits{0}, _failed{0}, _dropped{0};
};

} // namespace native::engine
