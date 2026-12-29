#pragma once

#include "native/engine/Engine.hpp"
#include "native/engine/Node.hpp"

#include <initializer_list>
#include <string_view>

/// Reading the params of the engine's own nodes (internal)

namespace native::engine {

/// The params of a node: a map with these keys only. Throws ConfigError.
const ConfigValue &
readParams(const NodeConfig &config, std::string_view type, std::initializer_list<std::string_view> keys);
/// A positive duration, or the default without the key
util::NanoDuration readInterval(const ConfigValue &params, std::string_view key, util::NanoDuration otherwise);
/// The keys startOffset, bucketSize and bucketCount of a map, over the given buckets. Throws ConfigError.
void readLatencyBuckets(const ConfigValue &map, util::LatencyReporter::Options &buckets);
/// The key latency of params: true (logged), false, or {log: true, publish: true, startOffset, bucketSize,
/// bucketCount}, the buckets by default those of the latency section. The engine's reporter of the stage of the node
/// (Engine::addLatency), nullptr without the key or if false. Throws ConfigError.
util::LatencyReporter *readLatency(Engine &engine, const NodeBase &node, std::string_view stage);
/// The symbol table of the type in params `symbols`, nullptr without the key
SymbolStore *readSymbols(Engine &engine, const ConfigValue &params);
/// The key unknownSymbols of params: add (the default), ignore or fail. Throws ConfigError.
UnknownSymbols readUnknownSymbols(const ConfigValue &params);

/// A message name that a node publishes, with its type and the capacities of its arrays
struct MessageType {
  std::string name;
  const MsgInfo *info;
  std::vector<uint32_t> capacities;
};
/// A map of message names to their types: {Quotes: md.Quote, Book: {type: md.Book, capacities: [64, 256]}}. Throws
/// ConfigError.
std::vector<MessageType> readMessageTypes(Engine &engine, const ConfigValue &messages);

} // namespace native::engine
