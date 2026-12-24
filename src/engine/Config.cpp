#include "native/engine/Config.hpp"

#include <filesystem>

namespace native::engine {

namespace {

const ConfigValue &nullValue() {
  static const ConfigValue value;
  return value;
}

} // namespace

std::string_view ConfigValue::kindName() const {
  switch (_kind) {
  case Kind::Null:
    return "null";
  case Kind::Bool:
    return "a boolean";
  case Kind::Int:
    return "an integer";
  case Kind::Double:
    return "a number";
  case Kind::String:
    return "a text";
  case Kind::List:
    return "a list";
  case Kind::Map:
    return "a map";
  }
  return "?";
}

void ConfigValue::wrongKind(std::string_view expected) const {
  throw ConfigError(_location, "expected " + std::string(expected) + ", found " + std::string(kindName()));
}

bool ConfigValue::asBool() const {
  if (_kind != Kind::Bool) {
    wrongKind("a boolean");
  }
  return _int != 0;
}

int64_t ConfigValue::asInt() const {
  if (_kind != Kind::Int) {
    wrongKind("an integer");
  }
  return _int;
}

uint64_t ConfigValue::asUnsigned(uint64_t max) const {
  const int64_t value = asInt();
  if (value < 0 || uint64_t(value) > max) {
    throw ConfigError(_location, "expected an integer from 0 to " + std::to_string(max) + ", found " +
                                     std::to_string(value));
  }
  return uint64_t(value);
}

double ConfigValue::asDouble() const {
  if (_kind == Kind::Int) {
    return double(_int);
  }
  if (_kind != Kind::Double) {
    wrongKind("a number");
  }
  return _double;
}

const std::string &ConfigValue::asString() const {
  if (_kind != Kind::String) {
    wrongKind("a text");
  }
  return _string;
}

util::NanoDuration ConfigValue::asDuration() const {
  if (_kind == Kind::Int && _int == 0) {
    return util::NanoDuration::zero();
  }
  if (_kind != Kind::String) {
    wrongKind("a duration (100ms, 1.5s, 2m, 1d...)");
  }
  try {
    return util::parseDuration(_string);
  } catch (const std::invalid_argument &e) {
    throw ConfigError(_location, e.what());
  }
}

const ConfigValue &ConfigValue::operator[](size_t index) const {
  if (_kind != Kind::List) {
    wrongKind("a list");
  }
  return index < _items.size() ? _items[index] : nullValue();
}

ConfigValue &ConfigValue::push(ConfigValue value) {
  if (_kind != Kind::List) {
    wrongKind("a list");
  }
  _items.push_back(std::move(value));
  return _items.back();
}

const ConfigValue &ConfigValue::operator[](std::string_view key) const {
  if (_kind == Kind::Null) {
    return nullValue();
  }
  if (_kind != Kind::Map) {
    wrongKind("a map");
  }
  for (size_t i = 0; i < _keys.size(); ++i) {
    if (_keys[i] == key) {
      return _items[i];
    }
  }
  return nullValue();
}

bool ConfigValue::has(std::string_view key) const { return !(*this)[key].isNull(); }

ConfigValue &ConfigValue::set(std::string key, ConfigValue value) {
  if (_kind != Kind::Map) {
    wrongKind("a map");
  }
  for (size_t i = 0; i < _keys.size(); ++i) {
    if (_keys[i] == key) {
      _items[i] = std::move(value);
      return _items[i];
    }
  }
  _keys.push_back(std::move(key));
  _items.push_back(std::move(value));
  return _items.back();
}

const ConfigValue &ConfigValue::at(std::string_view key) const {
  const ConfigValue &value = (*this)[key];
  if (value.isNull()) {
    throw ConfigError(_location, "missing " + std::string(key));
  }
  return value;
}

std::string configDir(const ConfigValue &value) {
  std::string location = value.location();
  for (int i = 0; i < 2; ++i) {
    const size_t colon = location.rfind(':');
    if (colon == std::string::npos) {
      return {};
    }
    location.resize(colon);
  }
  return std::filesystem::path(location).parent_path().generic_string();
}

std::string configPath(const ConfigValue &value) {
  const std::string &file = value.asString();
  const std::string folder = configDir(value);
  if (file.empty() || folder.empty()) {
    return file;
  }
  // An absolute file replaces the folder. The separator is '/' on every system, like in the engine's messages
  return (std::filesystem::path(folder) / file).generic_string();
}

} // namespace native::engine
