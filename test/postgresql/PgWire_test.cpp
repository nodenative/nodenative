// What the PostgreSQL nodes read and write, without a server: pgoutput, the replication stream, values as text

#include "../../src/engine/PgWire.hpp"

#include <gtest/gtest.h>
#include <native/engine/RecordText.hpp>
#include <native/engine/Symbol.hpp>

#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

using namespace native::engine;
using native::util::NanoDuration;
using native::util::NanoTimestamp;

namespace {

struct Row {
  bool flag;
  int16_t small;
  int32_t medium;
  int64_t large;
  uint8_t tiny;
  uint64_t huge;
  float single;
  double number;
  char text[8];
  NanoTimestamp time;
  NanoDuration duration;
  NN_FIELDS(Row, flag, small, medium, large, tiny, huge, single, number, text, time, duration)
};

const Field &field(std::string_view name) {
  for (const Field &f : Row::nnFields().fields) {
    if (f.name == name) {
      return f;
    }
  }
  throw std::logic_error("no field " + std::string(name));
}

std::string copyText(const Row &row, std::string_view name) {
  const Field &f = field(name);
  std::string out;
  pg::appendCopyValue(out, f, reinterpret_cast<const std::byte *>(&row) + f.offset);
  return out;
}

void set(Row &row, std::string_view name, std::string_view text, uint32_t oid = 25) {
  const Field &f = field(name);
  pg::setFieldFromText(f, reinterpret_cast<std::byte *>(&row) + f.offset, text, oid, std::string(name));
}

std::string errorOf(Row &row, std::string_view name, std::string_view text, uint32_t oid) {
  try {
    set(row, name, text, oid);
  } catch (const std::invalid_argument &e) {
    return e.what();
  }
  return "no error";
}

/// A message of the protocol, big-endian
class Bytes {
public:
  Bytes &c(char value) {
    _data += value;
    return *this;
  }
  Bytes &n(uint64_t value, int size) {
    for (int i = size - 1; i >= 0; --i) {
      _data += char(value >> (i * 8));
    }
    return *this;
  }
  Bytes &text(std::string_view value) {
    _data += value;
    _data += '\0';
    return *this;
  }
  Bytes &value(std::string_view text) {
    c('t');
    n(text.size(), 4);
    _data += text;
    return *this;
  }
  std::span<const std::byte> span() const { return {reinterpret_cast<const std::byte *>(_data.data()), _data.size()}; }
  std::span<const std::byte> prefix(size_t size) const { return span().first(size); }
  const std::string &data() const { return _data; }

private:
  std::string _data;
};

} // namespace

TEST(PgWire, StreamMessages) {
  Bytes xlog;
  xlog.c('w').n(0x100, 8).n(0x1'0000'0200, 8).n(7, 8).c('B');
  pg::StreamMessage message;
  ASSERT_TRUE(pg::readStreamMessage(xlog.span(), message));
  EXPECT_EQ(message.kind, pg::StreamMessage::Kind::XLogData);
  EXPECT_EQ(message.walEnd, 0x1'0000'0200u);
  ASSERT_EQ(message.data.size(), 1u);
  EXPECT_EQ(char(message.data[0]), 'B');

  Bytes keepalive;
  keepalive.c('k').n(0x300, 8).n(7, 8).c(1);
  ASSERT_TRUE(pg::readStreamMessage(keepalive.span(), message));
  EXPECT_EQ(message.kind, pg::StreamMessage::Kind::Keepalive);
  EXPECT_EQ(message.walEnd, 0x300u);
  EXPECT_TRUE(message.replyRequested);

  EXPECT_FALSE(pg::readStreamMessage(keepalive.prefix(10), message));
  EXPECT_FALSE(pg::readStreamMessage(xlog.prefix(24), message));
  Bytes other;
  other.c('x').n(0, 8);
  EXPECT_FALSE(pg::readStreamMessage(other.span(), message));

  const std::string status = pg::standbyStatus(0x0102030405060708, 9);
  Bytes expected;
  expected.c('r').n(0x0102030405060708, 8).n(0x0102030405060708, 8).n(0x0102030405060708, 8).n(9, 8).c(0);
  EXPECT_EQ(status, expected.data());
}

TEST(PgWire, Pgoutput) {
  pg::Change change;
  std::string error;

  Bytes relation;
  relation.c('R').n(16384, 4).text("public").text("prices").c('d').n(2, 2);
  relation.c(1).text("symbol").n(25, 4).n(uint32_t(-1), 4);
  relation.c(0).text("price").n(701, 4).n(uint32_t(-1), 4);
  ASSERT_TRUE(pg::decode(relation.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Relation);
  EXPECT_EQ(change.described.id, 16384u);
  EXPECT_EQ(change.described.schema, "public");
  EXPECT_EQ(change.described.name, "prices");
  ASSERT_EQ(change.described.columns.size(), 2u);
  EXPECT_EQ(change.described.columns[1].name, "price");
  EXPECT_EQ(change.described.columns[1].type, 701u);

  Bytes insert;
  insert.c('I').n(16384, 4).c('N').n(3, 2).value("AAPL").c('n').c('u');
  ASSERT_TRUE(pg::decode(insert.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Insert);
  EXPECT_EQ(change.relation, 16384u);
  ASSERT_EQ(change.values.size(), 3u);
  EXPECT_EQ(change.values[0].kind, 't');
  EXPECT_EQ(change.values[0].text, "AAPL");
  EXPECT_EQ(change.values[1].kind, 'n');
  EXPECT_EQ(change.values[2].kind, 'u');

  // An update with the old key first: the values are those of the new row
  Bytes update;
  update.c('U').n(16384, 4).c('K').n(1, 2).value("OLD").c('N').n(2, 2).value("NEW").value("1.5");
  ASSERT_TRUE(pg::decode(update.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Update);
  ASSERT_EQ(change.values.size(), 2u);
  EXPECT_EQ(change.values[0].text, "NEW");
  EXPECT_EQ(change.values[1].text, "1.5");

  Bytes erase;
  erase.c('D').n(16384, 4).c('K').n(1, 2).value("AAPL");
  ASSERT_TRUE(pg::decode(erase.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Delete);
  EXPECT_EQ(change.values[0].text, "AAPL");

  Bytes begin;
  begin.c('B').n(1, 8).n(2, 8).n(3, 4);
  ASSERT_TRUE(pg::decode(begin.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Begin);
  Bytes commit;
  commit.c('C').c(0).n(0x10, 8).n(0x20, 8).n(3, 8);
  ASSERT_TRUE(pg::decode(commit.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Commit);
  EXPECT_EQ(change.endLsn, 0x20u);
  Bytes origin;
  origin.c('O').n(1, 8).text("elsewhere");
  ASSERT_TRUE(pg::decode(origin.span(), change, error)) << error;
  EXPECT_EQ(change.kind, pg::Change::Kind::Other);

  // Cut anywhere: refused, never read past the end
  for (size_t size = 1; size < insert.data().size(); ++size) {
    EXPECT_FALSE(pg::decode(insert.prefix(size), change, error)) << size;
  }
  for (size_t size = 1; size < relation.data().size(); ++size) {
    EXPECT_FALSE(pg::decode(relation.prefix(size), change, error)) << size;
  }
  EXPECT_FALSE(pg::decode(commit.prefix(10), change, error));
  Bytes wrongKind;
  wrongKind.c('I').n(1, 4).c('N').n(1, 2).c('x');
  EXPECT_FALSE(pg::decode(wrongKind.span(), change, error));
  EXPECT_EQ(error, "insert: not valid");
}

TEST(PgWire, CopyValues) {
  Row row{};
  row.flag = true;
  row.small = -7;
  row.medium = 123456;
  row.large = std::numeric_limits<int64_t>::min();
  row.tiny = 255;
  row.huge = std::numeric_limits<uint64_t>::max();
  row.single = 0.1f;
  row.number = 0.1;
  std::memcpy(row.text, "a\tb\\c\nd", 8);
  row.time = NanoTimestamp(NanoDuration(1'766'224'800'123'456'789));
  row.duration = NanoDuration(-1'500'000'000);
  EXPECT_EQ(copyText(row, "flag"), "t");
  EXPECT_EQ(copyText(row, "small"), "-7");
  EXPECT_EQ(copyText(row, "medium"), "123456");
  EXPECT_EQ(copyText(row, "large"), "-9223372036854775808");
  EXPECT_EQ(copyText(row, "tiny"), "255");
  EXPECT_EQ(copyText(row, "huge"), "18446744073709551615");
  EXPECT_EQ(copyText(row, "single"), "0.1");
  EXPECT_EQ(copyText(row, "number"), "0.1");
  EXPECT_EQ(copyText(row, "text"), "a\\tb\\\\c\\nd");
  EXPECT_EQ(copyText(row, "time"), "2025-12-20T10:00:00.123456789Z");
  EXPECT_EQ(copyText(row, "duration"), "PT-1.5S");

  row.flag = false;
  row.number = std::numeric_limits<double>::quiet_NaN();
  row.single = -std::numeric_limits<float>::infinity();
  std::memcpy(row.text, "ab\0", 3);
  row.duration = NanoDuration(0);
  EXPECT_EQ(copyText(row, "flag"), "f");
  EXPECT_EQ(copyText(row, "number"), "NaN");
  EXPECT_EQ(copyText(row, "single"), "-Infinity");
  EXPECT_EQ(copyText(row, "text"), "ab");
  EXPECT_EQ(copyText(row, "duration"), "PT0S");
  row.duration = NanoDuration(90'000'000'001);
  EXPECT_EQ(copyText(row, "duration"), "PT90.000000001S");

  EXPECT_EQ(pg::columnType(field("flag")), "boolean");
  EXPECT_EQ(pg::columnType(field("small")), "smallint");
  EXPECT_EQ(pg::columnType(field("medium")), "integer");
  EXPECT_EQ(pg::columnType(field("large")), "bigint");
  EXPECT_EQ(pg::columnType(field("tiny")), "smallint");
  EXPECT_EQ(pg::columnType(field("huge")), "numeric(20,0)");
  EXPECT_EQ(pg::columnType(field("single")), "real");
  EXPECT_EQ(pg::columnType(field("number")), "double precision");
  EXPECT_EQ(pg::columnType(field("text")), "text");
  EXPECT_EQ(pg::columnType(field("time")), "timestamptz");
  EXPECT_EQ(pg::columnType(field("duration")), "interval");

  std::string quoted;
  pg::appendIdentifier(quoted, "inner.\"x\"");
  quoted += ' ';
  pg::appendLiteral(quoted, "it's");
  EXPECT_EQ(quoted, "\"inner.\"\"x\"\"\" 'it''s'");
}

// A SymbolIdOf without the tables of an engine: its ID; from an integer column, an ID too
TEST(PgWire, SymbolIds) {
  struct Refs {
    MainSymbol::Id ref;
    NN_FIELDS(Refs, ref)
  };
  const Field &f = Refs::nnFields().fields[0];
  Refs row{};
  std::string out;
  pg::appendCopyValue(out, f, &row);
  EXPECT_EQ(out, "\\N") << "UndefinedSymbol";
  row.ref = MainSymbol::Id(5);
  out.clear();
  pg::appendCopyValue(out, f, &row);
  EXPECT_EQ(out, "5");
  EXPECT_EQ(pg::columnType(f), "text");
  out.clear();
  pg::appendCopyText(out, "a\tb");
  EXPECT_EQ(out, "a\\tb");

  pg::setFieldFromText(f, &row, "7", pg::Int8Oid, "ref");
  EXPECT_EQ(row.ref.id, 7u);
  pg::setFieldFromText(f, &row, "3", 25, "ref"); // text: the ID without tables
  EXPECT_EQ(row.ref.id, 3u);
  const auto error = [&](std::string_view text, uint32_t oid) {
    try {
      pg::setFieldFromText(f, &row, text, oid, "ref");
    } catch (const std::invalid_argument &e) {
      return std::string(e.what());
    }
    return std::string("no error");
  };
  EXPECT_EQ(error("-1", pg::Int4Oid), "ref: -1 is not the ID of a symbol");
  EXPECT_EQ(error("x", pg::Int8Oid), "ref: x is not an integer");
  EXPECT_EQ(error("AAPL", 25), "ref: AAPL is not the ID of a symbol main, and there is no table for its text");
}

TEST(PgWire, ValuesFromText) {
  Row row{};
  set(row, "flag", "t", pg::BoolOid);
  EXPECT_TRUE(row.flag);
  set(row, "flag", "f", pg::BoolOid);
  EXPECT_FALSE(row.flag);
  set(row, "large", "-9223372036854775808", pg::Int8Oid);
  EXPECT_EQ(row.large, std::numeric_limits<int64_t>::min());
  set(row, "huge", "18446744073709551615", 1700);
  EXPECT_EQ(row.huge, std::numeric_limits<uint64_t>::max());
  set(row, "number", "1e+300", pg::Float8Oid);
  EXPECT_EQ(row.number, 1e300);
  set(row, "number", "NaN", pg::Float8Oid);
  EXPECT_TRUE(std::isnan(row.number));
  set(row, "single", "-Infinity", pg::Float4Oid);
  EXPECT_EQ(row.single, -std::numeric_limits<float>::infinity());
  set(row, "text", "AAPL");
  EXPECT_STREQ(row.text, "AAPL");

  set(row, "time", "2025-12-20 10:00:00.123457+00", pg::TimestamptzOid);
  EXPECT_EQ(row.time.time_since_epoch().count(), 1'766'224'800'123'457'000);
  set(row, "time", "2025-12-20 10:00:00", pg::TimestampOid); // without a zone: UTC
  EXPECT_EQ(row.time.time_since_epoch().count(), 1'766'224'800'000'000'000);
  set(row, "time", "1766224800000000001", pg::Int8Oid); // nanoseconds
  EXPECT_EQ(row.time.time_since_epoch().count(), 1'766'224'800'000'000'001);
  set(row, "duration", "P1DT2H3M4.5S", pg::IntervalOid);
  EXPECT_EQ(row.duration.count(), ((26 * 60 + 3) * 60 + 4) * 1'000'000'000LL + 500'000'000);
  set(row, "duration", "PT-1.5S", pg::IntervalOid);
  EXPECT_EQ(row.duration.count(), -1'500'000'000);
  set(row, "duration", "P-1DT2H", pg::IntervalOid); // a sign per part
  EXPECT_EQ(row.duration.count(), -22 * 3'600 * 1'000'000'000LL);
  set(row, "duration", "-5", pg::Int8Oid);
  EXPECT_EQ(row.duration.count(), -5);

  EXPECT_EQ(errorOf(row, "flag", "yes", pg::BoolOid), "flag: yes is not true or false");
  EXPECT_EQ(errorOf(row, "duration", "P1M", pg::IntervalOid),
            "duration: P1M is not an interval of fixed length (no months or years)");
  EXPECT_EQ(errorOf(row, "time", "infinity", pg::TimestamptzOid), "time: infinity is not a time from 1678 to 2261");
  EXPECT_EQ(errorOf(row, "time", "12x", pg::Int8Oid), "time: 12x is not an integer");
  EXPECT_NE(errorOf(row, "text", "too long text", 25).find("text:"), std::string::npos);
  EXPECT_NE(errorOf(row, "small", "70000", pg::Int4Oid).find("small:"), std::string::npos);
  EXPECT_NE(errorOf(row, "medium", "1.5", 1700).find("medium: 1.5 is not an integer"), std::string::npos);
}

TEST(PgWire, Intervals) {
  int64_t nanos = 0;
  EXPECT_TRUE(pg::parseInterval("PT0S", nanos));
  EXPECT_EQ(nanos, 0);
  EXPECT_TRUE(pg::parseInterval("P2W", nanos));
  EXPECT_EQ(nanos, 14 * 86'400 * 1'000'000'000LL);
  EXPECT_TRUE(pg::parseInterval("PT1M", nanos)); // minutes after the T
  EXPECT_EQ(nanos, 60'000'000'000);
  EXPECT_TRUE(pg::parseInterval("PT0.000001S", nanos));
  EXPECT_EQ(nanos, 1'000);
  for (const char *wrong : {"", "P", "PT", "P1M", "P1Y", "P1H", "PT1D", "1S", "PT1", "PT1.S", "PT1.0000000001S",
                            "PTT1S", "P1DT", "PT1S2"}) {
    EXPECT_FALSE(pg::parseInterval(wrong, nanos)) << wrong;
  }
  EXPECT_FALSE(pg::parseInterval("PT9223372037S", nanos)); // beyond int64 nanoseconds
  // PostgreSQL keeps the days apart from the time: a part beyond int64 nanoseconds, a sum within
  EXPECT_TRUE(pg::parseInterval("P200000DT-4799999H", nanos));
  EXPECT_EQ(nanos, 3'600'000'000'000);
  EXPECT_TRUE(pg::parseInterval("P-106751DT-23H-47M-16.854775808S", nanos));
  EXPECT_EQ(nanos, INT64_MIN);
  EXPECT_FALSE(pg::parseInterval("P-106751DT-23H-47M-16.854775809S", nanos));
}

namespace {

struct Refs {
  MainSymbol::Id ref;
  NN_FIELDS(Refs, ref)
};

/// Columns of a table, as columnTypes() reads them
const pg::ColumnType Boolean{"boolean", 16, 'B'}, SmallInt{"smallint", 21, 'N'}, BigInt{"bigint", 20, 'N'},
    Numeric{"numeric", 1700, 'N'}, Double{"double precision", 701, 'N'}, Text{"text", 25, 'S'},
    VarChar{"character varying(8)", 1043, 'S'}, TimestampTz{"timestamp with time zone", 1184, 'D'},
    Date{"date", 1082, 'D'}, Interval{"interval", 1186, 'T'}, Jsonb{"jsonb", 3802, 'U'}, Uuid{"uuid", 2950, 'U'},
    Enum{"side", 16400, 'E'}, BigIntArray{"bigint[]", 1016, 'A', 20, 'N'}, TextArray{"text[]", 1009, 'A', 25, 'S'},
    JsonbArray{"jsonb[]", 3807, 'A', 3802, 'U'}, TimeArray{"timestamp with time zone[]", 1185, 'A', 1184, 'D'};

const Field &refField() { return Refs::nnFields().fields[0]; }

/// How writeCast() writes the field into each column, "-" for none
std::string writes(const Field &f, const std::vector<pg::ColumnType> &types, bool many = false) {
  static const char *names[] = {"text", "number", "nanos", "id", "json"};
  std::string out;
  for (const pg::ColumnType &type : types) {
    pg::Cast cast = pg::Cast::Text;
    out += out.empty() ? "" : " ";
    out += pg::writeCast(f, type, many, cast) ? names[size_t(cast)] : "-";
  }
  return out;
}

/// Which of the columns readable() reads into the field: y or n
std::string reads(const Field &f, const std::vector<pg::ColumnType> &types) {
  std::string out;
  for (const pg::ColumnType &type : types) {
    out += pg::readable(f, type) ? 'y' : 'n';
  }
  return out;
}

} // namespace

// The type of a column picks how PgPublisher writes a field into it, and whether PgSubscriber reads it
TEST(PgWire, CastRules) {
  const std::vector<pg::ColumnType> scalars = {Boolean, SmallInt, BigInt, Numeric, Double, Text,        TimestampTz,
                                               Date,    Interval, Jsonb,  Uuid,    Enum,   BigIntArray, VarChar};
  //                                    bool   int2   int8   numeric double text tstz date ivl  jsonb uuid enum [] vchar
  EXPECT_EQ(writes(field("flag"), scalars), "text number number number number text - - - json - - - text");
  EXPECT_EQ(writes(field("large"), scalars), "- text text text text text - - - json - - - text");
  EXPECT_EQ(writes(field("huge"), scalars), "- text text text text text - - - json - - - text");
  EXPECT_EQ(writes(field("number"), scalars), "- - - text text text - - - json - - - text");
  EXPECT_EQ(writes(field("text"), scalars), "text text text text text text text text text text text text text text")
      << "a column reads the text of a string";
  EXPECT_EQ(writes(field("time"), scalars), "- - nanos nanos - text text text - json - - - text");
  EXPECT_EQ(writes(field("duration"), scalars), "- - nanos nanos - text - - text json - - - text");
  EXPECT_EQ(writes(refField(), scalars), "- id id id - text - - - json - text - text");

  // All the elements: an array of a type that takes one, a text, JSON
  const std::vector<pg::ColumnType> arrays = {Text, Jsonb, BigIntArray, TextArray, JsonbArray, TimeArray, BigInt, Uuid};
  EXPECT_EQ(writes(field("large"), arrays, true), "text json text text - - - -");
  EXPECT_EQ(writes(field("flag"), arrays, true), "text json number text - - - -");
  EXPECT_EQ(writes(field("time"), arrays, true), "text json nanos text - text - -");
  EXPECT_EQ(writes(field("text"), arrays, true), "text json text text - text - -");
  EXPECT_EQ(writes(refField(), arrays, true), "text json id text - - - -");

  //                                   bool int2 int8 numeric double text tstz date ivl jsonb uuid enum [] vchar
  EXPECT_EQ(reads(field("flag"), scalars), "yyyynynnnynnny");
  EXPECT_EQ(reads(field("large"), scalars), "yyyynynnnynnny");
  EXPECT_EQ(reads(field("huge"), scalars), "yyyynynnnynnny");
  EXPECT_EQ(reads(field("number"), scalars), "yyyyyynnnynnny");
  EXPECT_EQ(reads(field("text"), scalars), "yyyyyyyyyyyyyy");
  EXPECT_EQ(reads(field("time"), scalars), "nyyynyyynnnnny");
  EXPECT_EQ(reads(field("duration"), scalars), "nyyynynnynnnny");
  EXPECT_EQ(reads(refField(), scalars), "nyyynynnnnnyny");

  EXPECT_EQ(detail::fieldTypeName(field("flag")), "bool");
  EXPECT_EQ(detail::fieldTypeName(field("small")), "int16_t");
  EXPECT_EQ(detail::fieldTypeName(field("tiny")), "uint8_t");
  EXPECT_EQ(detail::fieldTypeName(field("huge")), "uint64_t");
  EXPECT_EQ(detail::fieldTypeName(field("single")), "float");
  EXPECT_EQ(detail::fieldTypeName(field("number")), "double");
  EXPECT_EQ(detail::fieldTypeName(field("text")), "char[8]");
  EXPECT_EQ(detail::fieldTypeName(field("time")), "NanoTimestamp");
  EXPECT_EQ(detail::fieldTypeName(field("duration")), "NanoDuration");
  EXPECT_EQ(detail::fieldTypeName(refField()), "SymbolIdOf<main>");
  EXPECT_NE(pg::columnTypesSql("to_regclass('t')").find("a.attrelid = to_regclass('t')"), std::string::npos);
}

// The values of the casts, alone in COPY and as elements of an array
TEST(PgWire, CastValues) {
  const uint32_t noDims[1] = {0};
  SymbolStore names(SymInfo<MainSymbol>, 4, noDims);
  const SymbolId tab = SymbolTable<MainSymbol>(names).getIndex(MainSymbol::of("a\tb"));
  const SymbolId quote = SymbolTable<MainSymbol>(names).getIndex(MainSymbol::of("x\"y"));
  const SymbolId control = SymbolTable<MainSymbol>(names).getIndex(MainSymbol::of("\x01\\"));
  Row row{};
  row.flag = true;
  row.large = -9;
  row.number = std::numeric_limits<double>::quiet_NaN();
  std::memcpy(row.text, "a\"b\\c\n\x01", 7);
  row.time = NanoTimestamp(NanoDuration(1'766'224'800'000'000'001));
  row.duration = NanoDuration(-5);
  const auto copy = [&](std::string_view name, pg::Cast cast) {
    std::string out;
    const Field &f = field(name);
    pg::appendCopyCast(out, f, reinterpret_cast<const std::byte *>(&row) + f.offset, cast, nullptr);
    return out;
  };
  const auto element = [&](std::string_view name, pg::Cast cast) {
    std::string out;
    const Field &f = field(name);
    pg::appendElement(out, f, reinterpret_cast<const std::byte *>(&row) + f.offset, cast, nullptr);
    return out;
  };
  EXPECT_EQ(copy("flag", pg::Cast::Number), "1");
  EXPECT_EQ(copy("flag", pg::Cast::Text), "t");
  EXPECT_EQ(copy("flag", pg::Cast::Json), "true");
  EXPECT_EQ(copy("time", pg::Cast::Nanos), "1766224800000000001");
  EXPECT_EQ(copy("duration", pg::Cast::Nanos), "-5");
  EXPECT_EQ(copy("time", pg::Cast::Json), "\"2025-12-20T10:00:00.000000001Z\"");
  EXPECT_EQ(copy("large", pg::Cast::Json), "-9");
  EXPECT_EQ(copy("number", pg::Cast::Json), "\"nan\"") << "as toJson()";
  EXPECT_EQ(element("flag", pg::Cast::Number), "1");
  EXPECT_EQ(element("time", pg::Cast::Nanos), "1766224800000000001");
  EXPECT_EQ(element("time", pg::Cast::Text), "2025-12-20T10:00:00.000000001Z");
  EXPECT_EQ(element("text", pg::Cast::Text), R"("a\"b\\c)"
                                             "\n\x01\"");
  EXPECT_EQ(element("text", pg::Cast::Json), R"("a\"b\\c\n\u0001")");
  EXPECT_EQ(pg::nullElement(pg::Cast::Json), "null");
  EXPECT_EQ(pg::nullElement(pg::Cast::Id), "NULL");
  row.flag = false;
  EXPECT_EQ(copy("flag", pg::Cast::Number), "0");

  // A SymbolIdOf: its name, its ID, NULL for UndefinedSymbol and an ID past its table
  Refs refs{};
  const auto ref = [&](SymbolId id, pg::Cast cast, bool inArray, const SymbolStore *store) {
    refs.ref = MainSymbol::Id(id);
    std::string out;
    if (inArray) {
      pg::appendElement(out, refField(), &refs, cast, store);
    } else {
      pg::appendCopyCast(out, refField(), &refs, cast, store);
    }
    return out;
  };
  EXPECT_EQ(ref(tab, pg::Cast::Text, false, &names), "a\\tb");
  EXPECT_EQ(ref(tab, pg::Cast::Json, false, &names), "\"a\\\\tb\"") << "\\t in JSON, then \\ doubled by COPY";
  EXPECT_EQ(ref(quote, pg::Cast::Id, false, &names), "1");
  EXPECT_EQ(ref(UndefinedSymbol, pg::Cast::Text, false, &names), "\\N");
  EXPECT_EQ(ref(UndefinedSymbol, pg::Cast::Json, false, &names), "\\N");
  EXPECT_EQ(ref(UndefinedSymbol, pg::Cast::Id, false, &names), "\\N");
  EXPECT_EQ(ref(3, pg::Cast::Id, false, &names), "\\N") << "past the table";
  EXPECT_EQ(ref(3, pg::Cast::Id, false, nullptr), "3") << "without the table";
  EXPECT_EQ(ref(quote, pg::Cast::Text, true, &names), R"("x\"y")");
  EXPECT_EQ(ref(quote, pg::Cast::Json, true, &names), R"("x\"y")");
  EXPECT_EQ(ref(control, pg::Cast::Json, true, &names), R"("\u0001\\")");
  EXPECT_EQ(ref(quote, pg::Cast::Id, true, &names), "1");
  EXPECT_EQ(ref(UndefinedSymbol, pg::Cast::Text, true, &names), "NULL");
  EXPECT_EQ(ref(UndefinedSymbol, pg::Cast::Json, true, &names), "null");
  EXPECT_EQ(ref(3, pg::Cast::Id, true, &names), "NULL");
}

// What PgSubscriber reads from columns of other types than those of the fields
TEST(PgWire, CastsFromText) {
  Row row{};
  set(row, "large", "t", pg::BoolOid);
  EXPECT_EQ(row.large, 1);
  set(row, "huge", "f", pg::BoolOid);
  EXPECT_EQ(row.huge, 0u);
  set(row, "number", "t", pg::BoolOid);
  EXPECT_EQ(row.number, 1.0);
  set(row, "flag", "1", pg::Int4Oid);
  EXPECT_TRUE(row.flag);
  set(row, "time", "2025-12-20", pg::DateOid);
  EXPECT_EQ(row.time.time_since_epoch().count(), 1'766'188'800'000'000'000);
  set(row, "time", "1766224800000000001", pg::NumericOid); // nanoseconds
  EXPECT_EQ(row.time.time_since_epoch().count(), 1'766'224'800'000'000'001);
  set(row, "duration", "-7", pg::NumericOid);
  EXPECT_EQ(row.duration.count(), -7);
  Refs refs{};
  pg::setFieldFromText(refField(), &refs, "7", pg::NumericOid, "ref");
  EXPECT_EQ(refs.ref.id, 7u);
  EXPECT_EQ(errorOf(row, "large", "x", pg::BoolOid), "large: x is not true or false");
  EXPECT_EQ(errorOf(row, "number", "x", pg::BoolOid), "number: x is not true or false");
  EXPECT_EQ(errorOf(row, "flag", "2", pg::Int4Oid), "flag: 2 is not true or false");
  EXPECT_EQ(errorOf(row, "time", "1.5", pg::NumericOid), "time: 1.5 is not an integer");
}
