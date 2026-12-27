#pragma once

#include "../util/NanoTime.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>

/// The fields of a record, by name, for the text forms of records: pretty print, JSON and CSV. NN_FIELDS
/// (RecordText.hpp) lists them in the struct, after them, in their order. Fields not listed (padding) are not in the
/// text.
///
///   struct OrderMsg {
///     NN_MSG(AppMsg::Order, 1)
///     uint64_t orderId;
///     int64_t price;
///     uint32_t qty;
///     uint32_t _pad0;
///     NN_FIELDS(OrderMsg, orderId, price, qty)
///   };
///   OrderMsg::PrettyPrint(order);   // trading.Order{orderId: 7, price: 70, qty: 7}
///
/// Field types: bool, integers, enums (as their number), float, double, char[N] (a text up to its first 0),
/// NanoTimestamp, NanoDuration, SymbolIdOf<T> (Symbol.hpp), a struct with NN_FIELDS, and arrays of these (one
/// dimension). The elements of the arrays of a vector record (NN_VMSG) need NN_FIELDS too.

namespace native::engine {

enum class FieldType : uint8_t {
  Bool,
  Int,        ///< signed, 1 to 8 bytes; also an enum with a signed type
  UInt,       ///< unsigned, 1 to 8 bytes
  Float,      ///< 4 or 8 bytes
  String,     ///< char[size], up to its first 0
  Timestamp,  ///< NanoTimestamp
  Duration,   ///< NanoDuration
  Record,     ///< a struct with NN_FIELDS
  SymbolIdOf, ///< the ID of a symbol, 8 bytes
};

struct RecordFields;
using FieldsFn = const RecordFields &(*)();
struct RecordInfo;
using SymbolTypeFn = const RecordInfo &(*)();

/// One field of a record
struct Field {
  std::string_view name;
  uint32_t offset; ///< in the record
  uint32_t size;   ///< of one value: the whole array for a String
  uint32_t count;  ///< 1, or the length of an array of values
  FieldType type;
  FieldsFn fields;     ///< a Record: the fields of its struct
  SymbolTypeFn symbol; ///< a SymbolIdOf: the symbol type it names
};

/// The fields of a struct, from NN_FIELDS
struct RecordFields {
  std::string_view name; ///< of the struct, e.g. "OrderMsg"
  std::span<const Field> fields;
};

/// A struct with NN_FIELDS
template <typename T>
concept HasFields = requires { T::nnFields(); };

/// T::nnFields, or nullptr for a struct without NN_FIELDS
template <typename T> constexpr FieldsFn fieldsFnOf() {
  if constexpr (HasFields<T>) {
    return &T::nnFields;
  } else {
    return nullptr;
  }
}

template <typename T> struct SymbolIdOf; // Symbol.hpp, and T::Id of NN_FIELDS

/// SymbolIdOf<T> (Symbol.hpp)
template <typename T>
concept IsSymbolIdOf = requires {
  T::SYMBOL_ID_OF;
  { T::symbolType() } -> std::same_as<const RecordInfo &>;
};

template <typename T> constexpr Field fieldOf(std::string_view name, uint32_t offset) {
  using V = std::remove_cv_t<T>;
  if constexpr (std::is_array_v<V>) {
    static_assert(std::rank_v<V> == 1, "arrays of one dimension only");
    using E = std::remove_cv_t<std::remove_extent_t<V>>;
    if constexpr (std::is_same_v<E, char>) {
      return {name, offset, uint32_t(sizeof(V)), 1, FieldType::String, nullptr, nullptr};
    } else {
      Field field = fieldOf<E>(name, offset);
      field.count = uint32_t(std::extent_v<V>);
      return field;
    }
  } else if constexpr (std::is_same_v<V, bool>) {
    return {name, offset, 1, 1, FieldType::Bool, nullptr, nullptr};
  } else if constexpr (std::is_enum_v<V>) {
    return fieldOf<std::underlying_type_t<V>>(name, offset);
  } else if constexpr (std::is_integral_v<V>) {
    return {name,    offset, uint32_t(sizeof(V)), 1, std::is_signed_v<V> ? FieldType::Int : FieldType::UInt,
            nullptr, nullptr};
  } else if constexpr (std::is_floating_point_v<V>) {
    static_assert(sizeof(V) == 4 || sizeof(V) == 8, "float or double");
    return {name, offset, uint32_t(sizeof(V)), 1, FieldType::Float, nullptr, nullptr};
  } else if constexpr (std::is_same_v<V, util::NanoTimestamp>) {
    return {name, offset, 8, 1, FieldType::Timestamp, nullptr, nullptr};
  } else if constexpr (std::is_same_v<V, util::NanoDuration>) {
    return {name, offset, 8, 1, FieldType::Duration, nullptr, nullptr};
  } else if constexpr (IsSymbolIdOf<V>) {
    static_assert(sizeof(V) == 8, "a SymbolIdOf has 8 bytes");
    return {name, offset, 8, 1, FieldType::SymbolIdOf, nullptr, &V::symbolType};
  } else if constexpr (HasFields<V>) {
    return {name, offset, uint32_t(sizeof(V)), 1, FieldType::Record, &V::nnFields, nullptr};
  } else {
    static_assert(sizeof(V) == 0, "a field of this type has no text form: give its struct NN_FIELDS");
    return {};
  }
}

namespace detail {

/// NN_FIELDS lists the fields in the order of the struct, each once
template <size_t N> constexpr bool inOrder(const Field (&fields)[N]) {
  for (size_t i = 1; i < N; ++i) {
    if (fields[i].offset <= fields[i - 1].offset) {
      return false;
    }
  }
  return true;
}

/// The elements of the arrays of a vector record have NN_FIELDS (a flag each: GCC doesn't compare the address of a
/// function with nullptr in a constant expression)
template <typename T> consteval bool elementsHaveFields() {
  if constexpr (requires { T::ELEM_HAS_FIELDS; }) {
    for (bool has : T::ELEM_HAS_FIELDS) {
      if (!has) {
        return false;
      }
    }
  }
  return true;
}

} // namespace detail

} // namespace native::engine
