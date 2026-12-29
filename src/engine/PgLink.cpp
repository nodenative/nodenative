#include "PgLink.hpp"

#include "PgWire.hpp"

#include <array>
#include <poll.h>
#include <stdexcept>

namespace native::engine::pg {

namespace {

/// The server's messages end with a newline, and may have more lines (DETAIL, HINT): one line for a log
std::string oneLine(const char *message) {
  std::string text = message == nullptr ? "" : message;
  while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) {
    text.pop_back();
  }
  for (char &c : text) {
    if (c == '\n') {
      c = ' ';
    }
  }
  return text;
}

void logNotice(void *logger, const char *message) {
  try { // libpq calls it: nothing may cross it
    NN_LOG_INFO(static_cast<log::Logger *>(logger), "postgresql: {}", oneLine(message));
  } catch (...) {
  }
}

} // namespace

Link::Link(EngineThread &io, log::Logger *logger, std::string conninfo, std::string applicationName, bool replication)
    : _io(io), _logger(logger), _conninfo(std::move(conninfo)), _applicationName(std::move(applicationName)),
      _replication(replication) {}

PGconn *Link::start(bool wait) {
  // Those before dbname are defaults that the conninfo may change; those after it, the nodes need
  const std::string options(SessionOptions);
  std::array<const char *, 7> keywords{
      "connect_timeout", "application_name", "dbname", "options", nullptr, nullptr, nullptr};
  std::array<const char *, 7> values{
      "10", _applicationName.c_str(), _conninfo.c_str(), options.c_str(), nullptr, nullptr, nullptr};
  if (_replication) {
    keywords[4] = "replication";
    values[4] = "database";
  }
  return wait ? PQconnectdbParams(keywords.data(), values.data(), 1)
              : PQconnectStartParams(keywords.data(), values.data(), 1);
}

std::string Link::connectionError() const {
  std::string message = oneLine(PQerrorMessage(_conn));
  return message.empty() ? "the connection failed" : message;
}

std::string Link::messageOf(const PGresult *result) { return oneLine(PQresultErrorMessage(result)); }

void Link::connectNow() {
  close();
  _conn = start(true);
  if (_conn == nullptr || PQstatus(_conn) != CONNECTION_OK) {
    const std::string why = _conn == nullptr ? "libpq can't allocate a connection" : connectionError();
    close();
    throw std::runtime_error("postgresql: " + why);
  }
  PQsetNoticeProcessor(_conn, &logNotice, _logger);
  _state = State::Ready;
}

Result Link::execNow(const std::string &sql) {
  Result result(PQexec(_conn, sql.c_str()));
  const ExecStatusType status = result == nullptr ? PGRES_FATAL_ERROR : PQresultStatus(result.get());
  if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
    throw std::runtime_error("postgresql: " + (result == nullptr ? connectionError() : messageOf(result.get())));
  }
  return result;
}

void Link::goOn() {
  if (PQsetnonblocking(_conn, 1) != 0) {
    fail(connectionError());
    return;
  }
  _fd = PQsocket(_conn);
  watch(false);
}

void Link::connect() {
  close();
  _conn = start(false);
  if (_conn == nullptr || PQstatus(_conn) == CONNECTION_BAD) {
    _state = State::Failed;
    _error = _conn == nullptr ? "libpq can't allocate a connection" : connectionError();
    return;
  }
  PQsetNoticeProcessor(_conn, &logNotice, _logger);
  _state = State::Connecting;
  _polling = PGRES_POLLING_WRITING; // libpq's protocol: wait until the socket is writable, then call PQconnectPoll
  _fd = PQsocket(_conn);
  watch(true);
}

void Link::watch(bool writable) {
  if (_fd < 0) {
    return;
  }
  _writable = writable;
  _io.watch(_fd, true, writable);
}

bool Link::step() {
  switch (_state) {
  case State::Closed:
  case State::Failed:
    return false;
  case State::Connecting: {
    // Only when the socket is ready for what libpq waits for: called before a connect ends, libpq takes the socket as
    // connected, its first message stays in its buffer, and both sides wait to read
    if (_fd >= 0) {
      pollfd ready{_fd, short(_polling == PGRES_POLLING_WRITING ? POLLOUT : POLLIN), 0};
      if (::poll(&ready, 1, 0) == 0) {
        return false;
      }
    }
    // libpq may close the socket and open another one (the next address of the host, a retry without encryption),
    // which may get the same number: its poll would then be of a closed socket. Unwatched while it is still open.
    if (_fd >= 0) {
      _io.unwatch(_fd);
      _fd = -1;
    }
    _polling = PQconnectPoll(_conn);
    if (_polling == PGRES_POLLING_FAILED) {
      fail(connectionError());
      return true;
    }
    _fd = PQsocket(_conn);
    if (_polling == PGRES_POLLING_OK) {
      if (PQsetnonblocking(_conn, 1) != 0) {
        fail(connectionError());
        return true;
      }
      _state = State::Ready;
      watch(false);
      return true;
    }
    watch(_polling == PGRES_POLLING_WRITING);
    return false;
  }
  case State::Ready:
    break;
  }
  bool did = false;
  if (_flushPending) {
    const int flushed = PQflush(_conn);
    if (flushed < 0) {
      fail(connectionError());
      return true;
    }
    did = flushed == 0;
    _flushPending = flushed == 1;
  }
  if (PQconsumeInput(_conn) == 0) {
    fail(connectionError());
    return true;
  }
  if (_flushPending != _writable) {
    watch(_flushPending);
  }
  return did;
}

bool Link::send(const std::string &sql, bool binary) {
  // Without parameters, but in binary: the extended protocol, one command
  if ((binary ? PQsendQueryParams(_conn, sql.c_str(), 0, nullptr, nullptr, nullptr, nullptr, 1)
              : PQsendQuery(_conn, sql.c_str())) == 0) {
    fail(connectionError());
    return false;
  }
  _flushPending = true;
  return true;
}

Link::Put Link::put(int result) {
  if (result < 0) {
    fail(connectionError());
    return Put::Error;
  }
  _flushPending = true; // step() sends it, or what made the buffer full
  return result == 1 ? Put::Queued : Put::Later;
}

Link::Put Link::putCopyData(std::string_view data) { return put(PQputCopyData(_conn, data.data(), int(data.size()))); }

Link::Put Link::putCopyEnd() { return put(PQputCopyEnd(_conn, nullptr)); }

void Link::fail(std::string why) {
  _state = State::Failed;
  _error = std::move(why);
}

void Link::close() {
  if (_fd >= 0) {
    _io.unwatch(_fd);
    _fd = -1;
  }
  if (_conn != nullptr) {
    PQfinish(_conn);
    _conn = nullptr;
  }
  _state = State::Closed;
  _writable = false;
  _flushPending = false;
}

std::vector<std::pair<std::string, ColumnType>> columnTypes(Link &link, std::string_view relation) {
  const Result result = link.execNow(columnTypesSql(relation));
  std::vector<std::pair<std::string, ColumnType>> columns;
  for (int i = 0; i < PQntuples(result.get()); ++i) {
    const auto text = [&](int k) { return std::string_view(PQgetvalue(result.get(), i, k)); };
    ColumnType type;
    type.name = text(1);
    type.oid = uint32_t(std::stoul(std::string(text(2))));
    type.category = text(3).empty() ? ' ' : text(3)[0];
    type.element = uint32_t(std::stoul(std::string(text(4))));
    type.elementCategory = text(5).empty() ? ' ' : text(5)[0];
    type.declared = uint32_t(std::stoul(std::string(text(6))));
    columns.emplace_back(std::string(text(0)), std::move(type));
  }
  return columns;
}

} // namespace native::engine::pg
