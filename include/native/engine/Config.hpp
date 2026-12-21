#pragma once

#include "../util/NanoTime.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

/// An error in the config, with where the value comes from
class ConfigError : public std::runtime_error {
public:
  ConfigError(const std::string &location, const std::string &message)
      : std::runtime_error(location.empty() ? message : location + ": " + message) {}
};

/// A value of the config: null, bool, integer, number, text, list or map. The config loader fills it with the location
/// of each value (file:line:column), which the errors give. Only read at startup, never on the hot path.
class ConfigValue {
public:
  enum class Kind { Null, Bool, Int, Double, String, List, Map };

  ConfigValue() = default;
  ConfigValue(bool value) : _kind(Kind::Bool), _int(value) {}
  ConfigValue(int value) : _kind(Kind::Int), _int(value) {}
  ConfigValue(int64_t value) : _kind(Kind::Int), _int(value) {}
  ConfigValue(uint32_t value) : _kind(Kind::Int), _int(value) {}
  ConfigValue(double value) : _kind(Kind::Double), _double(value) {}
  ConfigValue(const char *value) : _kind(Kind::String), _string(value) {}
  ConfigValue(std::string value) : _kind(Kind::String), _string(std::move(value)) {}
  static ConfigValue list() { return ConfigValue(Kind::List); }
  static ConfigValue map() { return ConfigValue(Kind::Map); }

  Kind kind() const { return _kind; }
  bool isNull() const { return _kind == Kind::Null; }
  const std::string &location() const { return _location; }
  ConfigValue &setLocation(std::string location) {
    _location = std::move(location);
    return *this;
  }

  // Typed values: throw ConfigError for another kind
  bool asBool() const;
  int64_t asInt() const;
  /// An integer from 0 to max
  uint64_t asUnsigned(uint64_t max = UINT64_MAX) const;
  double asDouble() const;
  const std::string &asString() const;
  /// A duration such as 100ms, 1.5s, 2m, 1d (see util::parseDuration)
  util::NanoDuration asDuration() const;

  // Lists and maps
  size_t size() const { return _items.size(); }
  const ConfigValue &operator[](size_t index) const;
  ConfigValue &push(ConfigValue value);
  /// The value of a key of a map, or a null value
  const ConfigValue &operator[](std::string_view key) const;
  bool has(std::string_view key) const;
  ConfigValue &set(std::string key, ConfigValue value);
  const std::vector<std::string> &keys() const { return _keys; }
  /// The value of a key that must be there: throws ConfigError with the location of the map
  const ConfigValue &at(std::string_view key) const;

  std::string_view kindName() const;

private:
  explicit ConfigValue(Kind kind) : _kind(kind) {}
  [[noreturn]] void wrongKind(std::string_view expected) const;

  Kind _kind = Kind::Null;
  int64_t _int = 0;
  double _double = 0;
  std::string _string;
  std::vector<std::string> _keys;  // of a map, in the order of the config
  std::vector<ConfigValue> _items; // of a list, or the values of a map
  std::string _location;
};

/// The folder of the config file that has the value, from its location (file:line:column): empty without one
std::string configDir(const ConfigValue &value);
/// The path a text value of the config names: a relative path is relative to the folder of its config file
std::string configPath(const ConfigValue &value);

} // namespace native::engine
