#pragma once

#include "Config.hpp"

#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

/// A list of message names, where an entry between slashes is a regular expression (ECMAScript) that must match the
/// whole name: {"Quotes", "/Book.*/"} matches Quotes, Book and BookUS, not MyBook. Used when the engine starts, not on
/// the hot path.
class MessageFilter {
public:
  MessageFilter() = default;
  /// Throws std::invalid_argument for an empty entry or a wrong regular expression
  explicit MessageFilter(const std::vector<std::string> &entries);
  /// From a list of the config: throws ConfigError with the location of a wrong entry, or of an empty list
  static MessageFilter fromConfig(const ConfigValue &messages);

  bool matches(std::string_view name) const { return find(name) >= 0; }
  /// The index of the first entry that matches, -1 if none
  int find(std::string_view name) const;
  bool empty() const { return _entries.empty(); }
  /// The entries as given: "Quotes, /Book.*/"
  std::string describe() const;

private:
  struct Entry {
    std::string text;
    std::shared_ptr<const std::regex> regex; // null: a name
  };
  std::vector<Entry> _entries;
};

} // namespace native::engine
