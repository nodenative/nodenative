#pragma once

#include <cstddef>
#include <functional>
#include <string_view>

namespace native::util {

/// A hash of texts for unordered containers keyed by std::string that are looked up by std::string_view, without a
/// copy: std::unordered_map<std::string, T, StringHash, std::equal_to<>>
struct StringHash {
  using is_transparent = void;
  size_t operator()(std::string_view text) const noexcept { return std::hash<std::string_view>()(text); }
};

} // namespace native::util
