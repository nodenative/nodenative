#pragma once

// A column of PgPublisher that a path names in a message, through its arrays and the symbols that its SymbolIdOf
// fields name. Internal: not installed with the headers.

#include "PgWire.hpp"
#include "native/engine/Fields.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {
struct RecordInfo;
class SymbolStore;
class SymbolTables;
} // namespace native::engine

namespace native::engine::pg {

/// A value of a record that a path names: a field, "price" or "inner.x"; an element of an array, "levels[2]" (or
/// "levels.2", as the column of a CSV), of a fixed array or of the arrays of a vector record, "legs[1].qty"; a field
/// of the symbol that a SymbolIdOf names, "riskFlow.maxQty", through several, "option.underlying.lotSize", and in the
/// arrays of a vector symbol, "riskFlow.limits[1].qty"; or all the elements of one array, "legs[].qty": an array of
/// PostgreSQL, {1,2}, which a text column takes as its text. In a symbol, the fields of its parent h go without "h.".
/// A SymbolIdOf at the end is the name of its symbol (symbolText()).
///
/// NULL: an index past the elements of the array (those it has, for the arrays of a vector record), a SymbolIdOf that
/// names no symbol of its table (UndefinedSymbol), a field of a level that its symbol doesn't have filled yet. With
/// [], each element that is NULL is.
class Path {
public:
  /// tables: those of the engine, for the symbols that symbol ID fields name. Throws std::invalid_argument "why" for a
  /// path the record doesn't have, or a SymbolIdOf on the way whose symbols have no table.
  Path(const RecordInfo &info, std::string_view path, const SymbolTables &tables);

  /// columnType() of the value's field, an array of them ("bigint[]") with []
  std::string columnType() const;
  /// The field of the value
  const Field &field() const { return *_field; }
  /// With []: all the elements of an array
  bool many() const { return _many; }
  /// How the value goes into its column (writeCast()): its text by default. With [] and Json, a JSON array.
  void setCast(Cast cast) { _cast = cast; }
  /// Appends the value in the text of COPY, \N for NULL. record: size bytes, its arrays included. Reads the symbols
  /// without racing with their fills: from one thread at a time.
  void append(std::string &out, const void *record, uint64_t size) const;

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
  /// From step s, at in record (size bytes, the arrays of the record that the steps reach): value(p) for the value,
  /// value(nullptr) for NULL; with [], elements(count) first, then value() for each element
  template <typename V, typename E>
  void walk(size_t s, const std::byte *at, const std::byte *record, uint64_t size, V &&value, E &&elements) const;

  std::vector<Step> _steps;
  const Field *_field = nullptr;                      // of the value
  const SymbolStore *_names = nullptr;                // a SymbolIdOf value: the table of the symbols it names
  bool _many = false;                                 // []
  Cast _cast = Cast::Text;
  mutable std::vector<std::vector<uint64_t>> _copies; // of the symbols on the way, from read()
  mutable std::string _array;                         // with []: the array before its escape for COPY
};

} // namespace native::engine::pg
