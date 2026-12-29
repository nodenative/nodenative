#pragma once

// A connection of libpq for the PostgreSQL nodes (PgNodes.hpp). Internal: not installed with the headers.

#include "PgWire.hpp"
#include "native/engine/EngineThread.hpp"
#include "native/log.hpp"

#include <libpq-fe.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace native::engine::pg {

/// A result of libpq, cleared by its destructor
struct ResultDeleter {
  void operator()(PGresult *result) const { PQclear(result); }
};
using Result = std::unique_ptr<PGresult, ResultDeleter>;

/// A connection on the thread of a node, which it never blocks once the engine runs: libpq in non-blocking mode,
/// its socket watched by the thread (libuv mode) or read in each round (busy mode). The session has SessionOptions
/// (PgWire.hpp): times in UTC and ISO 8601. The notices of the server go to the node's log.
class Link {
public:
  enum class State { Closed, Connecting, Ready, Failed };

  Link(EngineThread &io, log::Logger *logger, std::string conninfo, std::string applicationName, bool replication);
  ~Link() { close(); }
  Link(const Link &) = delete;
  Link &operator=(const Link &) = delete;

  /// Connects and waits (connect_timeout of the conninfo, 10 s by default): for the checks before the start, on the
  /// node's thread. Throws std::runtime_error "postgresql: why".
  void connectNow();
  /// Runs SQL and waits, on a connection of connectNow(): throws std::runtime_error with the server's message
  Result execNow(const std::string &sql);
  /// After the checks: the connection goes on without blocking
  void goOn();

  /// Starts connecting without waiting: step() goes on. State Failed if libpq can't start.
  void connect();
  /// In a poller of the thread: advances the connection, sends what libpq holds and reads what came. True if it did
  /// something. Then state() may be Failed, and error() says why.
  bool step();
  /// Sends a query without waiting: false (and Failed) if libpq refuses it. binary: its rows in binary values (pg::
  /// binaryReader()), one command only
  bool send(const std::string &sql, bool binary = false);
  /// Queues COPY data without waiting, which libpq copies: Queued, Later when its buffer is full (call again after a
  /// step()), or Error (and Failed)
  enum class Put { Queued, Later, Error };
  Put putCopyData(std::string_view data);
  Put putCopyEnd();
  /// A result is ready: PQgetResult() won't wait
  bool resultReady() { return !PQisBusy(_conn); }
  Result nextResult() { return Result(PQgetResult(_conn)); }
  /// Fails the connection: Failed, with why
  void fail(std::string why);
  /// Unwatches its socket and closes it: Closed
  void close();

  State state() const { return _state; }
  const std::string &error() const { return _error; }
  PGconn *get() { return _conn; }
  /// The server's message of a result that failed, on one line
  static std::string messageOf(const PGresult *result);

private:
  /// Connects without waiting, or with: libpq's arrays of keywords
  PGconn *start(bool wait);
  void watch(bool writable);
  Put put(int result);
  /// libpq's message of the connection, on one line
  std::string connectionError() const;

  EngineThread &_io;
  log::Logger *_logger;
  std::string _conninfo, _applicationName;
  bool _replication;
  PGconn *_conn = nullptr;
  State _state = State::Closed;
  std::string _error;
  int _fd = -1;               // watched
  bool _writable = false;     // watched for writes
  bool _flushPending = false; // libpq holds output
  PostgresPollingStatusType _polling = PGRES_POLLING_WRITING;
};

/// The columns of a table and their types, in their order (columnTypesSql()), with execNow(): none for a table that
/// doesn't exist. relation: an SQL expression of the table's oid.
std::vector<std::pair<std::string, ColumnType>> columnTypes(Link &link, std::string_view relation);

} // namespace native::engine::pg
