// The engine of the desk sample: simulated quotes, a matcher of the UI's orders, the positions, and a plugin of the
// HTTP server. The config is desk.yaml, the UI ui/ (React), served by the HttpServer node; see README.md.
//   out/cmake/desk -c samples/desk/desk.yaml
#include "desk.hpp"

#include <native/Timer.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/EngineThread.hpp>
#include <native/engine/HttpServerNode.hpp>
#include <native/engine/Symbol.hpp>
#include <native/engine/Table.hpp>
#include <native/http.hpp>
#include <native/util/CpuTicks.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <unordered_map>
#include <vector>

using namespace native::engine;
using native::util::nanoNow;

namespace desk {

NN_REGISTER_MSG(QuoteMsg)
NN_REGISTER_MSG(OrderMsg)
NN_REGISTER_MSG(ExecutionMsg)
NN_REGISTER_MSG(PositionMsg)

namespace {

/// The instruments of the table, by the ID of their symbol in main
std::unordered_map<SymbolId, Instrument> readInstruments(Engine &engine, const std::string &table) {
  SymbolTable<MainSymbol> symbols = engine.getSymbolTable<MainSymbol>();
  std::unordered_map<SymbolId, Instrument> instruments;
  for (const Instrument &instrument : engine.table(table).rows<Instrument>()) {
    const SymbolId id = symbols.find(MainSymbol::of(std::string_view(instrument.name, strnlen(instrument.name, 16))));
    if (id != UndefinedSymbol) {
      instruments[id] = instrument;
    }
  }
  return instruments;
}

/// The multiple of tick nearest to price, as the double nearest to its decimal text: 196.51, not 196.51000000000002
double roundTo(double price, double tick) {
  constexpr double Scale = 1e8; // ticks have at most 8 decimals
  return std::round(std::round(price / tick) * tick * Scale) / Scale;
}

} // namespace

/// Publishes a quote of every instrument every interval: a random walk from refPrice. Params: instruments (the table,
/// "instruments"), interval (100ms), volatility (of a step, 0.001), spreadTicks (2), seed (random without).
class QuoteSimulator : public NodeBase {
public:
  using NodeBase::NodeBase;

  void init() override {
    _quotes = registerMsg<QuoteMsg, MainSymbol>(publishName("quotes", "Quotes"));
    const ConfigValue &p = params();
    _interval = p.has("interval") ? p["interval"].asDuration() : std::chrono::milliseconds(100);
    _volatility = p.has("volatility") ? p["volatility"].asDouble() : 0.001;
    _spreadTicks = p.has("spreadTicks") ? double(p["spreadTicks"].asUnsigned(1000)) : 2;
    _random.seed(p.has("seed") ? uint32_t(p["seed"].asUnsigned(UINT32_MAX)) : std::random_device()());
    for (const auto &[id, instrument] :
         readInstruments(engine(), p.has("instruments") ? p["instruments"].asString() : "instruments")) {
      _state.push_back({id, instrument.tick, instrument.lot, instrument.refPrice, 0});
    }
    std::sort(_state.begin(), _state.end(), [](const State &a, const State &b) { return a.symbol < b.symbol; });
  }
  void startPublish() override {
    step(); // a first quote of each at once: the UI and the matcher have prices
    _timer = engineThread()->startTimer(_interval, [this] { step(); });
  }
  void stopPublish() override {
    if (_timer) {
      _timer->close();
      _timer.reset();
    }
  }

private:
  struct State {
    SymbolId symbol;
    double tick;
    uint32_t lot;
    double mid;
    uint64_t volume;
  };

  void step() {
    const NanoTimestamp now = nanoNow();
    for (State &state : _state) {
      state.mid = std::max(state.tick, state.mid * std::exp(_volatility * _normal(_random)));
      QuoteMsg quote{};
      quote.time = now;
      quote.bid = roundTo(state.mid - _spreadTicks * state.tick / 2, state.tick);
      quote.ask = roundTo(quote.bid + _spreadTicks * state.tick, state.tick);
      quote.last = _coin(_random) ? quote.ask : quote.bid;
      state.volume += uint64_t(state.lot) * (1 + _lots(_random));
      quote.volume = state.volume;
      _quotes.publish(state.symbol, quote);
    }
  }

  Publisher _quotes;
  native::util::NanoDuration _interval{};
  double _volatility = 0;
  double _spreadTicks = 0;
  std::vector<State> _state;
  std::mt19937 _random;
  std::normal_distribution<double> _normal{0, 1};
  std::bernoulli_distribution _coin{0.5};
  std::uniform_int_distribution<uint32_t> _lots{0, 9};
  std::shared_ptr<native::Timer> _timer;
};
NN_REGISTER_NODE(QuoteSimulator)

/// Matches the orders of the UI with the latest quote: an order at the market, or a limit that crosses the quote, is
/// filled at once at the quote; another limit waits until a quote crosses it. Reads the orders and the quotes from the
/// Disruptor node of its param disruptor, on its thread. Params: disruptor, instruments ("instruments"), maxQty
/// (1000000). Measures each order, from its read in the ring to the end of its executions (latency stage "order").
class Matcher : public NodeBase {
public:
  Matcher(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config), _latency(&engine.addLatency(*this, "order", {.log = true, .publish = true})) {}

  void init() override {
    _executions = registerMsg<ExecutionMsg, MainSymbol>(publishName("executions", "Executions"));
    _bus = engine().addDisruptorSubscriber(this, params().at("disruptor").asString());
    _bus.subscribeMsg<OrderMsg, MainSymbol, &Matcher::onOrder>(subscribeName("orders", "Orders"));
    _bus.subscribeMsg<QuoteMsg, MainSymbol, &Matcher::onQuote>(subscribeName("quotes", "Quotes"));
    _instruments =
        readInstruments(engine(), params().has("instruments") ? params()["instruments"].asString() : "instruments");
    _maxQty = params().has("maxQty") ? params()["maxQty"].asUnsigned(UINT32_MAX) : 1'000'000;
  }
  void startReceive() override {
    _poller = engineThread()->addPoller([this] { return _bus.poll() > 0; });
  }
  void stopReceive() override { engineThread()->removePoller(_poller); }

  void onOrder(SymbolId symbol, const OrderMsg &order) {
    const uint64_t start = native::util::cpuTicks();
    match(symbol, order);
    _latency->recordSince(start);
  }

  void onQuote(SymbolId symbol, const QuoteMsg &quote) {
    _quotes[symbol] = quote;
    auto resting = _resting.find(symbol);
    if (resting == _resting.end()) {
      return;
    }
    std::vector<OrderMsg> &orders = resting->second;
    for (size_t i = 0; i < orders.size();) {
      if (crosses(orders[i], quote)) {
        fill(symbol, orders[i], quote);
        orders.erase(orders.begin() + ptrdiff_t(i));
      } else {
        ++i;
      }
    }
  }

private:
  static bool crosses(const OrderMsg &order, const QuoteMsg &quote) {
    return order.price == 0 || (order.side == Side::Buy ? order.price >= quote.ask : order.price <= quote.bid);
  }

  void match(SymbolId symbol, const OrderMsg &order) {
    const auto instrument = _instruments.find(symbol);
    if (instrument == _instruments.end()) {
      return reject(order, "unknown instrument");
    }
    if (order.side != Side::Buy && order.side != Side::Sell) {
      return reject(order, "side is 1 (buy) or -1 (sell)");
    }
    const uint32_t lot = instrument->second.lot;
    if (order.qty == 0 || order.qty > _maxQty || order.qty % lot != 0) {
      return reject(order, "qty: a multiple of " + std::to_string(lot) + " up to " + std::to_string(_maxQty));
    }
    const double tick = instrument->second.tick;
    if (order.price < 0 || std::abs(order.price - roundTo(order.price, tick)) > tick * 1e-6) {
      return reject(order, "price: 0 (market) or a multiple of " + std::to_string(tick));
    }
    const auto quote = _quotes.find(symbol);
    if (quote == _quotes.end()) {
      return reject(order, "no price yet");
    }
    if (crosses(order, quote->second)) {
      return fill(symbol, order, quote->second);
    }
    _resting[symbol].push_back(order);
    publish(symbol, order, ExecStatus::Accepted, order.price, "");
  }

  void fill(SymbolId symbol, const OrderMsg &order, const QuoteMsg &quote) {
    publish(symbol, order, ExecStatus::Filled, order.side == Side::Buy ? quote.ask : quote.bid, "");
  }
  void reject(const OrderMsg &order, std::string_view why) {
    publish(UndefinedSymbol, order, ExecStatus::Rejected, order.price, why);
  }
  void publish(SymbolId symbol, const OrderMsg &order, ExecStatus status, double price, std::string_view text) {
    ExecutionMsg execution{};
    execution.time = nanoNow();
    execution.orderId = order.orderId;
    execution.price = price;
    execution.qty = order.qty;
    execution.side = order.side;
    execution.status = status;
    std::memcpy(execution.trader, order.trader, sizeof(execution.trader));
    setText(execution.text, text);
    _executions.publish(symbol, execution);
  }

  native::util::LatencyReporter *_latency; // the engine's
  DisruptorSubscriber _bus;
  uint64_t _poller = 0;
  Publisher _executions;
  std::unordered_map<SymbolId, Instrument> _instruments;
  std::unordered_map<SymbolId, QuoteMsg> _quotes;
  std::unordered_map<SymbolId, std::vector<OrderMsg>> _resting;
  uint64_t _maxQty = 0;
};
NN_REGISTER_NODE(Matcher)

/// The position of the desk in each instrument, from the fills, valued at the middle of the quotes. On the thread of
/// the Matcher: the executions come without a ring, the quotes from the Disruptor node of its param disruptor.
class PositionKeeper : public NodeBase {
public:
  using NodeBase::NodeBase;

  void init() override {
    _positions = registerMsg<PositionMsg, MainSymbol>(publishName("positions", "Positions"));
    subscribeMsg<ExecutionMsg, MainSymbol, &PositionKeeper::onExecution>(subscribeName("executions", "Executions"));
    _bus = engine().addDisruptorSubscriber(this, params().at("disruptor").asString());
    _bus.subscribeMsg<QuoteMsg, MainSymbol, &PositionKeeper::onQuote>(subscribeName("quotes", "Quotes"));
  }
  void startReceive() override {
    _poller = engineThread()->addPoller([this] { return _bus.poll() > 0; });
  }
  void stopReceive() override { engineThread()->removePoller(_poller); }

  void onExecution(SymbolId symbol, const ExecutionMsg &execution) {
    if (execution.status != ExecStatus::Filled) {
      return;
    }
    PositionMsg &position = _state[symbol].position;
    const int64_t qty = int64_t(execution.qty) * int64_t(execution.side);
    if (position.qty == 0 || (position.qty > 0) == (qty > 0)) { // opens or adds
      position.avgPrice =
          (position.avgPrice * double(position.qty) + execution.price * double(qty)) / double(position.qty + qty);
      position.qty += qty;
    } else { // closes, then maybe opens the other way
      const int64_t closed = std::min(std::abs(qty), std::abs(position.qty)) * (position.qty > 0 ? 1 : -1);
      position.realized += double(closed) * (execution.price - position.avgPrice);
      position.qty += qty;
      if (position.qty == 0) {
        position.avgPrice = 0;
      } else if ((position.qty > 0) == (qty > 0)) {
        position.avgPrice = execution.price; // the rest is a new position the other way
      }
    }
    publish(symbol);
  }

  void onQuote(SymbolId symbol, const QuoteMsg &quote) {
    State &state = _state[symbol];
    state.mid = (quote.bid + quote.ask) / 2;
    if (state.position.qty != 0) {
      publish(symbol);
    }
  }

private:
  struct State {
    PositionMsg position{};
    double mid = 0;
  };
  void publish(SymbolId symbol) {
    State &state = _state[symbol];
    state.position.time = nanoNow();
    state.position.unrealized = state.mid == 0 ? 0 : double(state.position.qty) * (state.mid - state.position.avgPrice);
    _positions.publish(symbol, state.position);
  }

  Publisher _positions;
  DisruptorSubscriber _bus;
  uint64_t _poller = 0;
  std::unordered_map<SymbolId, State> _state;
};
NN_REGISTER_NODE(PositionKeeper)

/// A plugin of the HTTP server: GET <path>/me gives the user of the request, {"name": "ann", "roles": ["trader"]},
/// 401 without one. The UI asks it after the login, to show what the user may do.
class WhoAmI : public HttpPlugin {
public:
  WhoAmI(HttpServerNode &, const ConfigValue &) {}

  void setup(native::http::ServerPlugin &router, size_t) override {
    router.getSync("/me", [](std::shared_ptr<native::http::ServerConnection> connection) {
      native::http::ServerResponse &response = connection->getResponse();
      response.setHeader("Content-Type", "application/json");
      const native::http::Principal *user = connection->getRequest().getPrincipal();
      if (user == nullptr) {
        response.setStatus(401);
        response.end("{\"error\":\"no user\"}\n");
        return;
      }
      std::string json = "{\"name\":" + quote(user->name) + ",\"roles\":[";
      for (size_t i = 0; i < user->roles.size(); ++i) {
        json += (i == 0 ? "" : ",") + quote(user->roles[i]);
      }
      response.end(json + "]}\n");
    });
  }

private:
  static std::string quote(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
      if (c == '"' || c == '\\') {
        out += '\\';
        out += c;
      } else if (static_cast<unsigned char>(c) < 0x20) {
        char escaped[8];
        std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
        out += escaped;
      } else {
        out += c;
      }
    }
    return out + "\"";
  }
};
NN_REGISTER_HTTP_PLUGIN(WhoAmI)

} // namespace desk
