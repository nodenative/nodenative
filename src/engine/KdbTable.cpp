// The table format kdb: a table of q read at the load, whose message the table keeps (doc/engine/tables.md#kdb)

#include "KdbTable.hpp"
#include "KdbLink.hpp"
#include "NetIo.hpp"
#include "NodeParams.hpp"
#include "native/engine/Config.hpp"
#include "native/engine/Table.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

namespace kdb {

namespace {

/// q's times start at 2000-01-01, the engine's at 1970-01-01
constexpr int64_t EpochNanos = 946'684'800'000'000'000;
constexpr int64_t EpochDays = 10'957;
constexpr int64_t DayNanos = 86'400'000'000'000;

/// A column being read: its table, and where it is for the errors
struct Reader {
  Table &table;
  const std::shared_ptr<const void> &message; // null: every column copied
  std::string name;
  size_t rows;

  [[noreturn]] void fail(size_t row, const std::string &why) const {
    throw std::invalid_argument("row " + std::to_string(row) + ", column " + name + ": " + why);
  }

  /// The cells of q's vector of Q, each a cell of the table's T: a null of q is null, and into() gives the others
  template <class Q, class T, class Into> void convert(const Object &column, ColumnType type, Into into) const {
    auto cells = std::make_shared<std::vector<T>>(rows);
    std::vector<uint64_t> valid((rows + 63) / 64);
    for (size_t row = 0; row < rows; ++row) {
      const Q value = column.at<Q>(row);
      if (!isNull(value)) {
        (*cells)[row] = into(value, row);
        valid[row / 64] |= uint64_t(1) << (row % 64);
      }
    }
    const auto *bytes = reinterpret_cast<const std::byte *>(cells->data());
    table.addColumn(name, type, std::move(cells), bytes, std::move(valid));
  }

  /// A vector whose cells are those of the table's column: kept in place when none is null
  template <class Q> void inPlace(const Object &column, ColumnType type) const {
    for (size_t row = 0; row < rows; ++row) {
      if (message == nullptr || isNull(column.at<Q>(row))) {
        convert<Q, Q>(column, type, [](Q value, size_t) { return value; });
        return;
      }
    }
    table.addColumn(name, type, message, column.data());
  }

  template <class Q> static bool isNull(Q value) {
    if constexpr (std::is_floating_point_v<Q>) {
      return std::isnan(value);
    } else if constexpr (std::is_same_v<Q, uint8_t>) {
      return false;
    } else {
      return value == std::numeric_limits<Q>::min();
    }
  }

  /// Nanoseconds from 1970, from nanoseconds from 2000
  int64_t time(int64_t nanos, size_t row) const {
    if (nanos > std::numeric_limits<int64_t>::max() - EpochNanos) {
      fail(row, "a time out of the years 1678 to 2261");
    }
    return nanos + EpochNanos;
  }

  /// Nanoseconds of the units of q's int, from 2000 for days
  template <int64_t Unit, int64_t Epoch> void units(const Object &column, ColumnType type) const {
    convert<int32_t, int64_t>(column, type, [this](int32_t value, size_t row) {
      const int64_t units = int64_t(value) + Epoch;
      if (units > std::numeric_limits<int64_t>::max() / Unit || units < std::numeric_limits<int64_t>::min() / Unit) {
        fail(row, "a time out of the years 1678 to 2261");
      }
      return units * Unit;
    });
  }

  void add(const Object &column) const {
    if (column.isAtom()) {
      fail(0, "an atom, not a vector");
    }
    if (column.size() != rows) {
      fail(0, std::to_string(column.size()) + " items for " + std::to_string(rows) + " rows");
    }
    switch (column.type()) {
    case Type::Boolean:
      for (size_t row = 0; row < rows; ++row) {
        if (message == nullptr || column.at<uint8_t>(row) > 1) {
          convert<uint8_t, uint8_t>(column, ColumnType::Bool,
                                    [](uint8_t value, size_t) { return uint8_t(value != 0); });
          return;
        }
      }
      table.addColumn(name, ColumnType::Bool, message, column.data());
      return;
    case Type::Byte:
      return convert<uint8_t, int64_t>(column, ColumnType::Int, [](uint8_t value, size_t) { return int64_t(value); });
    case Type::Short:
      return convert<int16_t, int64_t>(column, ColumnType::Int, [](int16_t value, size_t) { return int64_t(value); });
    case Type::Int:
      return convert<int32_t, int64_t>(column, ColumnType::Int, [](int32_t value, size_t) { return int64_t(value); });
    case Type::Long:
      return inPlace<int64_t>(column, ColumnType::Int);
    case Type::Real:
      return convert<float, double>(column, ColumnType::Float, [](float value, size_t) { return double(value); });
    case Type::Float:
      return inPlace<double>(column, ColumnType::Float);
    case Type::Timespan:
      return inPlace<int64_t>(column, ColumnType::Duration);
    case Type::Timestamp:
      return convert<int64_t, int64_t>(column, ColumnType::Timestamp,
                                       [this](int64_t value, size_t row) { return time(value, row); });
    case Type::Date:
      return units<DayNanos, EpochDays>(column, ColumnType::Timestamp);
    case Type::Datetime:
      return convert<double, int64_t>(column, ColumnType::Timestamp, [this](double days, size_t row) {
        const double nanos = std::round((days + double(EpochDays)) * double(DayNanos));
        if (!(nanos >= -9.2e18 && nanos <= 9.2e18)) {
          fail(row, "a time out of the years 1678 to 2261");
        }
        return int64_t(nanos);
      });
    case Type::Minute:
      return units<60'000'000'000, 0>(column, ColumnType::Duration);
    case Type::Second:
      return units<1'000'000'000, 0>(column, ColumnType::Duration);
    case Type::Time:
      return units<1'000'000, 0>(column, ColumnType::Duration);
    case Type::Symbol: {
      std::vector<std::string_view> texts;
      texts.reserve(rows);
      for (const std::string_view text : column.symbols()) {
        texts.push_back(text);
      }
      return addTexts(std::move(texts));
    }
    case Type::Char: { // a char per row: ' ' is null
      std::vector<std::string_view> texts(rows);
      const auto *chars = reinterpret_cast<const char *>(column.data());
      for (size_t row = 0; row < rows; ++row) {
        if (chars[row] != ' ') {
          texts[row] = std::string_view(chars + row, 1);
        }
      }
      return addTexts(std::move(texts));
    }
    case Type::List: { // strings, or chars: "" and the char " " are null
      std::vector<std::string_view> texts;
      texts.reserve(rows);
      for (const Object &item : column.objects()) {
        if (item.type() != Type::Char) {
          fail(texts.size(), "a list of other things than strings");
        }
        const std::string_view text = item.text();
        texts.push_back(item.isAtom() && text == " " ? std::string_view() : text);
      }
      return addTexts(std::move(texts));
    }
    default:
      fail(0, "q's type " + std::to_string(int(column.type())) + ", which no column of a table takes");
    }
  }

  /// Texts of the message, "" for null: views of it, else copied
  void addTexts(std::vector<std::string_view> texts) const {
    if (message != nullptr) {
      table.addColumn(name, std::move(texts), message);
      return;
    }
    std::vector<uint64_t> valid((rows + 63) / 64);
    for (size_t row = 0; row < rows; ++row) {
      if (!texts[row].empty()) {
        valid[row / 64] |= uint64_t(1) << (row % 64);
      }
    }
    table.setCells<std::string_view>(table.addColumn(name, ColumnType::String), 0, texts, valid.data());
  }
};

} // namespace

Table toTable(std::string name, const Object &answer, const std::shared_ptr<const void> &message) {
  // A table, or a keyed table: the columns of its keys, then of its values
  Object keys, values;
  if (answer.type() == Type::Table) {
    values = answer;
  } else if ((answer.type() == Type::Dict || answer.type() == Type::SortedDict) &&
             answer.keys().type() == Type::Table && answer.values().type() == Type::Table) {
    keys = answer.keys();
    values = answer.values();
  } else {
    throw std::invalid_argument(
        "q's type " + std::to_string(answer.isAtom() ? -int(answer.type()) : int(answer.type())) + ", not a table");
  }
  Table table(std::move(name));
  table.addRows(values.size());
  for (const Object *part : {&keys, &values}) {
    if (part->type() != Type::Table) {
      continue;
    }
    const Object::Objects columns = part->values().objects();
    auto column = columns.begin();
    for (const std::string_view each : part->keys().symbols()) {
      Reader{table, message, std::string(each), values.size()}.add(*column);
      ++column;
    }
  }
  return table;
}

} // namespace kdb

namespace {

/// The largest message that q sends with the capability of the login (3): 2 GiB
constexpr size_t MaxMessage = size_t(std::numeric_limits<int32_t>::max());

} // namespace

Table readKdbTable(const TableSource &source) {
  const ConfigValue &entry = source.entry;
  if (source.value.kind() != ConfigValue::Kind::String) {
    throw ConfigError(source.value.location(), "kdb: a query of q, e.g. \"select from fees\"");
  }
  const std::string &query = source.value.asString();
  const sockaddr_storage address = netio::resolveParam(entry, "address");
  const auto timeout = std::max(
      std::chrono::milliseconds(1),
      std::chrono::duration_cast<std::chrono::milliseconds>(readInterval(entry, "timeout", std::chrono::seconds(10))));
  kdb::Link link(address, kdb::readLogin(entry), MaxMessage);
  link.connectNow(timeout);
  std::string request;
  kdb::Writer writer(request);
  writer.begin(kdb::MessageType::Sync);
  writer.chars(query);
  writer.end();
  std::shared_ptr<const std::string> kept;
  const kdb::Object answer = link.queryNow(request, timeout, &kept);
  link.close();
  try {
    return kdb::toTable(source.name, answer, kept);
  } catch (const std::invalid_argument &e) {
    throw std::invalid_argument("kdb+ " + link.where() + ": the answer of " + query + ": " + e.what());
  }
}

} // namespace native::engine
