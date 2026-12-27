// MsgPublisher<T, S> against Publisher, and handlers taking S::Id against SymbolId: the same instructions.
// samples/msg_publisher_codegen.py compiles this file at -O2 and -O3 and compares the functions of each pair.
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/Node.hpp>

using namespace native::engine;

struct ZcTickMsg {
  NN_MSG("zc.Tick", 1)
  uint64_t seq;
};

PublishResult viaPublisher(const Publisher &p, SymbolId s, const ZcTickMsg &m) { return p.publish(s, m); }
PublishResult viaMsgPublisher(const MsgPublisher<ZcTickMsg, MainSymbol> &p, MainSymbol::Id s, const ZcTickMsg &m) {
  return p.publish(s, m);
}

struct Sink {
  uint64_t sum = 0;
  void bySymbolId(SymbolId s, const ZcTickMsg &m) { sum += s * 3 + m.seq; }
  void byId(MainSymbol::Id s, const ZcTickMsg &m) { sum += s.id * 3 + m.seq; }
};
struct FnSymbolId {
  uint64_t *sum;
  void operator()(SymbolId s, const ZcTickMsg &m) const { *sum += s * 3 + m.seq; }
};
struct FnId {
  uint64_t *sum;
  void operator()(MainSymbol::Id s, const ZcTickMsg &m) const { *sum += s.id * 3 + m.seq; }
};

void subscribeAll(Dispatcher &d, Sink &sink, FnSymbolId &a, FnId &b) {
  d.subscribe<ZcTickMsg, MainSymbol, &Sink::bySymbolId>(sink);
  d.subscribe<ZcTickMsg, MainSymbol, &Sink::byId>(sink);
  d.subscribe<ZcTickMsg, MainSymbol>(a);
  d.subscribe<ZcTickMsg, MainSymbol>(b);
}
void subscribeBus(DisruptorSubscriber &bus, FnSymbolId &a, FnId &b) {
  bus.subscribeMsg<ZcTickMsg, MainSymbol>("a", a);
  bus.subscribeMsg<ZcTickMsg, MainSymbol>("b", b);
}
