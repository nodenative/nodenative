#pragma once

#include "DisruptorNode.hpp"
#include "Node.hpp"
#include "RecordText.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// Nodes between the engine and PostgreSQL, with -DNNATIVE_POSTGRESQL=ON (libpq), see doc/engine/postgresql.md:
///
///   PgPublisher   writes the messages of its names into tables, by COPY: every message, or the latest of each
///                         symbol
///   PgSubscriber  publishes the rows of tables, then each change of them: logical replication (pgoutput)
///
/// A table has a column per value of the record, named as in a CSV ("price", "inner.x", "values.0", RecordText.hpp),
/// and a column symbol: the name of the message's symbol. Records with NN_FIELDS. PgPublisher's columns may also name
/// paths (pg::Path): fields of the symbols that symbol ID fields name, elements of arrays ("legs[1].qty",
/// "legs[].qty"), also of the arrays of a vector message. A table that exists may have columns of other types: the type
/// of each picks how its values go in and come out (pg::writeCast(), pg::readable()), or fails the start.
///
/// libpq runs on the node's thread and never blocks it once the engine runs; before, the node checks its tables, and a
/// database that can't be reached fails the start.

namespace native {
class Timer;
} // namespace native

namespace native::engine {

class SymbolStore;

namespace pg {
class Link;
struct Change;
struct Value;
} // namespace pg

/// Writes messages into tables. Params: connection (a conninfo of libpq: "host=db dbname=desk user=engine", or a
/// postgresql:// URI; libpq reads the password from PGPASSWORD or ~/.pgpass), messages (a map of message names to
/// {table, mode}: append writes every message, latest keeps one row per symbol; table is the name in lower case by
/// default, and may have a schema: "md.quotes"), symbols (the type of the symbol table that names the symbols, main
/// by default), create (true: creates the tables that don't exist), maxPending (rows of append waiting while the
/// database is slow or gone; those beyond are dropped and counted, 1000000), reconnect (1s), capacity (ring slots,
/// 4096), fullDisruptorReport, fullDisruptorInterval.
///
/// Messages go into a ring on the thread of their publisher; the node's thread (give it one) takes them and writes
/// them in one transaction, a COPY per table. While a transaction runs, the next one gathers what comes: batches grow
/// when the database is slow. latest writes the latest message of each symbol of the batch, with INSERT ... ON
/// CONFLICT (symbol) DO UPDATE from a COPY into a temporary table. A transaction that the server refuses is logged
/// and its rows counted as failed; one interrupted by a lost connection is written again after the reconnect, so a
/// row of append may be written twice.
class PgPublisherNode : public DisruptorNode {
public:
  PgPublisherNode(Engine &engine, const NodeConfig &config);
  ~PgPublisherNode() override;

  /// Rows committed
  uint64_t written() const { return _written.load(std::memory_order_relaxed); }
  /// Transactions committed
  uint64_t transactions() const { return _transactions.load(std::memory_order_relaxed); }
  /// Rows of append dropped: more than maxPending waited
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Rows of transactions that the server refused
  uint64_t failed() const { return _failed.load(std::memory_order_relaxed); }
  /// Connections lost (or refused) since the start
  uint64_t disconnections() const { return _disconnections.load(std::memory_order_relaxed); }
  /// "postgresql publisher toDb: Executions -> executions (append), Positions -> positions (latest); thread db"
  std::string describe() const override;
  const char *kindName() const override { return "postgresql publisher"; }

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
  struct Batch;
  enum class Phase { Disconnected, Connecting, Setup, Idle, Writing };
  enum class Mode { Append, Latest };

  template <bool Report> static void forwardAndWake(void *context, SymbolId symbol, const void *msg);
  Table tableOf(const std::string &message, const MsgInfo &info);
  /// record: size bytes, with its arrays
  void encodeRow(std::string &out, const Table &table, SymbolId symbol, const std::byte *record, uint64_t size) const;
  std::string createSql(const Table &table) const;
  std::string setupSql() const;
  /// Checks that the table has the columns, of types that take the values: their casts
  void checkTable(Table &table);
  /// The poller: messages from the ring, then the connection
  bool step();
  bool takeMessages();
  bool drive();
  void startBatch();
  bool advanceBatch();
  void endBatch(bool committed);
  void lose(const std::string &why);

  std::string _conninfo;
  std::vector<std::unique_ptr<Table>> _tables; // by Carried index (nullptr: none)
  std::vector<std::string> _configured;        // message names of the config, in order
  SymbolStore *_store = nullptr;
  const Field *_symbolName = nullptr; // the field name of the store's records
  uint32_t _symbolNameOffset = 0;
  bool _create = true;
  uint64_t _maxPending = 1'000'000;
  util::NanoDuration _reconnect;

  EngineThread *_io = nullptr;
  std::unique_ptr<pg::Link> _link;
  std::optional<util::Disruptor::Subscriber> _reader;
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _ticker;
  Phase _phase = Phase::Disconnected;
  std::chrono::steady_clock::time_point _retryAt{};
  std::unique_ptr<Batch> _batch; // the transaction in flight, or the one to write again
  uint64_t _pendingRows = 0;     // of append, waiting
  bool _stopping = false;
  std::string _lastError; // logged once until another

  std::atomic<uint64_t> _written{0}, _transactions{0}, _dropped{0}, _failed{0}, _disconnections{0};
};

/// Publishes the rows of tables, then their changes. Params: connection (as the publisher's), tables (a map of tables
/// to {message, type, symbol}: the message name it publishes, its record type, and the column with the name of the
/// symbol, "symbol" by default; a table may have a schema), symbols (the type of the symbol table where the symbols
/// are found or added, main by default), unknownSymbols (add, the default: a symbol that the table doesn't have is
/// added; ignore: its row is dropped and counted; fail: the first fails the engine), publication (the name of the
/// publication of the tables, which the node creates if it doesn't exist; nn_ and the node's name in lower case by
/// default), reconnect (1s), status (how often it tells the server how far it read, 10s), binary (true: the values
/// in binary, those of the changes from PostgreSQL 14, if every column of a field has a reader, pg::binaryReader();
/// false: as text).
///
/// At the start, and again after a lost connection, it creates a temporary replication slot, reads the tables in its
/// snapshot and publishes each row, then publishes each change committed after it: inserts and updates (the new row).
/// Deletes and truncates are counted, not published. A column of the record that the table doesn't have is 0; a row
/// whose value doesn't fit its field is dropped and counted. The server needs wal_level=logical, and the user the
/// REPLICATION attribute (or to be the owner of the tables, to create the publication).
class PgSubscriberNode : public NodeBase {
public:
  PgSubscriberNode(Engine &engine, const NodeConfig &config);
  ~PgSubscriberNode() override;

  /// Rows published: those of the snapshots, then the changes
  uint64_t received() const { return _received.load(std::memory_order_relaxed); }
  /// Rows not published: a value that doesn't fit, a symbol table full
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Rows that name a symbol our tables don't have, by their symbol (unknownSymbols: ignore or fail) or a text of a
  /// symbol ID field (counted in dropped() with add): not published; with fail, the first fails the engine
  uint64_t unknownSymbols() const { return _unknown.load(std::memory_order_relaxed); }
  /// Rows deleted (and truncates), not published
  uint64_t deleted() const { return _deleted.load(std::memory_order_relaxed); }
  /// Snapshots read: 1 after the start, one more after each lost connection
  uint64_t snapshots() const { return _snapshots.load(std::memory_order_relaxed); }
  /// The snapshot was read and the changes come
  bool streaming() const { return _streaming.load(std::memory_order_acquire); }
  /// The rows of the snapshot came in binary values (param binary), not as text: after streaming()
  bool binarySnapshot() const { return _binarySnapshot.load(std::memory_order_relaxed); }
  /// The changes came in binary values: known at the first one
  bool binaryStream() const { return _binaryStream.load(std::memory_order_relaxed); }
  uint64_t disconnections() const { return _disconnections.load(std::memory_order_relaxed); }

  void init() override;
  void preStartPublish() override;
  void startPublish() override;
  void preStopPublish() override;

private:
  struct Source;
  enum class Phase { Disconnected, Connecting, Slot, Snapshot, StartStream, Streaming };

  void checkSources();
  bool step();
  bool drive();
  bool readSlot();
  bool readSnapshot();
  bool readStream();
  void apply(const pg::Change &change);
  /// Publishes a row of a source: the values of the table's columns, in their order
  void publishRow(Source &source, const std::vector<pg::Value> &values);
  /// A row not published: counted, and logged once until another error
  void drop(const Source &source, std::string_view what);
  /// A row that names a symbol of unknownSymbols (symbol: its type and text): counted, and with fail, fails the engine
  void unknown(const Source &source, const std::string &symbol);
  /// The binary value of column i into the field at p
  void readBinary(const Source &source,
                  size_t i,
                  const Field &field,
                  std::byte *p,
                  std::string_view bytes,
                  const std::string &path);
  void lose(const std::string &why);
  bool sendStatus();

  std::string _conninfo, _publication, _slot;
  std::vector<std::unique_ptr<Source>> _sources;
  SymbolStore *_store = nullptr;
  util::NanoDuration _reconnect, _status;
  bool _binary = true;
  bool _streamKnown = false; // _binaryStream: a change came
  EngineThread *_io = nullptr;
  std::unique_ptr<pg::Link> _stream; // the replication connection
  std::unique_ptr<pg::Link> _query;  // the snapshot's
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _ticker;
  Phase _phase = Phase::Disconnected;
  std::chrono::steady_clock::time_point _retryAt{}, _statusAt{};
  size_t _snapshotStep = 0;                   // 0: the transaction starts, then each table, then its end
  std::vector<pg::Value> _values;             // of a row of the snapshot
  uint64_t _acknowledged = 0, _committed = 0; // LSN
  const Field *_symbolName = nullptr;         // the field name of the store's records
  uint32_t _symbolNameOffset = 0;
  std::vector<uint64_t> _symbolKey; // a symbol record, aligned
  std::vector<uint64_t> _row;       // a message record, aligned
  std::unique_ptr<pg::Change> _change;
  std::string _lastError;
  UnknownSymbols _unknownSymbols = UnknownSymbols::Add;

  std::atomic<uint64_t> _received{0}, _dropped{0}, _deleted{0}, _snapshots{0}, _disconnections{0}, _unknown{0};
  std::atomic<bool> _streaming{false}, _binarySnapshot{false}, _binaryStream{false};
};

} // namespace native::engine
