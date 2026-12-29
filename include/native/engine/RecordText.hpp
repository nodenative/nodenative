#pragma once

#include "Record.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

/// Text forms of records, from the fields that NN_FIELDS lists (Fields.hpp): a pretty print for logs and tests, JSON
/// and CSV, both ways. They are for tools, tests, configs and replays, not for the hot path: the binary record is what
/// goes between threads and processes.
///
///   OrderMsg::PrettyPrint(order)   trading.Order{orderId: 7, price: 70, qty: 7}
///   OrderMsg::ToJson(order)        {"orderId":7,"price":70,"qty":7}
///   OrderMsg::CsvHeader()          orderId,price,qty
///   OrderMsg::ToCsv(order)         7,70,7
///   BookMsg::ToJson(*book)         {"instrumentId":1,"levels":[{"price":100,"qty":5}],"trades":[]}
///
/// Values: numbers as C++ writes them back exactly (std::to_chars), true and false, texts quoted in a pretty print and
/// in JSON, times in ISO 8601 (2025-12-20T10:00:00.5Z), durations as in the config (1.5s). A nested struct is an
/// object, an array of values a JSON array. A CSV has a column per value: a nested struct gives columns
/// "field.inner", an array "field.0", "field.1"..., and an array of a vector record is one column with a JSON array.
///
/// A SymbolIdOf is its symbol's text (symbolText(): the name of a MainSymbol) with the tables of an engine
/// (Engine::symbolTables()), else its ID; UndefinedSymbol is null in JSON, an empty cell in a CSV, undefined in
/// PrettyPrint. Read back, a text is looked up in the table (never added), a number is an ID.
///
/// FromJson and FromCsv set every field: those missing in the JSON get their defaults (RecordInfo::defaults: 0 in a
/// symbol), padding is 0. A vector record must have its arrays already (MsgBuffer): their elements are read up to the
/// capacity. Errors throw std::invalid_argument and name the field, e.g. "levels[2].price: 1.5 is not an integer". JSON
/// keys that are not fields are refused.

namespace native::engine {

class SymbolTables;

/// The error of a text that names no symbol of its table, for a SymbolIdOf (a text is never added):
/// std::invalid_argument "path: no symbol X in the table T". symbol() is "T X": the nodes with unknownSymbols tell
/// it apart from the other errors of a record.
class UnknownSymbolError : public std::invalid_argument {
public:
  UnknownSymbolError(const std::string &what, std::string symbol)
      : std::invalid_argument(what), _symbol(std::move(symbol)) {}
  const std::string &symbol() const { return _symbol; }

private:
  std::string _symbol;
};

/// The RecordInfo of a struct with NN_FIELDS: that of a message (Msg.hpp) or symbol (Symbol.hpp), else one without
/// ID and arrays for an element or a nested struct.
template <typename T> struct RecordInfoOf {
  static const RecordInfo &get() {
    static constexpr RecordInfo info = makeRecordInfo<T, 0>(0, T::nnFields().name, 0);
    return info;
  }
};

/// Throw std::logic_error for a record type without NN_FIELDS. tables: for the text of the symbols of symbol ID fields
std::string prettyPrint(const RecordInfo &info, const void *record, const SymbolTables *tables = nullptr);
std::string toJson(const RecordInfo &info, const void *record, const SymbolTables *tables = nullptr);
/// Returns where the fields that the JSON names end: the bytes from the start of the struct to the last of them (of a
/// symbol, the level whose fields it names; a nested struct counts for the fields it names)
uint32_t fromJson(const RecordInfo &info, std::string_view json, void *record, const SymbolTables *tables = nullptr);
std::string csvHeader(const RecordInfo &info);
std::string toCsv(const RecordInfo &info, const void *record, const SymbolTables *tables = nullptr);
void fromCsv(const RecordInfo &info, std::string_view line, void *record, const SymbolTables *tables = nullptr);

namespace detail {

/// A value of a record in its text forms: a scalar field, or an element of an array of them
struct RecordColumn {
  std::string name;  ///< as in a CSV: "price", "inner.x", "values.2"
  std::string alias; ///< in a symbol, the name without the "h." of its parents: "name" for "h.name"; else empty
  const Field *field;
  uint32_t offset; ///< of the value in the record
};
/// The columns of a record, in the order of the CSV, without the arrays of a vector record. Throws std::logic_error
/// for a type without NN_FIELDS.
std::vector<RecordColumn> recordColumns(const RecordInfo &info);

/// A symbol ID field of a record, for the nodes that translate the IDs of another process into their own
struct SymbolIdPlace {
  uint32_t offset;           ///< of its first value: in the struct, or in each element of the array dim
  uint32_t count;            ///< values one after the other: 1, or the length of a fixed array of them
  int32_t dim;               ///< -1: in the struct; else in each element of that array
  const RecordInfo *symbols; ///< the symbol type it names
};
/// The symbol ID fields of a record type, then those of the elements of its arrays (NN_FIELDS), in the order of the
/// fields; none without NN_FIELDS
std::vector<SymbolIdPlace> symbolIdPlaces(const RecordInfo &info);
/// f(i, value) for each value of the places in a valid record (validRecord()) of info's layout: i the index of its
/// place, value a uint64_t & (const for a const record). fixedSize: the bytes of the record's struct to read, the
/// values beyond it, or beyond the size of an element, are not there; nor the arrays if it ends before their
/// descriptors (a symbol filled up to there).
template <typename Record, typename F>
  requires std::is_void_v<Record>
void forEachSymbolId(
    const RecordInfo &info, std::span<const SymbolIdPlace> places, Record *record, uint32_t fixedSize, F &&f) {
  using Byte = std::conditional_t<std::is_const_v<Record>, const std::byte, std::byte>;
  using Value = std::conditional_t<std::is_const_v<Record>, const uint64_t, uint64_t>;
  Byte *bytes = static_cast<Byte *>(record);
  for (size_t p = 0; p < places.size(); ++p) {
    const SymbolIdPlace &place = places[p];
    const uint64_t end = place.offset + uint64_t(place.count) * 8;
    if (place.dim < 0) {
      if (end <= fixedSize) {
        for (uint32_t i = 0; i < place.count; ++i) {
          f(p, *reinterpret_cast<Value *>(bytes + place.offset + i * 8));
        }
      }
      continue;
    }
    if (fixedSize < info.dimsOffset + uint64_t(info.dims) * sizeof(Dim)) {
      continue;
    }
    const Dim &dim = dimsOf(info, record)[place.dim];
    if (end > dim.elemSize) {
      continue;
    }
    for (uint32_t e = 0; e < dim.count; ++e) {
      Byte *element = bytes + dim.offset + uint64_t(e) * dim.elemSize;
      for (uint32_t i = 0; i < place.count; ++i) {
        f(p, *reinterpret_cast<Value *>(element + place.offset + i * 8));
      }
    }
  }
}
/// forEachSymbolId() over a record that convertRecord() wrote from `from`, a valid record of another version written
/// with a struct of fromSize bytes: only the values that `from` has, in its struct and in the elements of its arrays
/// (whose size is in `from`). The others have their defaults, or the value of the upgrade() that follows.
template <typename F>
void forEachConvertedSymbolId(const RecordInfo &info,
                               std::span<const SymbolIdPlace> places,
                               void *converted,
                               const void *from,
                               uint32_t fromSize,
                               F &&f) {
  // forEachSymbolId() reaches the elements only if the descriptors of the arrays are within the fromSize bytes: `from`
  // has them. Read there, not copied into a local array, which would cost a stack protector.
  forEachSymbolId(info, places, converted, std::min(fromSize, info.size), [&](size_t p, uint64_t &value) {
    const SymbolIdPlace &place = places[p];
    if (place.dim < 0 || place.offset + uint64_t(place.count) * 8 <= dimsOf(info, from)[place.dim].elemSize) {
      f(p, value);
    }
  });
}
/// Whether a record written with a struct of fixedSize bytes may have one of the values of places: in its struct, or in
/// the elements of its arrays (each record tells their size). An older version may have none.
bool hasSymbolIds(const RecordInfo &info, std::span<const SymbolIdPlace> places, uint32_t fixedSize);

/// The symbol ID fields of a record type value by value, for the code that reads them in each message: the offset of
/// each value in the struct, and in each element of an array. A loop over them costs less than forEachSymbolId(), which
/// checks the sizes of an older version.
struct SymbolIdFields {
  struct Value {
    uint32_t offset; ///< in the struct, or in each element of the array
    uint32_t place;  ///< the index of its SymbolIdPlace
  };
  struct Array {
    uint32_t dim;
    std::vector<Value> values;
  };
  std::vector<Value> fixed;  ///< in the struct
  std::vector<Array> arrays; ///< those whose elements have some
  bool empty() const { return fixed.empty() && arrays.empty(); }
};
/// Those of places (symbolIdPlaces())
SymbolIdFields symbolIdFields(std::span<const SymbolIdPlace> places);

/// f(place, value) for each value of the fields in a valid record (validRecord()) of info's layout, or of a newer
/// version: a struct and elements at least that large. value: a uint64_t & (const for a const record).
template <typename Record, typename F>
  requires std::is_void_v<Record>
void forEachSymbolIdField(const RecordInfo &info, const SymbolIdFields &fields, Record *record, F &&f) {
  using Byte = std::conditional_t<std::is_const_v<Record>, const std::byte, std::byte>;
  using Value = std::conditional_t<std::is_const_v<Record>, const uint64_t, uint64_t>;
  Byte *bytes = static_cast<Byte *>(record);
  for (const SymbolIdFields::Value &value : fields.fixed) {
    f(value.place, *reinterpret_cast<Value *>(bytes + value.offset));
  }
  for (const SymbolIdFields::Array &array : fields.arrays) {
    const Dim &dim = dimsOf(info, record)[array.dim];
    Byte *element = bytes + dim.offset;
    for (uint32_t e = 0; e < dim.count; ++e, element += dim.elemSize) {
      for (const SymbolIdFields::Value &value : array.values) {
        f(value.place, *reinterpret_cast<Value *>(element + value.offset));
      }
    }
  }
}

/// Whether pred(place, value) is true for each value of the fields, as forEachSymbolIdField() reads them: it stops at
/// the first that isn't
template <typename F>
bool allSymbolIdFields(const RecordInfo &info, const SymbolIdFields &fields, const void *record, F &&pred) {
  const auto *bytes = static_cast<const std::byte *>(record);
  for (const SymbolIdFields::Value &value : fields.fixed) {
    if (!pred(value.place, *reinterpret_cast<const uint64_t *>(bytes + value.offset))) {
      return false;
    }
  }
  for (const SymbolIdFields::Array &array : fields.arrays) {
    const Dim &dim = dimsOf(info, record)[array.dim];
    const std::byte *element = bytes + dim.offset;
    for (uint32_t e = 0; e < dim.count; ++e, element += dim.elemSize) {
      for (const SymbolIdFields::Value &value : array.values) {
        if (!pred(value.place, *reinterpret_cast<const uint64_t *>(element + value.offset))) {
          return false;
        }
      }
    }
  }
  return true;
}

// Set the value of a field at p from a value of another type: a text is parsed as in a CSV, a number must fit, a time
// or a duration is in nanoseconds for an integer field, a number is the ID of a symbol for a SymbolIdOf. Throw
// std::invalid_argument "path: why".
void setFieldText(
    const Field &field, void *p, std::string_view text, const std::string &path, const SymbolTables *tables = nullptr);
void setFieldBool(const Field &field, void *p, bool value, const std::string &path);
void setFieldInt(const Field &field, void *p, int64_t value, const std::string &path);
void setFieldUInt(const Field &field, void *p, uint64_t value, const std::string &path);
void setFieldFloat(const Field &field, void *p, double value, const std::string &path);
/// A NanoTimestamp (timestamp) or a NanoDuration
void setFieldNanos(const Field &field, void *p, int64_t nanos, bool timestamp, const std::string &path);

/// One value in JSON, as toJson() writes it: a scalar, or a struct as an object
void appendJsonValue(std::string &out, const Field &field, const void *p, const SymbolTables *tables = nullptr);
/// One scalar value as a cell of a CSV, without its quotes: a SymbolIdOf is empty for UndefinedSymbol
void appendTextValue(std::string &out, const Field &field, const void *p, const SymbolTables *tables = nullptr);
/// The C++ type of a field, for errors: int64_t, char[8], NanoTimestamp, SymbolIdOf<risk.Flow>
std::string fieldTypeName(const Field &field);

/// The value of an Int field of size bytes (1, 2, 4 or 8) at p
inline int64_t loadInt(const std::byte *p, uint32_t size) {
  switch (size) {
  case 1: {
    int8_t v;
    std::memcpy(&v, p, 1);
    return v;
  }
  case 2: {
    int16_t v;
    std::memcpy(&v, p, 2);
    return v;
  }
  case 4: {
    int32_t v;
    std::memcpy(&v, p, 4);
    return v;
  }
  default: {
    int64_t v;
    std::memcpy(&v, p, 8);
    return v;
  }
  }
}
/// Of a UInt field (or a Bool, 1 byte)
inline uint64_t loadUInt(const std::byte *p, uint32_t size) {
  uint64_t v = 0;
  std::memcpy(&v, p, size); // little endian
  return v;
}
/// Of a Float field: 4 or 8 bytes
inline double loadFloat(const std::byte *p, uint32_t size) {
  if (size == 4) {
    float v;
    std::memcpy(&v, p, 4);
    return v;
  }
  double v;
  std::memcpy(&v, p, 8);
  return v;
}

} // namespace detail

} // namespace native::engine

// M(C, x) for each x, up to 256 of them
#define NNI_PARENS ()
#define NNI_EXPAND(...) NNI_EXPAND4(NNI_EXPAND4(NNI_EXPAND4(NNI_EXPAND4(__VA_ARGS__))))
#define NNI_EXPAND4(...) NNI_EXPAND3(NNI_EXPAND3(NNI_EXPAND3(NNI_EXPAND3(__VA_ARGS__))))
#define NNI_EXPAND3(...) NNI_EXPAND2(NNI_EXPAND2(NNI_EXPAND2(NNI_EXPAND2(__VA_ARGS__))))
#define NNI_EXPAND2(...) NNI_EXPAND1(NNI_EXPAND1(NNI_EXPAND1(NNI_EXPAND1(__VA_ARGS__))))
#define NNI_EXPAND1(...) __VA_ARGS__
#define NNI_FOR_EACH(M, C, ...) __VA_OPT__(NNI_EXPAND(NNI_FOR_EACH_(M, C, __VA_ARGS__)))
#define NNI_FOR_EACH_(M, C, a, ...) M(C, a) __VA_OPT__(NNI_FOR_EACH_AGAIN NNI_PARENS(M, C, __VA_ARGS__))
#define NNI_FOR_EACH_AGAIN() NNI_FOR_EACH_

#define NNI_FIELD_OF(Self, f) ::native::engine::fieldOf<decltype(Self::f)>(#f, uint32_t(offsetof(Self, f))),

/// Last in a record (message, symbol, element of an array, or a struct used as a field): its name and the fields that
/// have a text form, in their order. Adds nnFields() and the static methods PrettyPrint, ToJson, FromJson, CsvHeader,
/// ToCsv and FromCsv (RecordText.hpp).
#define NN_FIELDS(Self, ...)                                                                                           \
  /** A field that names a symbol of this type: SymbolIdOf<Self> (Symbol.hpp) */                                       \
  using Id = ::native::engine::SymbolIdOf<Self>;                                                                       \
  static constexpr const ::native::engine::RecordFields &nnFields() {                                                  \
    static constexpr ::native::engine::Field fields[] = {NNI_FOR_EACH(NNI_FIELD_OF, Self, __VA_ARGS__)};               \
    static_assert(::native::engine::detail::inOrder(fields), "NN_FIELDS lists the fields in their order, each once");  \
    static_assert(::native::engine::detail::elementsHaveFields<Self>(),                                                \
                  "the elements of the arrays need NN_FIELDS too");                                                    \
    static constexpr ::native::engine::RecordFields value{#Self, fields};                                              \
    return value;                                                                                                      \
  }                                                                                                                    \
  /** Field names and values: trading.Order{orderId: 7, price: 70, qty: 7} */                                          \
  static std::string PrettyPrint(const Self &record) {                                                                 \
    return ::native::engine::prettyPrint(::native::engine::RecordInfoOf<Self>::get(), &record);                        \
  }                                                                                                                    \
  static std::string ToJson(const Self &record) {                                                                      \
    return ::native::engine::toJson(::native::engine::RecordInfoOf<Self>::get(), &record);                             \
  }                                                                                                                    \
  /** Fields missing in the JSON get their defaults. A vector record must have its arrays: in a MsgBuffer */           \
  static void FromJson(std::string_view json, Self &record) {                                                          \
    ::native::engine::fromJson(::native::engine::RecordInfoOf<Self>::get(), json, &record);                            \
  }                                                                                                                    \
  static std::string CsvHeader() { return ::native::engine::csvHeader(::native::engine::RecordInfoOf<Self>::get()); }  \
  static std::string ToCsv(const Self &record) {                                                                       \
    return ::native::engine::toCsv(::native::engine::RecordInfoOf<Self>::get(), &record);                              \
  }                                                                                                                    \
  static void FromCsv(std::string_view line, Self &record) {                                                           \
    ::native::engine::fromCsv(::native::engine::RecordInfoOf<Self>::get(), line, &record);                             \
  }
