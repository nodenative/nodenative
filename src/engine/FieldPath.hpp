#pragma once

// A value that a path names in a record, through its arrays and the symbols that its SymbolIdOf fields name: the
// columns of the nodes that write records into the tables of other formats (RecordSchema). Internal: not installed
// with the headers.

#include "native/engine/Fields.hpp"
#include "native/engine/Record.hpp"
#include "native/engine/Symbol.hpp"

#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace native::engine {

namespace detail {
struct RecordColumn;
} // namespace detail

/// A value of a record that a path names: a field, "price" or "inner.x"; an element of an array, "levels[2]" (or
/// "levels.2", as the column of a CSV), of a fixed array or of the arrays of a vector record, "legs[1].qty"; a field
/// of the symbol that a SymbolIdOf names, "riskFlow.maxQty", through several, "option.underlying.lotSize", and in the
/// arrays of a vector symbol, "riskFlow.limits[1].qty"; or all the elements of one array, "legs[].qty". In a symbol,
/// the fields of its parent h go without "h.". A SymbolIdOf at the end is a symbol of names().
///
/// NULL: an index past the elements of the array (those it has, for the arrays of a vector record), a SymbolIdOf that
/// names no symbol of its table (UndefinedSymbol), a field of a level that its symbol doesn't have filled yet. With
/// [], each element that is NULL is.
class FieldPath {
public:
  /// tables: those of the engine, for the symbols that SymbolIdOf fields name. Throws std::invalid_argument "why" for
  /// a path the record doesn't have, or a SymbolIdOf on the way or at the end whose symbols have no table.
  FieldPath(const RecordInfo &info, std::string_view path, const SymbolTables &tables);
  /// A column of recordColumns(): its value, at its offset. Throws std::invalid_argument "why" for a SymbolIdOf whose
  /// symbols have no table.
  FieldPath(const detail::RecordColumn &column, const SymbolTables &tables);

  /// The field of the value
  const Field &field() const { return *_field; }
  /// With []: all the elements of an array
  bool many() const { return _many; }
  /// A SymbolIdOf value: the table of the symbols it names; else nullptr
  const SymbolStore *names() const { return _names; }
  /// The value is always at offset() in the record: a field of its struct, or an element of a fixed array
  bool direct() const { return _direct; }
  uint32_t offset() const { return _steps.empty() ? 0 : _steps[0].offset; }

  /// Calls value(p) with the value, or value(nullptr) for NULL; with [], elements(count) first, then value() for each
  /// element (only value(nullptr) when the path is NULL before the array). record: size bytes, the arrays of a vector
  /// record included. Reads the symbols without racing with their fills: from one thread at a time.
  template <typename V, typename E> void walk(const void *record, uint64_t size, V &&value, E &&elements) const {
    const auto *bytes = static_cast<const std::byte *>(record);
    walk(0, bytes, bytes, size, value, elements);
  }

private:
  struct Step {
    enum class Kind : uint8_t {
      Offset,  // into the current struct
      Symbol,  // the symbol that the SymbolIdOf here names
      Element, // an element of an array
      All,     // each element of an array
      Null,    // an index past a fixed array
    } kind;
    uint32_t offset = 0;                // Offset: added; Element, All of a fixed array: where it starts
    uint32_t index = 0;                 // Element
    uint32_t count = 0;                 // Element, All of a fixed array: its length
    uint32_t stride = 0;                // Element, All of a fixed array: the size of an element
    int32_t dim = -1;                   // Element, All of the arrays of a vector record: which, else -1
    uint32_t dimsOffset = 0;            // ... and where its descriptors are in its record
    const SymbolStore *store = nullptr; // Symbol: its table
    uint32_t need = 0;                  // Symbol: the bytes of its struct that the rest of the path reads
    uint32_t copy = 0;                  // Symbol: which of _copies
  };

  static Dim dimAt(const std::byte *record, uint32_t dimsOffset, int32_t k) {
    Dim dim;
    std::memcpy(&dim, record + dimsOffset + uint32_t(k) * sizeof(Dim), sizeof(Dim));
    return dim;
  }

  /// From step s, at in record (size bytes, the arrays of the record that the steps reach)
  template <typename V, typename E>
  void walk(size_t s, const std::byte *at, const std::byte *record, uint64_t size, V &value, E &elements) const;

  std::vector<Step> _steps;
  const Field *_field = nullptr;                      // of the value
  const SymbolStore *_names = nullptr;                // a SymbolIdOf value: the table of the symbols it names
  bool _many = false;                                 // []
  bool _direct = false;                               // one Offset step, or none
  mutable std::vector<std::vector<uint64_t>> _copies; // of the symbols on the way, from read()
};

template <typename V, typename E>
void FieldPath::walk(
    size_t s, const std::byte *at, const std::byte *record, uint64_t size, V &value, E &elements) const {
  for (; s < _steps.size(); ++s) {
    const Step &step = _steps[s];
    switch (step.kind) {
    case Step::Kind::Offset:
      at += step.offset;
      break;
    case Step::Kind::Null:
      value(nullptr);
      return;
    case Step::Kind::Symbol: {
      SymbolId id;
      std::memcpy(&id, at, 8);
      if (id >= step.store->size()) {
        value(nullptr); // UndefinedSymbol, or none of its table
        return;
      }
      record = static_cast<const std::byte *>(step.store->slot(id));
      size = step.store->slotSize();
      at = record;
      if (step.need != 0) {
        std::vector<uint64_t> &copy = _copies[step.copy];
        if (step.store->read(id, copy.data(), step.need) < step.need) {
          value(nullptr); // the level of these fields isn't filled yet
          return;
        }
        at = reinterpret_cast<const std::byte *>(copy.data());
      }
      break;
    }
    case Step::Kind::Element: {
      const Dim dim = dimAt(record, step.dimsOffset, step.dim);
      if (step.index >= dim.count || dim.offset + uint64_t(step.index + 1) * dim.elemSize > size) {
        value(nullptr);
        return;
      }
      at = record + dim.offset + uint64_t(step.index) * dim.elemSize;
      break;
    }
    case Step::Kind::All: {
      uint32_t count = step.count, stride = step.stride;
      const std::byte *first = at + step.offset;
      if (step.dim >= 0) {
        const Dim dim = dimAt(record, step.dimsOffset, step.dim);
        count = dim.offset + uint64_t(dim.count) * dim.elemSize <= size ? dim.count : 0;
        stride = dim.elemSize;
        first = record + dim.offset;
      }
      elements(count);
      for (uint32_t i = 0; i < count; ++i) {
        walk(s + 1, first + uint64_t(i) * stride, record, size, value, elements);
      }
      return;
    }
    }
  }
  value(at);
}

} // namespace native::engine
