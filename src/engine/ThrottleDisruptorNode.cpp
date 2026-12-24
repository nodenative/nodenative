#include "native/engine/ThrottleDisruptorNode.hpp"

#include "NodeParams.hpp"

#include <stdexcept>

namespace native::engine {

namespace {

// From the NodeConfig: they run before the base classes are constructed
const ConfigValue &throttleParams(const NodeConfig &node) {
  const ConfigValue &params = node.config["params"];
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? node.config.location() : params.location(),
                      "a ThrottleDisruptor needs params: capacity, symbols and messages");
  }
  for (const std::string &key : params.keys()) {
    if (key != "capacity" && key != "symbols" && key != "messages" && key != "fullDisruptorReport" &&
        key != "fullDisruptorInterval") {
      throw ConfigError(params[key].location(), "unknown key " + key +
                                                    " in the params of a ThrottleDisruptor: capacity, symbols, "
                                                    "messages, fullDisruptorReport, fullDisruptorInterval");
    }
  }
  return params;
}

const ConfigValue &messagesMap(const NodeConfig &node) {
  const ConfigValue &messages = throttleParams(node).at("messages");
  if (messages.kind() != ConfigValue::Kind::Map || messages.size() == 0) {
    throw ConfigError(messages.location(),
                      "messages: a map of message names or /regular expressions/ to intervals, e.g. Quotes: 100ms");
  }
  return messages;
}

MessageFilter readFilter(const NodeConfig &node) {
  const ConfigValue &messages = messagesMap(node);
  for (const std::string &key : messages.keys()) {
    try {
      MessageFilter check({key});
    } catch (const std::invalid_argument &e) {
      throw ConfigError(messages[key].location(), e.what());
    }
  }
  return MessageFilter(messages.keys());
}

std::vector<NanoDuration> readIntervals(const NodeConfig &node) {
  const ConfigValue &messages = messagesMap(node);
  std::vector<NanoDuration> intervals;
  for (const std::string &key : messages.keys()) {
    const NanoDuration interval = messages[key].asDuration();
    if (interval <= NanoDuration::zero()) {
      throw ConfigError(messages[key].location(), "the interval of " + key + " must be positive");
    }
    intervals.push_back(interval);
  }
  return intervals;
}

uint32_t readCapacity(const NodeConfig &node) {
  const ConfigValue &capacity = throttleParams(node).at("capacity");
  const uint64_t slots = capacity.asUnsigned(uint64_t(1) << 31);
  if (slots < 2) {
    throw ConfigError(capacity.location(), "capacity: at least 2 slots");
  }
  return uint32_t(slots);
}

uint64_t symbolCapacity(Engine &engine, const NodeConfig &node) {
  const ConfigValue &symbols = throttleParams(node).at("symbols");
  const RecordInfo *info = engine.registry().symbol(symbols.asString());
  if (info == nullptr) {
    throw ConfigError(symbols.location(), "unknown symbol type " + symbols.asString());
  }
  try {
    return engine.symbolStoreOf(info->id, info->type).capacity();
  } catch (const std::logic_error &e) {
    throw ConfigError(symbols.location(), e.what());
  }
}

} // namespace

ThrottleDisruptorNode::ThrottleDisruptorNode(Engine &engine, const NodeConfig &config)
    : DisruptorNode(engine, config, readFilter(config), readCapacity(config), readFullReport(throttleParams(config))),
      _intervals(readIntervals(config)), _symbols(symbolCapacity(engine, config)) {}

bool ThrottleDisruptorNode::carries(const Dispatcher &dispatcher) {
  if (filter().find(dispatcher.name()) < 0) {
    return false;
  }
  if (dispatcher.info().timeOffset == NoTimeField) {
    throw std::invalid_argument("message " + dispatcher.name() + " of type " + describeRecord(dispatcher.info()) +
                                " has no field `NanoTimestamp time`: throttle disruptor " + name() +
                                " needs it to measure the interval");
  }
  return true;
}

void ThrottleDisruptorNode::subscribeCarried(Dispatcher &dispatcher, Carried &carried) {
  Throttle &throttle = _throttles.emplace_back();
  throttle.carried = &carried;
  throttle.interval = _intervals[size_t(filter().find(dispatcher.name()))];
  throttle.timeOffset = dispatcher.info().timeOffset;
  throttle.symbols = _symbols;
  throttle.last = std::make_unique<NanoTimestamp[]>(_symbols + 1);
  std::fill_n(throttle.last.get(), _symbols + 1, NanoTimestamp::min());
  dispatcher.subscribe(dispatcher.info(), MsgSymbols::ofOrNone(*readSymbols(engine(), params())),
                       fullReport().enabled ? &ThrottleDisruptorNode::throttle<true>
                                            : &ThrottleDisruptorNode::throttle<false>,
                       &throttle, this);
  NN_LOG_DEBUG(logger(), "carries {}, at most one per {} and symbol", dispatcher.name(),
               util::formatDuration(throttle.interval));
}

template <bool Report> void ThrottleDisruptorNode::throttle(void *context, SymbolId symbol, const void *msg) {
  Throttle &throttle = *static_cast<Throttle *>(context);
  NanoTimestamp time;
  std::memcpy(&time, static_cast<const std::byte *>(msg) + throttle.timeOffset, sizeof(time));
  NanoTimestamp &last = throttle.last[symbol < throttle.symbols ? symbol : throttle.symbols];
  if (time < last + throttle.interval) {
    // One thread writes it (a name is published from one thread): no read-modify-write needed
    throttle.dropped.store(throttle.dropped.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return;
  }
  last = time;
  forward<Report>(throttle.carried, symbol, msg);
}

const ThrottleDisruptorNode::Throttle *ThrottleDisruptorNode::find(std::string_view message) const {
  for (const Throttle &throttle : _throttles) {
    if (throttle.carried->dispatcher->name() == message) {
      return &throttle;
    }
  }
  return nullptr;
}

std::optional<NanoDuration> ThrottleDisruptorNode::interval(std::string_view message) const {
  const Throttle *throttle = find(message);
  return throttle != nullptr ? std::optional(throttle->interval) : std::nullopt;
}

uint64_t ThrottleDisruptorNode::dropped(std::string_view message) const {
  const Throttle *throttle = find(message);
  return throttle != nullptr ? throttle->dropped.load(std::memory_order_relaxed) : 0;
}

} // namespace native::engine
