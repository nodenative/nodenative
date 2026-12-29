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
class SymbolStore;
class SymbolTables;
} // namespace native::engine

namespace native::engine::pg {

/// The type OIDs of PostgreSQL that the nodes read or write differently from a text
enum Oid : uint32_t {
  BoolOid = 16,
  NameOid = 19,
  Int8Oid = 20,
  Int2Oid = 21,
  Int4Oid = 23,
  TextOid = 25,
  JsonOid = 114,
  Float4Oid = 700,
  Float8Oid = 701,
  BpcharOid = 1042,
  VarcharOid = 1043,
  DateOid = 1082,
  TimestampOid = 1114,
  TimestamptzOid = 1184,
  IntervalOid = 1186,
  NumericOid = 1700,
  JsonbOid = 3802,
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
/// A value of a tuple: kind 'n' null, 'u' an unchanged TOAST value (not sent), 't' text, 'b' binary (binaryReader())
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
/// (SessionOptions): t and f (1 and 0 for a number), NaN and Infinity, a time with +00 or a date, an interval in ISO
/// 8601 (without months or years), an integer (or numeric) of nanoseconds for a time or a duration, of the ID for a
/// SymbolIdOf. Other texts as in a CSV (setFieldText). Throws std::invalid_argument "path: why".
void setFieldFromText(const Field &field,
                      void *p,
                      std::string_view text,
                      uint32_t oid,
                      const std::string &path,
                      const SymbolTables *tables = nullptr);
/// An interval of PostgreSQL in ISO 8601: P1DT2H3M4.5S, PT-1.5S, P-1DT2H (a sign per part). False with months or
/// years (no fixed length) or another text.
bool parseInterval(std::string_view text, int64_t &nanos);

// Binary values: the forms of PostgreSQL's send functions, which PgSubscriber asks for

/// Reads the binary value of a column of type oid into the field at p, as setFieldFromText() reads its text: the
/// same values and errors, but for a time or an interval out of range, which it doesn't show. Throws
/// std::invalid_argument "path: why".
using BinaryReader = void (*)(const Field &field,
                              void *p,
                              std::string_view bytes,
                              uint32_t oid,
                              const std::string &path,
                              const SymbolTables *tables);
/// The reader of the binary values of a column into field, chosen once per column (oid: its type, a domain's base
/// type; category: typcategory, S a string, E an enum, 0 if unknown). Readers: the texts (text, varchar, char, name,
/// an enum, json: their bytes are their text) and jsonb, smallint, integer, bigint and numeric into any field; bool
/// into a number; real and double precision into a float; timestamp(tz) and date into a time; interval into a duration.
/// nullptr for another column, read as text: a type without a reader here (an array, a uuid...), or into another
/// field (its text is PostgreSQL's: t for true, a time into a string).
BinaryReader binaryReader(const Field &field, uint32_t oid, char category);
/// The text of a numeric's binary value, as PostgreSQL writes it (numeric_out): -12.50, 0.001, NaN, Infinity. False
/// for bytes that aren't one.
bool numericText(std::string_view bytes, std::string &text);

// Columns of other types than columnType() of their field

/// The type of a column of a table, from pg_type: that of a domain is its base type's
struct ColumnType {
  std::string name;         ///< format_type(): "bigint", "text[]", "character varying(8)"
  uint32_t oid = 0;         ///< of the type
  char category = 0;        ///< typcategory: S string, A array, E enum, N numeric...
  uint32_t element = 0;     ///< an array: the type of its elements
  char elementCategory = 0; ///< and its typcategory
  uint32_t declared = 0;    ///< the column's own type: a domain's, else oid
};
/// A query of the columns of a table in their order: attname, then the fields of ColumnType in their order.
/// relation: an SQL expression of the table's oid, "to_regclass('t')"
std::string columnTypesSql(std::string_view relation);

/// How a value goes into a column: as the text of its field (appendCopyValue), or in another form
enum class Cast : uint8_t {
  Text,   ///< its text; a SymbolIdOf: the name of its symbol
  Number, ///< a Bool: 0 or 1
  Nanos,  ///< a Timestamp or a Duration: its nanoseconds
  Id,     ///< a SymbolIdOf: the ID of its symbol
  Json,   ///< a value of JSON (detail::appendJsonValue); a SymbolIdOf: the name of its symbol
};
/// How PgPublisher writes a value of field into a column of type: false if the column can't take it. A String goes
/// into any column, whose type reads its text. many: all the elements of an array ([] in a path), which an array of
/// a type that takes an element takes (cast: of each), a text (the array's text) or a JSON column (a JSON array).
bool writeCast(const Field &field, const ColumnType &type, bool many, Cast &cast);
/// False if PgSubscriber can't read a column of type into field (setFieldFromText())
bool readable(const Field &field, const ColumnType &type);
/// The value of the field at p in the text of COPY, as cast says. names: the table of the symbols of a SymbolIdOf,
/// for Text and Json (else the ID). \N for UndefinedSymbol, or an ID past names.
void appendCopyCast(std::string &out, const Field &field, const void *p, Cast cast, const SymbolStore *names);
/// The same, as an element of an array, before the escape of COPY: of PostgreSQL ({1,"a b",NULL}), of JSON with Json
void appendElement(std::string &out, const Field &field, const void *p, Cast cast, const SymbolStore *names);
/// NULL as an element: of PostgreSQL or, with Json, of JSON
inline std::string_view nullElement(Cast cast) { return cast == Cast::Json ? "null" : "NULL"; }

} // namespace native::engine::pg
