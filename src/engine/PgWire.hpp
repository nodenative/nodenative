#pragma once

// What the PostgreSQL nodes (PgNodes.hpp) read and write, without a server: the messages of logical
// replication (pgoutput, protocol version 1) and of its stream, and the values of record fields in the text forms of
// PostgreSQL. Internal: not installed with the headers.

#include "native/engine/Fields.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {
class SymbolTables;
}

namespace native::engine::pg {

/// The type OIDs of PostgreSQL that the nodes read differently from a text
enum Oid : uint32_t {
  BoolOid = 16,
  Int8Oid = 20,
  Int2Oid = 21,
  Int4Oid = 23,
  Float4Oid = 700,
  Float8Oid = 701,
  TimestampOid = 1114,
  TimestamptzOid = 1184,
  IntervalOid = 1186,
};

/// The settings of the nodes' sessions, for the text forms below: libpq's "options"
constexpr std::string_view SessionOptions = "-c DateStyle=ISO -c TimeZone=UTC -c IntervalStyle=iso_8601";

// The stream of logical replication, in a COPY BOTH

/// Microseconds since 2000-01-01, the clock of the replication protocol
int64_t pgNow();

/// A message of the server: XLogData ('w') carries a pgoutput message, a keepalive ('k') may ask for a status
struct StreamMessage {
  enum class Kind { XLogData, Keepalive } kind;
  uint64_t walEnd = 0;
  bool replyRequested = false;
  std::span<const std::byte> data; ///< XLogData: the pgoutput message
};
/// False for a message that is not one of these, or too short
bool readStreamMessage(std::span<const std::byte> bytes, StreamMessage &message);
/// The standby status update ('r'): received, flushed and applied up to lsn
std::string standbyStatus(uint64_t lsn, int64_t now);

// pgoutput

struct Column {
  std::string name;
  uint32_t type = 0; ///< OID
};
struct Relation {
  uint32_t id = 0;
  std::string schema, name;
  std::vector<Column> columns;
};
/// A value of a tuple: kind 'n' null, 'u' an unchanged TOAST value (not sent), 't' text
struct Value {
  char kind = 'n';
  std::string_view text;
};
/// One message. Reused from one to the next: decode() keeps the capacity of values.
struct Change {
  enum class Kind { Begin, Commit, Relation, Insert, Update, Delete, Truncate, Other } kind = Kind::Other;
  uint32_t relation = 0;     ///< Insert, Update, Delete
  std::vector<Value> values; ///< Insert, Update: the new row. Delete: the key (or the old row). Views into the message.
  uint64_t endLsn = 0;       ///< Commit: where the transaction ends, to acknowledge
  Relation described;        ///< Relation
};
/// Decodes a pgoutput message: false for one that is not valid, and error says why
bool decode(std::span<const std::byte> data, Change &change, std::string &error);

// Values

/// The type of a column for a field: boolean, smallint, integer, bigint, numeric(20,0) (uint64), real, double
/// precision, text, timestamptz, interval
std::string_view columnType(const Field &field);
/// "name", with its quotes doubled
void appendIdentifier(std::string &out, std::string_view name);
/// 'text', with its quotes doubled
void appendLiteral(std::string &out, std::string_view text);
/// The value of the field at p in the text format of COPY (tab between values, a line per row). A string goes up to
/// its first 0, with backslash, tab, newline and carriage return escaped. A time in ISO 8601, a duration as
/// PT<seconds>S: PostgreSQL keeps microseconds of both.
void appendCopyValue(std::string &out, const Field &field, const void *p);
/// A text in a row of COPY ... FROM STDIN, escaped
void appendCopyText(std::string &out, std::string_view text);
/// Sets the field at p from the text of a value of PostgreSQL of type oid, in the session's settings
/// (SessionOptions): t and f, NaN and Infinity, a time with +00, an interval in ISO 8601 (without months or years),
/// an integer of nanoseconds for a time or a duration. Other texts as in a CSV (setFieldText). Throws
/// std::invalid_argument "path: why".
void setFieldFromText(const Field &field,
                      void *p,
                      std::string_view text,
                      uint32_t oid,
                      const std::string &path,
                      const SymbolTables *tables = nullptr);
/// An interval of PostgreSQL in ISO 8601: P1DT2H3M4.5S, PT-1.5S, P-1DT2H (a sign per part). False with months or
/// years (no fixed length) or another text.
bool parseInterval(std::string_view text, int64_t &nanos);

} // namespace native::engine::pg
