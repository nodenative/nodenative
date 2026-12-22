#include "native/engine/ConfigFile.hpp"

#include <rapidjson/cursorstreamwrapper.h>
#include <rapidjson/document.h>
#include <rapidjson/error/en.h>
#include <rapidjson/reader.h>
#include <rapidjson/schema.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <yaml-cpp/yaml.h>

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

namespace native::engine {

namespace {

std::string at(const std::string &file, size_t line, size_t column) {
  return file + ":" + std::to_string(line) + ":" + std::to_string(column);
}

bool isDigits(std::string_view text, bool hex = false) {
  if (text.empty()) {
    return false;
  }
  for (const char c : text) {
    const bool digit = (c >= '0' && c <= '9') || (hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')));
    if (!digit) {
      return false;
    }
  }
  return true;
}

/// [-+]?(\.[0-9]+|[0-9]+(\.[0-9]*)?)([eE][-+]?[0-9]+)?
bool isNumber(std::string_view text) {
  size_t i = 0;
  if (i < text.size() && (text[i] == '-' || text[i] == '+')) {
    ++i;
  }
  size_t digits = 0;
  while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
    ++i;
    ++digits;
  }
  if (i < text.size() && text[i] == '.') {
    ++i;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
      ++i;
      ++digits;
    }
  }
  if (digits == 0) {
    return false;
  }
  if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
    ++i;
    if (i < text.size() && (text[i] == '-' || text[i] == '+')) {
      ++i;
    }
    if (!isDigits(text.substr(i))) {
      return false;
    }
    i = text.size();
  }
  return i == text.size();
}

ConfigValue integer(std::string_view digits, int base, bool negative, std::string location) {
  uint64_t value = 0;
  const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
  const uint64_t limit = negative ? uint64_t(std::numeric_limits<int64_t>::max()) + 1
                                  : uint64_t(std::numeric_limits<int64_t>::max());
  if (error != std::errc() || end != digits.data() + digits.size() || value > limit) {
    throw ConfigError(location, "integer out of range");
  }
  const int64_t result = negative ? int64_t(0 - value) : int64_t(value);
  return ConfigValue(result).setLocation(std::move(location));
}

// YAML

void checkKey(const ConfigValue &map, const std::string &key, const std::string &location) {
  if (map.has(key)) {
    throw ConfigError(location, "the key " + key + " is there twice");
  }
}

std::string yamlLocation(const YAML::Mark &mark, const std::string &file, const std::string &fallback) {
  if (mark.is_null() || mark.line < 0) {
    return fallback;
  }
  return at(file, size_t(mark.line) + 1, size_t(mark.column) + 1);
}

ConfigValue fromYaml(const YAML::Node &node, const std::string &file, const std::string &parentLocation) {
  const std::string location = yamlLocation(node.Mark(), file, parentLocation);
  switch (node.Type()) {
  case YAML::NodeType::Undefined:
  case YAML::NodeType::Null:
    return ConfigValue().setLocation(location);
  case YAML::NodeType::Scalar: {
    const std::string &tag = node.Tag();
    if (tag == "!" || tag == "tag:yaml.org,2002:str") { // quoted, or !!str
      return ConfigValue(node.Scalar()).setLocation(location);
    }
    return scalarValue(node.Scalar(), location);
  }
  case YAML::NodeType::Sequence: {
    ConfigValue list = ConfigValue::list();
    list.setLocation(location);
    for (const YAML::Node &item : node) {
      list.push(fromYaml(item, file, location));
    }
    return list;
  }
  case YAML::NodeType::Map: {
    ConfigValue map = ConfigValue::map();
    map.setLocation(location);
    for (const auto &entry : node) {
      if (!entry.first.IsScalar()) {
        throw ConfigError(yamlLocation(entry.first.Mark(), file, location), "a key is a text");
      }
      const std::string key = entry.first.Scalar();
      const std::string keyLocation = yamlLocation(entry.first.Mark(), file, location);
      checkKey(map, key, keyLocation);
      ConfigValue value = fromYaml(entry.second, file, keyLocation);
      map.set(key, std::move(value));
    }
    return map;
  }
  }
  return ConfigValue().setLocation(location);
}

// JSON

using JsonStream = rapidjson::CursorStreamWrapper<rapidjson::StringStream>;

/// Builds the ConfigValue of a JSON text, with the location of each value
class JsonHandler : public rapidjson::BaseReaderHandler<rapidjson::UTF8<>, JsonHandler> {
public:
  JsonHandler(const JsonStream &stream, const std::string &file) : _stream(stream), _file(file) {}

  bool Null() { return add(ConfigValue(), 4); }
  bool Bool(bool value) { return add(ConfigValue(value), value ? 4 : 5); }
  bool RawNumber(const char *text, rapidjson::SizeType length, bool) {
    const std::string location = here(length);
    return add(scalarValue(std::string_view(text, length), location), length);
  }
  bool String(const char *text, rapidjson::SizeType length, bool) {
    return add(ConfigValue(std::string(text, length)), length + 2);
  }
  bool StartObject() { return open(ConfigValue::map()); }
  bool Key(const char *text, rapidjson::SizeType length, bool) {
    _key.assign(text, length);
    _keyLocation = here(length + 2);
    if (_stack.back()->has(_key)) {
      _error = ConfigError(_keyLocation, "the key " + _key + " is there twice").what();
      return false;
    }
    return true;
  }
  bool EndObject(rapidjson::SizeType) {
    _stack.pop_back();
    return true;
  }
  bool StartArray() { return open(ConfigValue::list()); }
  bool EndArray(rapidjson::SizeType) {
    _stack.pop_back();
    return true;
  }

  ConfigValue root;
  std::string _error;

private:
  /// The location of a token of this length that ends here
  std::string here(size_t length) const {
    const size_t column = _stream.GetColumn();
    return at(_file, _stream.GetLine(), column >= length ? column - length + 1 : 1);
  }
  bool add(ConfigValue value, size_t length) {
    if (value.location().empty()) {
      value.setLocation(here(length));
    }
    insert(std::move(value));
    return true;
  }
  bool open(ConfigValue container) {
    container.setLocation(here(1));
    _stack.push_back(&insert(std::move(container)));
    return true;
  }
  ConfigValue &insert(ConfigValue value) {
    if (_stack.empty()) {
      root = std::move(value);
      return root;
    }
    ConfigValue &parent = *_stack.back();
    if (parent.kind() == ConfigValue::Kind::List) {
      return parent.push(std::move(value));
    }
    return parent.set(_key, std::move(value));
  }

  const JsonStream &_stream;
  const std::string &_file;
  std::vector<ConfigValue *> _stack;
  std::string _key;
  std::string _keyLocation;
};

// JSON Schema

void toJson(const ConfigValue &value, rapidjson::Value &out, rapidjson::Document::AllocatorType &allocator) {
  switch (value.kind()) {
  case ConfigValue::Kind::Null:
    out.SetNull();
    break;
  case ConfigValue::Kind::Bool:
    out.SetBool(value.asBool());
    break;
  case ConfigValue::Kind::Int:
    out.SetInt64(value.asInt());
    break;
  case ConfigValue::Kind::Double:
    out.SetDouble(value.asDouble());
    break;
  case ConfigValue::Kind::String:
    out.SetString(value.asString().c_str(), rapidjson::SizeType(value.asString().size()), allocator);
    break;
  case ConfigValue::Kind::List:
    out.SetArray();
    for (size_t i = 0; i < value.size(); ++i) {
      rapidjson::Value item;
      toJson(value[i], item, allocator);
      out.PushBack(item, allocator);
    }
    break;
  case ConfigValue::Kind::Map:
    out.SetObject();
    for (const std::string &key : value.keys()) {
      rapidjson::Value name(key.c_str(), rapidjson::SizeType(key.size()), allocator);
      rapidjson::Value item;
      toJson(value[key], item, allocator);
      out.AddMember(name, item, allocator);
    }
    break;
  }
}

template <typename Value> std::string jsonText(const Value &value) {
  if (value.IsString()) {
    return std::string(value.GetString(), value.GetStringLength());
  }
  if (value.IsArray()) {
    std::string text;
    for (const auto &item : value.GetArray()) {
      text += (text.empty() ? "" : ", ") + jsonText(item);
    }
    return text;
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  value.Accept(writer);
  return buffer.GetString();
}

/// The value at a JSON pointer such as /nodes/0/name
const ConfigValue &valueAt(const ConfigValue &root, const std::string &pointer) {
  const ConfigValue *value = &root;
  size_t i = 1;
  while (i <= pointer.size() && i > 0 && pointer.size() > 1) {
    const size_t end = std::min(pointer.find('/', i), pointer.size());
    std::string token = pointer.substr(i, end - i);
    for (size_t k = 0; (k = token.find("~1", k)) != std::string::npos;) {
      token.replace(k, 2, "/");
    }
    for (size_t k = 0; (k = token.find("~0", k)) != std::string::npos;) {
      token.replace(k, 2, "~");
    }
    const ConfigValue *next = nullptr;
    if (value->kind() == ConfigValue::Kind::Map) {
      next = &(*value)[token];
    } else if (value->kind() == ConfigValue::Kind::List) {
      next = &(*value)[size_t(std::strtoull(token.c_str(), nullptr, 10))];
    }
    if (next == nullptr || next->isNull()) {
      break;
    }
    value = next;
    i = end + 1;
  }
  return *value;
}

} // namespace

ConfigValue scalarValue(std::string_view text, std::string location) {
  if (text.empty() || text == "~" || text == "null" || text == "Null" || text == "NULL") {
    return ConfigValue().setLocation(std::move(location));
  }
  if (text == "true" || text == "True" || text == "TRUE") {
    return ConfigValue(true).setLocation(std::move(location));
  }
  if (text == "false" || text == "False" || text == "FALSE") {
    return ConfigValue(false).setLocation(std::move(location));
  }
  const bool negative = text[0] == '-';
  const std::string_view unsigned_ = text[0] == '-' || text[0] == '+' ? text.substr(1) : text;
  if (isDigits(unsigned_)) {
    return integer(unsigned_, 10, negative, std::move(location));
  }
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'o') &&
      isDigits(text.substr(2), text[1] == 'x')) {
    return integer(text.substr(2), text[1] == 'x' ? 16 : 8, false, std::move(location));
  }
  if (isNumber(text)) {
    return ConfigValue(std::strtod(std::string(text).c_str(), nullptr)).setLocation(std::move(location));
  }
  const std::string_view magnitude = text[0] == '-' || text[0] == '+' ? text.substr(1) : text;
  if (magnitude == ".inf" || magnitude == ".Inf" || magnitude == ".INF") {
    const double inf = std::numeric_limits<double>::infinity();
    return ConfigValue(negative ? -inf : inf).setLocation(std::move(location));
  }
  if (text == ".nan" || text == ".NaN" || text == ".NAN") {
    return ConfigValue(std::numeric_limits<double>::quiet_NaN()).setLocation(std::move(location));
  }
  return ConfigValue(std::string(text)).setLocation(std::move(location));
}

ConfigValue parseYaml(std::string_view text, const std::string &file) {
  YAML::Node root;
  try {
    root = YAML::Load(std::string(text));
  } catch (const YAML::Exception &e) {
    throw ConfigError(yamlLocation(e.mark, file, file), e.msg);
  }
  return fromYaml(root, file, file);
}

ConfigValue parseJson(std::string_view text, const std::string &file) {
  const std::string copy(text); // rapidjson reads a 0-terminated text
  rapidjson::StringStream input(copy.c_str());
  JsonStream stream(input);
  JsonHandler handler(stream, file);
  rapidjson::Reader reader;
  constexpr unsigned Flags = rapidjson::kParseCommentsFlag | rapidjson::kParseTrailingCommasFlag |
                             rapidjson::kParseNumbersAsStringsFlag | rapidjson::kParseFullPrecisionFlag;
  if (!reader.Parse<Flags>(stream, handler)) {
    if (!handler._error.empty()) {
      throw ConfigError("", handler._error);
    }
    const size_t offset = reader.GetErrorOffset();
    size_t line = 1;
    size_t column = 1;
    for (size_t i = 0; i < offset && i < copy.size(); ++i) {
      if (copy[i] == '\n') {
        ++line;
        column = 1;
      } else {
        ++column;
      }
    }
    throw ConfigError(at(file, line, column), rapidjson::GetParseError_En(reader.GetParseErrorCode()));
  }
  return std::move(handler.root);
}

ConfigValue loadConfigFile(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw ConfigError(path, "can't read the file");
  }
  std::stringstream text;
  text << in.rdbuf();
  const auto endsWith = [&path](std::string_view suffix) {
    return path.size() >= suffix.size() && path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0;
  };
  if (endsWith(".yaml") || endsWith(".yml")) {
    return parseYaml(text.str(), path);
  }
  if (endsWith(".json") || endsWith(".jsonc")) {
    return parseJson(text.str(), path);
  }
  throw ConfigError(path, "unknown format: .yaml, .yml, .json or .jsonc");
}

Interpolation::Interpolation() {
  add("env", [](std::string_view key) -> std::optional<std::string> {
    const char *value = std::getenv(std::string(key).c_str());
    return value != nullptr ? std::optional<std::string>(value) : std::nullopt;
  });
}

Interpolation &Interpolation::add(std::string provider, Provider get) {
  _providers[std::move(provider)] = std::move(get);
  return *this;
}

Interpolation &Interpolation::addValues(std::string provider, std::map<std::string, std::string, std::less<>> values) {
  return add(std::move(provider), [values = std::move(values)](std::string_view key) -> std::optional<std::string> {
    const auto it = values.find(key);
    return it != values.end() ? std::optional<std::string>(it->second) : std::nullopt;
  });
}

std::string Interpolation::replace(std::string_view text, const std::string &location, bool &whole) const {
  std::string out;
  size_t expressions = 0;
  bool other = false;
  for (size_t i = 0; i < text.size();) {
    if (text.compare(i, 3, "$${") == 0) {
      out += "${";
      i += 3;
      other = true;
      continue;
    }
    if (text.compare(i, 2, "${") != 0) {
      out += text[i++];
      other = true;
      continue;
    }
    const size_t end = text.find('}', i + 2);
    if (end == std::string_view::npos) {
      throw ConfigError(location, "${ without } in " + std::string(text));
    }
    const std::string_view expression = text.substr(i + 2, end - i - 2);
    const size_t colon = expression.find(':');
    if (colon == std::string_view::npos) {
      throw ConfigError(location, "${" + std::string(expression) + "} has no provider: ${provider:key}");
    }
    const std::string_view provider = expression.substr(0, colon);
    std::string_view key = expression.substr(colon + 1);
    std::optional<std::string_view> defaultValue;
    if (const size_t dash = key.find(":-"); dash != std::string_view::npos) {
      defaultValue = key.substr(dash + 2);
      key = key.substr(0, dash);
    }
    const auto it = _providers.find(provider);
    if (it == _providers.end()) {
      throw ConfigError(location, "unknown provider " + std::string(provider) + " in ${" + std::string(expression) +
                                      "}");
    }
    std::optional<std::string> value = it->second(key);
    if (!value && defaultValue) {
      value = std::string(*defaultValue);
    }
    if (!value) {
      throw ConfigError(location, "no value for ${" + std::string(expression) + "}");
    }
    out += *value;
    ++expressions;
    i = end + 1;
  }
  whole = expressions == 1 && !other;
  return out;
}

ConfigValue Interpolation::apply(const ConfigValue &value) const {
  switch (value.kind()) {
  case ConfigValue::Kind::String: {
    if (value.asString().find("${") == std::string::npos) {
      return value;
    }
    bool whole = false;
    std::string text = replace(value.asString(), value.location(), whole);
    if (whole) {
      return scalarValue(text, value.location());
    }
    return ConfigValue(std::move(text)).setLocation(value.location());
  }
  case ConfigValue::Kind::List: {
    ConfigValue list = ConfigValue::list();
    list.setLocation(value.location());
    for (size_t i = 0; i < value.size(); ++i) {
      list.push(apply(value[i]));
    }
    return list;
  }
  case ConfigValue::Kind::Map: {
    ConfigValue map = ConfigValue::map();
    map.setLocation(value.location());
    for (const std::string &key : value.keys()) {
      map.set(key, apply(value[key]));
    }
    return map;
  }
  default:
    return value;
  }
}

void validateConfig(const ConfigValue &config, const ConfigValue &schema) {
  rapidjson::Document schemaJson;
  toJson(schema, schemaJson, schemaJson.GetAllocator());
  const rapidjson::SchemaDocument schemaDocument(schemaJson);
  rapidjson::Document document;
  toJson(config, document, document.GetAllocator());
  rapidjson::SchemaValidator validator(schemaDocument);
  if (document.Accept(validator)) {
    return;
  }
  rapidjson::StringBuffer pointer;
  validator.GetInvalidDocumentPointer().StringifyUriFragment(pointer);
  std::string path = pointer.GetString(); // #/nodes/0
  path = path.size() > 1 ? path.substr(1) : std::string();
  for (size_t k = 0; (k = path.find("%2F", k)) != std::string::npos;) {
    path.replace(k, 3, "/");
  }
  std::string message = rapidjson::GetValidateError_En(validator.GetInvalidSchemaCode());
  const auto &errors = validator.GetError();
  const char *keyword = validator.GetInvalidSchemaKeyword();
  if (errors.IsObject() && errors.HasMember(keyword)) {
    const auto &error = errors[keyword];
    for (const char *name : {"actual", "expected", "missing", "disallowed", "duplicates", "matches"}) {
      const std::string placeholder = std::string("%") + name;
      if (const size_t k = message.find(placeholder); k != std::string::npos && error.IsObject() &&
                                                      error.HasMember(name)) {
        message.replace(k, placeholder.size(), jsonText(error[name]));
      }
    }
  }
  const ConfigValue &value = valueAt(config, path);
  throw ConfigError(value.location(), "doesn't match the schema at " + (path.empty() ? "/" : path) + ": " + message);
}

} // namespace native::engine
