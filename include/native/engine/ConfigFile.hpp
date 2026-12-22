#pragma once

#include "Config.hpp"

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace native::engine {

/// A plain value as YAML 1.2 types it: null (~, null, empty), true, false, an integer (also 0x and 0o), a number (also
/// .inf, .nan), otherwise a text. Throws ConfigError for an integer out of range.
ConfigValue scalarValue(std::string_view text, std::string location);

/// A config in YAML. Quoted values are text. Throws ConfigError with file:line:column.
ConfigValue parseYaml(std::string_view text, const std::string &file);

/// A config in JSON with // and /* */ comments and trailing commas. Throws ConfigError with file:line:column.
ConfigValue parseJson(std::string_view text, const std::string &file);

/// A config file: YAML (.yaml, .yml) or JSON with comments (.json, .jsonc)
ConfigValue loadConfigFile(const std::string &path);

/// Replaces ${provider:key} in the texts of a config. ${provider:key:-default} has a default, $${ is a ${ that is not
/// replaced. A value that is only ${...} gets its type after the replacement (port: ${env:PORT} is an integer), a value
/// with text around is text. Providers are extensible; env is there from the start.
class Interpolation {
public:
  /// The value of a key, std::nullopt if there is none
  using Provider = std::function<std::optional<std::string>(std::string_view key)>;

  Interpolation();
  Interpolation &add(std::string provider, Provider get);
  /// A provider of fixed values, e.g. arg or var
  Interpolation &addValues(std::string provider, std::map<std::string, std::string, std::less<>> values);

  /// Throws ConfigError with the location of the value for an unknown provider, or a key without value nor default
  ConfigValue apply(const ConfigValue &value) const;

private:
  std::string replace(std::string_view text, const std::string &location, bool &whole) const;
  std::map<std::string, Provider, std::less<>> _providers;
};

/// Checks a config against a JSON Schema (draft 4 to 7, which rapidjson knows), itself read by loadConfigFile. Throws
/// ConfigError with the location of the first value that doesn't match.
void validateConfig(const ConfigValue &config, const ConfigValue &schema);

} // namespace native::engine
