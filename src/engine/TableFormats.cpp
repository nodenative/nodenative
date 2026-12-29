#include "native/engine/Engine.hpp"
#include "native/engine/Registry.hpp"
#include "native/engine/Table.hpp"

#include <rapidjson/document.h>
#include <rapidjson/error/en.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace native::engine {

namespace {

std::string readFile(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::system_error(errno, std::generic_category(), "can't read " + path);
  }
  std::ostringstream text;
  text << in.rdbuf();
  return std::move(text).str();
}

/// rapidjson values: an object gives columns "key.inner", an array "key.0", "key.1"...
void addJson(TableBuilder &builder, const std::string &column, const rapidjson::Value &value) {
  switch (value.GetType()) {
  case rapidjson::kNullType:
    break;
  case rapidjson::kFalseType:
  case rapidjson::kTrueType:
    builder.setBool(builder.column(column), value.GetBool());
    break;
  case rapidjson::kStringType:
    builder.setText(builder.column(column), {value.GetString(), value.GetStringLength()});
    break;
  case rapidjson::kNumberType:
    if (value.IsInt64()) {
      builder.setInt(builder.column(column), value.GetInt64());
    } else if (value.IsUint64()) {
      builder.setUInt(builder.column(column), value.GetUint64());
    } else {
      builder.setFloat(builder.column(column), value.GetDouble());
    }
    break;
  case rapidjson::kArrayType:
    for (rapidjson::SizeType i = 0; i < value.Size(); ++i) {
      addJson(builder, column + "." + std::to_string(i), value[i]);
    }
    break;
  case rapidjson::kObjectType:
    for (auto it = value.MemberBegin(); it != value.MemberEnd(); ++it) {
      const std::string key(it->name.GetString(), it->name.GetStringLength());
      addJson(builder, column.empty() ? key : column + "." + key, it->value);
    }
    break;
  }
}

void addJsonRow(TableBuilder &builder, const rapidjson::Value &row, const std::string &where) {
  if (!row.IsObject()) {
    throw std::invalid_argument(where + ": a row is an object");
  }
  builder.addRow();
  addJson(builder, "", row);
}

rapidjson::Document parseDocument(std::string_view text, const std::string &where) {
  rapidjson::Document document;
  document.Parse<rapidjson::kParseFullPrecisionFlag>(text.data(), text.size());
  if (document.HasParseError()) {
    throw std::invalid_argument(where + ": " + rapidjson::GetParseError_En(document.GetParseError()) + " (offset " +
                                std::to_string(document.GetErrorOffset()) + ")");
  }
  return document;
}

char readDelimiter(const ConfigValue &entry) {
  const ConfigValue &delimiter = entry["delimiter"];
  if (delimiter.isNull()) {
    return ',';
  }
  const std::string &text = delimiter.asString();
  if (text.size() != 1 || text[0] == '"' || text[0] == '\n' || text[0] == '\r') {
    throw ConfigError(delimiter.location(), "delimiter: one character, not a quote or a line break");
  }
  return text[0];
}

Table readCsv(const TableSource &source) {
  const std::string path = source.path();
  return parseCsv(source.name, readFile(path), readDelimiter(source.entry), path);
}

Table readJson(const TableSource &source) {
  const std::string path = source.path();
  return parseJsonRows(source.name, readFile(path), path);
}

Table readRows(const TableSource &source) { return tableFromConfig(source.name, source.value); }

std::string sqlText(std::string_view text) {
  std::string quoted = "'";
  for (const char c : text) {
    quoted += c;
    if (c == '\'') {
      quoted += c;
    }
  }
  return quoted + "'";
}

// With DuckDB
Table readParquet(const TableSource &source) {
  return source.engine.query("select * from read_parquet(" + sqlText(source.path()) + ")");
}

Table readSql(const TableSource &source) { return source.engine.query(source.value.asString(), source.dir()); }

} // namespace

Table readKdbTable(const TableSource &source); // KdbTable.cpp

Table parseCsv(std::string name, std::string_view text, char delimiter, const std::string &where) {
  if (text.starts_with("\xEF\xBB\xBF")) {
    text.remove_prefix(3); // the byte order mark of UTF-8
  }
  TableBuilder builder(std::move(name));
  std::vector<std::string> cells;
  size_t line = 1, i = 0, columns = 0;
  bool header = true;
  const auto fail = [&](size_t at, const std::string &why) {
    throw std::invalid_argument(where + ":" + std::to_string(at) + ": " + why);
  };
  while (i < text.size()) {
    // One record: cells to the end of a line that is not in quotes
    const size_t first = line;
    cells.assign(1, std::string());
    bool quoted = false;
    for (;;) {
      if (i >= text.size()) {
        break;
      }
      const char c = text[i];
      if (c == '\n' || c == '\r') {
        i += c == '\r' && i + 1 < text.size() && text[i + 1] == '\n' ? 2 : 1;
        ++line;
        break;
      }
      if (c == delimiter) {
        cells.emplace_back();
        quoted = false;
        ++i;
      } else if (c == '"' && cells.back().empty() && !quoted) {
        quoted = true;
        ++i;
        for (;;) {
          if (i >= text.size()) {
            fail(first, "a quoted cell has no end quote");
          }
          if (text[i] == '"') {
            if (i + 1 < text.size() && text[i + 1] == '"') {
              cells.back() += '"';
              i += 2;
              continue;
            }
            ++i;
            break;
          }
          line += text[i] == '\n' ? 1 : 0;
          cells.back() += text[i++];
        }
        if (i < text.size() && text[i] != delimiter && text[i] != '\n' && text[i] != '\r') {
          fail(line, "text after the end quote of a cell");
        }
      } else {
        cells.back() += c;
        ++i;
      }
    }
    if (cells.size() == 1 && cells[0].empty() && !quoted) {
      continue; // an empty line
    }
    if (header) {
      for (const std::string &cell : cells) {
        if (cell.empty()) {
          fail(first, "a column without a name");
        }
        if (builder.column(cell) != columns++) {
          fail(first, "two columns " + cell);
        }
      }
      header = false;
      continue;
    }
    if (cells.size() != columns) {
      fail(first, std::to_string(cells.size()) + (cells.size() == 1 ? " cell" : " cells") + ", the header has " +
                      std::to_string(columns));
    }
    builder.addRow();
    for (size_t k = 0; k < cells.size(); ++k) {
      builder.setCsv(k, cells[k]);
    }
  }
  if (header) {
    throw std::invalid_argument(where + ": no header");
  }
  return builder.finish();
}

Table parseJsonRows(std::string name, std::string_view text, const std::string &where) {
  TableBuilder builder(std::move(name));
  const size_t start = text.find_first_not_of(" \t\r\n");
  if (start != std::string_view::npos && text[start] == '[') {
    const rapidjson::Document document = parseDocument(text, where);
    for (const rapidjson::Value &row : document.GetArray()) {
      addJsonRow(builder, row, where);
    }
    return builder.finish();
  }
  // JSON lines: an object on each line
  size_t line = 0;
  while (!text.empty()) {
    ++line;
    const size_t end = text.find('\n');
    const std::string_view row = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
    if (row.find_first_not_of(" \t\r") == std::string_view::npos) {
      continue;
    }
    const std::string at = where + ":" + std::to_string(line);
    addJsonRow(builder, parseDocument(row, at), at);
  }
  return builder.finish();
}

Table tableFromConfig(std::string name, const ConfigValue &rows) {
  if (rows.kind() != ConfigValue::Kind::List) {
    throw ConfigError(rows.location(), "rows: a list of maps, one per row");
  }
  TableBuilder builder(std::move(name));
  for (size_t i = 0; i < rows.size(); ++i) {
    const ConfigValue &row = rows[i];
    if (row.kind() != ConfigValue::Kind::Map) {
      throw ConfigError(row.location(), "a row is a map of its columns");
    }
    builder.addRow();
    for (const std::string &key : row.keys()) {
      builder.setConfig(key, row[key]);
    }
  }
  return builder.finish();
}

void addBuiltinTableFormats(Registry &registry) {
  registry.addTableFormat("csv", &readCsv, {"delimiter"});
  registry.addTableFormat("json", &readJson);
  registry.addTableFormat("rows", &readRows);
  registry.addTableFormat("parquet", &readParquet);
  registry.addTableFormat("sql", &readSql);
  registry.addTableFormat("kdb", &readKdbTable, {"address", "user", "password", "timeout"});
}

} // namespace native::engine
