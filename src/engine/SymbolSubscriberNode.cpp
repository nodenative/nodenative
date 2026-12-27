#include "NodeParams.hpp"
#include "native/engine/SymbolNodes.hpp"

#include <stdexcept>
#include <vector>

namespace native::engine {

SymbolSubscriberNode::SymbolSubscriberNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
  const ConfigValue &params = readParams(config, config.type, {"symbols", "message"});
  _store = readSymbols(engine, params);
  if (_store == nullptr) {
    throw ConfigError(params.location(), "SymbolSubscriber: symbols is missing, the type of the table it fills");
  }
  _message = params.at("message").asString();
}

void SymbolSubscriberNode::onRegisterMsg(Dispatcher &dispatcher) {
  if (dispatcher.name() != _message) {
    return;
  }
  const MsgInfo &info = dispatcher.info();
  const RecordInfo &table = _store->info();
  if (info.symbolHash == nullptr) {
    throw std::invalid_argument("message " + _message + " of type " + describeRecord(info) +
                                " is not a symbol type: symbol subscriber " + name() +
                                " adds its messages to the "
                                "table " +
                                std::string(table.type) + " as symbols");
  }
  const std::vector<SymbolLevel> levels = symbolLevels(info);
  _prefix = commonPrefix(levels, info.identity, table);
  if (_prefix == 0) {
    throw std::invalid_argument("message " + _message + " of type " + describeRecord(info) +
                                " is not a level of the table " + std::string(table.type) + " of symbol subscriber " +
                                name() + ", or tells its symbols apart with another type");
  }
  // The ends of the levels after the identity, which is always filled, up to the prefix
  const RecordInfo *identity = symbolLevel(info, info.identity);
  const uint32_t identityEnd = std::min(identity != nullptr ? identity->size : info.size, _prefix);
  _levelEnds.push_back(identityEnd);
  for (auto level = levels.rbegin(); level != levels.rend(); ++level) {
    if (level->size > identityEnd && level->size < _prefix) {
      _levelEnds.push_back(level->size);
    }
  }
  if (_prefix > identityEnd) {
    _levelEnds.push_back(_prefix);
  }
  if (info.dims != 0) {
    _dimsBegin = info.dimsOffset;
    _dimsEnd = info.dimsOffset + info.dims * uint32_t(sizeof(Dim));
  }
  dispatcher.subscribe(info, MsgSymbols::any(), &onSymbol, this, this);
  _subscribed = true;
}

void SymbolSubscriberNode::preStartReceive() {
  if (!_subscribed) {
    throw std::invalid_argument("symbol subscriber " + name() + ": message " + _message + " has no publisher");
  }
  NN_LOG_INFO(logger(), "adds the symbols of {} to the table {}", _message, _store->info().type);
}

uint32_t SymbolSubscriberNode::filledOf(const void *msg) const {
  const auto *bytes = static_cast<const std::byte *>(msg);
  for (size_t i = _levelEnds.size() - 1; i > 0; --i) {
    for (uint32_t b = _levelEnds[i - 1]; b < _levelEnds[i]; ++b) {
      if (bytes[b] != std::byte{0} && (b < _dimsBegin || b >= _dimsEnd)) {
        return _levelEnds[i];
      }
    }
  }
  return _levelEnds[0];
}

void SymbolSubscriberNode::onSymbol(void *context, SymbolId, const void *msg) {
  auto &node = *static_cast<SymbolSubscriberNode *>(context);
  // The publishers of the name may be on several threads: a key for each
  thread_local std::vector<uint64_t> key;
  const uint64_t words = align8(node._store->info().size) / 8;
  if (key.size() < words) {
    key.resize(words);
  }
  bool differs = false;
  const SymbolId id = node._store->internRecordIfSame(msg, node._prefix, node.filledOf(msg), key.data(), differs);
  node._received.fetch_add(1, std::memory_order_relaxed);
  if (id == UndefinedSymbol) {
    node._refused.fetch_add(1, std::memory_order_relaxed);
  } else if (differs) {
    node._dropped.fetch_add(1, std::memory_order_relaxed);
  }
}

} // namespace native::engine
