#include "native/engine/MsgPrinterNode.hpp"

#include "NodeParams.hpp"
#include "native/engine/Engine.hpp"

#include <stdexcept>

namespace native::engine {

namespace {

const ConfigValue &printerParams(const NodeConfig &config) {
  return readParams(config, config.type, {"messages", "format", "symbols"});
}

bool readJson(const ConfigValue &params) {
  if (!params.has("format")) {
    return false;
  }
  const std::string format = params["format"].asString();
  if (format != "pretty" && format != "json") {
    throw ConfigError(params["format"].location(), "format: pretty or json");
  }
  return format == "json";
}

} // namespace

MsgPrinterNode::MsgPrinterNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _filter(MessageFilter::fromConfig(printerParams(config).at("messages"))),
      _json(readJson(params())), _store(readSymbols(engine, params())) {}

void MsgPrinterNode::onRegisterMsg(Dispatcher &dispatcher) {
  if (!_filter.matches(dispatcher.name())) {
    return;
  }
  for (const Printed &printed : _subscribed) {
    if (printed.dispatcher == &dispatcher) {
      return;
    }
  }
  if (dispatcher.info().fields == nullptr) {
    NN_LOG_WARNING(logger(), "message {} of type {} has no NN_FIELDS: only its size is printed", dispatcher.name(),
                   dispatcher.info().type);
  }
  _subscribed.push_back({this, &dispatcher});
  dispatcher.subscribe(dispatcher.info(), _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(), &print,
                       &_subscribed.back(), this);
}

void MsgPrinterNode::preStartReceive() {
  if (_subscribed.empty()) {
    throw std::invalid_argument("msg printer " + name() +
                                " prints no message: no message name with a publisher matches " + _filter.describe());
  }
  std::string names;
  for (const std::string &message : messages()) {
    names += (names.empty() ? "" : ", ") + message;
  }
  NN_LOG_INFO(logger(), "msg printer {}: {} ({})", name(), names, _json ? "json" : "pretty");
}

std::vector<std::string> MsgPrinterNode::messages() const {
  std::vector<std::string> names;
  for (const Printed &printed : _subscribed) {
    names.push_back(printed.dispatcher->name());
  }
  return names;
}

void MsgPrinterNode::print(void *context, SymbolId symbol, const void *msg) {
  const auto &printed = *static_cast<const Printed *>(context);
  MsgPrinterNode &node = *printed.node;
  try {
    NN_LOG_INFO(node.logger(), "{}", node.format(*printed.dispatcher, symbol, msg));
    node._printed.fetch_add(1, std::memory_order_relaxed);
  } catch (const std::exception &e) {
    NN_LOG_WARNING(node.logger(), "{} not printed: {}", printed.dispatcher->name(), e.what()); // the publisher goes on
  }
}

std::string MsgPrinterNode::format(const Dispatcher &dispatcher, SymbolId symbol, const void *msg) const {
  const RecordInfo &info = dispatcher.info();
  std::string text = dispatcher.name() + " " + symbolText(symbol) + ": ";
  if (info.fields == nullptr) {
    text += std::string(info.type) + " (" + std::to_string(info.size) + " bytes, no NN_FIELDS)";
  } else if (_json) {
    text += toJson(info, msg, &engine().symbolTables());
  } else {
    text += prettyPrint(info, msg, &engine().symbolTables());
  }
  return text;
}

std::string MsgPrinterNode::symbolText(SymbolId symbol) const {
  if (symbol == UndefinedSymbol) {
    return "-";
  }
  if (_store == nullptr || symbol >= _store->size()) {
    return "#" + std::to_string(symbol);
  }
  std::string name = symbolName(_store->info(), _store->slot(symbol));
  return name.empty() ? "#" + std::to_string(symbol) : name;
}

} // namespace native::engine
