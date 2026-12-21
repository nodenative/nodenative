#include "NodeParams.hpp"

#include <algorithm>

namespace native::engine {

const ConfigValue &
readParams(const NodeConfig &config, std::string_view type, std::initializer_list<std::string_view> keys) {
  std::string list;
  for (std::string_view key : keys) {
    list += (list.empty() ? "" : ", ") + std::string(key);
  }
  const ConfigValue &params = config.config["params"];
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? config.config.location() : params.location(),
                      "a " + std::string(type) + " needs params: " + list);
  }
  for (const std::string &key : params.keys()) {
    if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
      throw ConfigError(params[key].location(),
                        "unknown key " + key + " in the params of a " + std::string(type) + ": " + list);
    }
  }
  return params;
}

util::NanoDuration readInterval(const ConfigValue &params, std::string_view key, util::NanoDuration otherwise) {
  if (!params.has(key)) {
    return otherwise;
  }
  const util::NanoDuration value = params[key].asDuration();
  if (value <= util::NanoDuration::zero()) {
    throw ConfigError(params[key].location(), std::string(key) + " must be positive");
  }
  return value;
}

SymbolStore *readSymbols(Engine &engine, const ConfigValue &params) {
  if (!params.has("symbols")) {
    return nullptr;
  }
  const ConfigValue &symbols = params["symbols"];
  const RecordInfo *info = engine.registry().symbol(symbols.asString());
  if (info == nullptr) {
    throw ConfigError(symbols.location(), "unknown symbol type " + symbols.asString());
  }
  try {
    return &engine.symbolStoreOf(info->id, info->type);
  } catch (const std::logic_error &e) {
    throw ConfigError(symbols.location(), e.what());
  }
}

} // namespace native::engine
