// Objects of q written for the tests of the kdb+ nodes: vectors, tables, lists, messages

#pragma once

#include "../../src/engine/KdbIpc.hpp"

#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace kdbtest {

namespace kdb = native::engine::kdb;
using kdb::Type;

/// Writes an object of q
using Write = std::function<void(kdb::Writer &)>;

/// A vector of a fixed width
template <class T> Write vec(Type type, std::vector<T> items) {
  return [type, items](kdb::Writer &writer) {
    std::byte *at = writer.vector(type, uint32_t(items.size()));
    if (!items.empty()) {
      std::memcpy(at, items.data(), items.size() * sizeof(T));
    }
  };
}
inline Write longs(std::vector<int64_t> items) { return vec(Type::Long, std::move(items)); }
inline Write floats(std::vector<double> items) { return vec(Type::Float, std::move(items)); }
inline Write syms(std::vector<std::string> items) {
  return [items](kdb::Writer &writer) {
    writer.symbols(uint32_t(items.size()));
    for (const std::string &item : items) {
      writer.symbolItem(item);
    }
  };
}
/// A general list of char vectors
inline Write strings(std::vector<std::string> items) {
  return [items](kdb::Writer &writer) {
    writer.list(uint32_t(items.size()));
    for (const std::string &item : items) {
      writer.chars(item);
    }
  };
}
/// An empty column of a type: () for a general list
inline Write empty(Type type) {
  return [type](kdb::Writer &writer) {
    if (type == Type::Symbol) {
      writer.symbols(0);
    } else if (type == Type::List) {
      writer.list(0);
    } else {
      writer.vector(type, 0);
    }
  };
}

using Columns = std::vector<std::pair<std::string, Write>>;

/// A table of q
inline Write table(Columns columns) {
  return [columns](kdb::Writer &writer) {
    writer.table();
    writer.symbols(uint32_t(columns.size()));
    for (const auto &column : columns) {
      writer.symbolItem(column.first);
    }
    writer.list(uint32_t(columns.size()));
    for (const auto &column : columns) {
      column.second(writer);
    }
  };
}

/// A keyed table: the table of its keys, the table of its values
inline Write keyed(Columns keys, Columns values, bool sorted = false) {
  return [keys, values, sorted](kdb::Writer &writer) {
    writer.dict(sorted);
    table(keys)(writer);
    table(values)(writer);
  };
}

/// A list of objects
inline Write list(std::vector<Write> items) {
  return [items](kdb::Writer &writer) {
    writer.list(uint32_t(items.size()));
    for (const Write &item : items) {
      item(writer);
    }
  };
}

inline Write symbol(std::string text) {
  return [text](kdb::Writer &writer) { writer.symbol(text); };
}

inline std::string message(kdb::MessageType type, const Write &object) {
  std::string out;
  kdb::Writer writer(out);
  writer.begin(type);
  object(writer);
  writer.end();
  return out;
}

} // namespace kdbtest
