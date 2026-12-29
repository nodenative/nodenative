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
      if (key == "io" || key == "cpu" || key == "interval") {
        throw ConfigError(params[key].location(), key + " is an option of the node's thread: threads: [{name: " +
                                                      (config.thread.empty() ? std::string("net") : config.thread) +
                                                      ", " + key + ": ...}]");
      }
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

UnknownSymbols readUnknownSymbols(const ConfigValue &params) {
  if (!params.has("unknownSymbols")) {
    return UnknownSymbols::Add;
  }
  const ConfigValue &value = params["unknownSymbols"];
  const std::string mode = value.kind() == ConfigValue::Kind::String ? value.asString() : std::string();
  if (mode == "add") {
    return UnknownSymbols::Add;
  }
  if (mode == "ignore") {
    return UnknownSymbols::Ignore;
  }
  if (mode != "fail") {
    throw ConfigError(value.location(), "unknownSymbols: add (the default), ignore or fail");
  }
  return UnknownSymbols::Fail;
}

void readLatencyBuckets(const ConfigValue &map, util::LatencyReporter::Options &buckets) {
  if (map.has("startOffset")) {
    buckets.startOffset = map["startOffset"].asDuration();
  }
  if (map.has("bucketSize")) {
    buckets.bucketSize = map["bucketSize"].asDuration();
  }
  if (map.has("bucketCount")) {
    buckets.bucketCount = uint32_t(map["bucketCount"].asUnsigned(UINT32_MAX));
  }
  try {
    util::LatencyReporter::check(buckets);
  } catch (const std::invalid_argument &e) {
    const std::string_view text = e.what();
    const std::string key(text.substr(0, text.find(':')));
    throw ConfigError(map.has(key) ? map[key].location() : map.location(), e.what());
  }
}

util::LatencyReporter *readLatency(Engine &engine, const NodeBase &node, std::string_view stage) {
  const ConfigValue &value = node.params()["latency"];
  if (value.isNull()) {
    return nullptr;
  }
  LatencyOptions options;
  options.buckets = engine.latencyConfig().buckets;
  if (value.kind() == ConfigValue::Kind::Map) {
    for (const std::string &key : value.keys()) {
      if (key != "log" && key != "publish" && key != "startOffset" && key != "bucketSize" && key != "bucketCount") {
        throw ConfigError(value[key].location(),
                          "unknown key " + key + " in latency: log, publish, startOffset, bucketSize, bucketCount");
      }
    }
    readLatencyBuckets(value, options.buckets);
    options.log = value.has("log") && value["log"].asBool();
    options.publish = value.has("publish") && value["publish"].asBool();
    if (!options.log && !options.publish) {
      throw ConfigError(value.location(), "latency: log, publish or both");
    }
  } else if (value.asBool()) {
    options.log = true;
  } else {
    return nullptr;
  }
  try {
    return &engine.addLatency(node, stage, options);
  } catch (const std::exception &e) {
    throw ConfigError(value.location(), e.what());
  }
}

std::vector<MessageType> readMessageTypes(Engine &engine, const ConfigValue &messages) {
  if (messages.kind() != ConfigValue::Kind::Map || messages.size() == 0) {
    throw ConfigError(messages.location(), "messages: a map of message names to their types, e.g. Quotes: md.Quote, "
                                           "or Book: {type: md.Book, capacities: [64, 256]}");
  }
  std::vector<MessageType> result;
  for (const std::string &name : messages.keys()) {
    const ConfigValue &entry = messages[name];
    const ConfigValue &type = entry.kind() == ConfigValue::Kind::Map ? entry.at("type") : entry;
    const MsgInfo *info = engine.registry().messageOrSymbol(type.asString());
    if (info == nullptr) {
      throw ConfigError(type.location(), "unknown message type " + type.asString());
    }
    std::vector<uint32_t> capacities;
    if (entry.kind() == ConfigValue::Kind::Map && entry.has("capacities")) {
      const ConfigValue &list = entry["capacities"];
      for (size_t i = 0; i < list.size(); ++i) {
        capacities.push_back(uint32_t(list[i].asUnsigned(UINT32_MAX)));
      }
    }
    if (capacities.size() != info->dims) {
      throw ConfigError(entry.location(), "message " + name + " of type " + type.asString() + " has " +
                                              std::to_string(info->dims) + " arrays: give " +
                                              std::to_string(info->dims) +
                                              " capacities, e.g. {type: " + type.asString() + ", capacities: [64]}");
    }
    result.push_back({name, info, std::move(capacities)});
  }
  return result;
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
