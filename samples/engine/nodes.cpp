// An engine built with the standard main() of nodenative_engine_main: this file only adds its messages and nodes.
//   out/cmake/engine_sample -c samples/engine/engine.yaml -i demo
//   out/cmake/engine_sample -c samples/engine/engine.jsonc --var venue=XPAR --check
#include <native/engine/Node.hpp>

using namespace native::engine;

/// Whether a venue is up: published with the ID of the venue
struct StatusMsg {
  NN_MSG("sample.Status", 1)
  uint32_t up;
  uint32_t _pad0;
  NN_FIELDS(StatusMsg, up) // its text form, e.g. for a MsgPrinter
};
NN_REGISTER_MSG(StatusMsg)

/// Publishes the status of the venue of its params when it starts publishing
class StatusNode : public NodeBase {
public:
  StatusNode(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _venues(engine.getSymbolTable<MainSymbol>()) {}

  void init() override {
    _venue = MainSymbol::Id(_venues.getIndex(MainSymbol::of(params().at("venue").asString())));
    _status = registerMsg<StatusMsg, MainSymbol>(publishName("status"));
  }
  void startPublish() override {
    StatusMsg status{};
    status.up = 1;
    _status.publish(_venue, status);
  }

private:
  SymbolTable<MainSymbol> _venues;
  MainSymbol::Id _venue;
  MsgPublisher<StatusMsg, MainSymbol> _status; // publish() takes a StatusMsg and a MainSymbol::Id
};
NN_REGISTER_NODE(StatusNode)

/// Logs the statuses it receives
class PrinterNode : public NodeBase {
public:
  PrinterNode(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _venues(engine.getSymbolTable<MainSymbol>()) {}

  void init() override {
    subscribeMsg<StatusMsg, MainSymbol, &PrinterNode::onStatus>(subscribeName("status", "Status"));
  }
  void onStatus(MainSymbol::Id venue, const StatusMsg &status) {
    NN_LOG_INFO(logger(), "{} is {}", std::string(_venues.at(venue.id).nameView()), status.up ? "up" : "down");
  }

private:
  SymbolTable<MainSymbol> _venues;
};
NN_REGISTER_NODE(PrinterNode)
