// Dispatcher::publish() on one thread, through a Publisher, to the subscribers of the message name:
//   same       a message to one subscriber of its version: the pointer as it is
//   convert    a version 1 message, e.g. from a bridge of another process, to one subscriber of version 2: a copy
//   upgrade    the same with a version 2 that has upgrade(), which sets its new field
//   defaults   the same with a version 2 whose new field has a default (flags = 1), without upgrade(): the conversion
//              copies it from T{}, where it wrote 0 before
//   book       a book of 10 levels, version 1, to a subscriber of version 1 and one of version 2 (new element field)
//   build      a book of 10 levels built for each publish (clear(), then push() and two fields per level), to a
//              subscriber of its version
// The nanoseconds of a publish, the median of ROUNDS rounds of 10 million publishes, the cases in turns in each round,
// and the allocations during the publishes.
//
// usage: dispatcher_benchmark [ROUNDS]   (15 by default). The machine must be idle: check uptime.
#include <native/engine/Dispatcher.hpp>
#include <native/engine/Msg.hpp>
#include <native/util/Cpu.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

using namespace native::engine;
using native::util::opaque;

namespace {

std::atomic<uint64_t> allocations{0};

} // namespace

void *operator new(std::size_t size) {
  allocations.fetch_add(1, std::memory_order_relaxed);
  if (void *p = std::malloc(size == 0 ? 1 : size)) {
    return p;
  }
  throw std::bad_alloc();
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }

namespace {

struct OrderMsg {
  NN_MSG("bench.Order", 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
};
struct OrderV2Msg {
  NN_MSG("bench.Order", 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags;
  uint32_t _pad1;
};

struct UpOrderMsg {
  NN_MSG("bench.UpOrder", 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
};
struct UpOrderV2Msg {
  NN_MSG("bench.UpOrder", 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags;
  uint32_t _pad1;
  void upgrade(uint32_t) { flags = 1; }
};

struct DefOrderMsg {
  NN_MSG("bench.DefOrder", 1)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
};
struct DefOrderV2Msg {
  NN_MSG("bench.DefOrder", 2)
  uint64_t orderId;
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t flags = 1;
  uint32_t _pad1;
};

struct Level {
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
};
struct LevelV2 {
  int64_t price;
  uint32_t qty;
  uint32_t _pad0;
  uint32_t orders;
  uint32_t _pad1;
};
struct BookMsg {
  NN_VMSG("bench.Book", 1, (Level, levels))
  uint64_t seq;
};
struct BookV2Msg {
  NN_VMSG("bench.Book", 2, (LevelV2, levels))
  uint64_t seq;
  uint64_t flags;
};

constexpr uint64_t Publishes = 10'000'000;
constexpr uint32_t Levels = 10;

struct Sink {
  uint64_t total = 0;
  void onOrder(SymbolId symbol, const OrderV2Msg &msg) { total += msg.orderId + msg.flags + symbol; }
  void onUpOrder(SymbolId symbol, const UpOrderV2Msg &msg) { total += msg.orderId + msg.flags + symbol; }
  uint32_t defFlags = 0; // the flags of the last DefOrder
  void onDefOrder(SymbolId symbol, const DefOrderV2Msg &msg) {
    total += msg.orderId + msg.flags + symbol;
    defFlags = msg.flags;
  }
  void onBook(SymbolId symbol, const BookMsg &msg) { total += msg.seq + msg.levels().size() + symbol; }
  void onBookV2(SymbolId symbol, const BookV2Msg &msg) { total += msg.seq + msg.levels()[0].orders + symbol; }
};

/// Sets the field that changes with each publish
void vary(OrderV2Msg &msg, uint64_t i) { msg.orderId = i; }
void vary(OrderMsg &msg, uint64_t i) { msg.orderId = i; }
void vary(UpOrderMsg &msg, uint64_t i) { msg.orderId = i; }
void vary(DefOrderMsg &msg, uint64_t i) { msg.orderId = i; }
void vary(BookMsg &msg, uint64_t i) { msg.seq = i; }

template <typename T> double nsPerPublish(const Publisher &publisher, T &msg, uint64_t &allocated) {
  const uint64_t before = allocations.load();
  const auto start = std::chrono::steady_clock::now();
  for (uint64_t i = 0; i < Publishes; ++i) {
    vary(msg, i);
    opaque(&msg);
    publisher.publish(SymbolId(i & 7), msg);
  }
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
  allocated += allocations.load() - before;
  return double(ns.count()) / double(Publishes);
}

/// The same, a book built for each publish
double nsPerBuild(const Publisher &publisher, MsgBuffer<BookMsg> &buffer, uint64_t &allocated) {
  const uint64_t before = allocations.load();
  const auto start = std::chrono::steady_clock::now();
  for (uint64_t i = 0; i < Publishes; ++i) {
    buffer.clear();
    BookMsg &msg = *buffer;
    msg.seq = i;
    for (uint32_t k = 0; k < Levels; ++k) {
      Level *level = msg.levels().push();
      level->price = int64_t(i + k);
      level->qty = k;
    }
    opaque(&msg);
    publisher.publish(SymbolId(i & 7), msg);
  }
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
  allocated += allocations.load() - before;
  return double(ns.count()) / double(Publishes);
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 15;
  Sink sink;

  Dispatcher same("Same", msgInfo<OrderV2Msg>());
  same.subscribe<OrderV2Msg, NoSymbol, &Sink::onOrder>(sink);
  const Publisher samePublisher = same.publisher<OrderV2Msg, NoSymbol>();
  same.start();

  // The older publishers are bridges (the runtime form): they may publish an older version than their subscribers
  Dispatcher convert("Convert", msgInfo<OrderV2Msg>());
  convert.subscribe<OrderV2Msg, NoSymbol, &Sink::onOrder>(sink);
  const Publisher convertPublisher = convert.publisher(msgInfo<OrderMsg>(), MsgSymbols::none());
  convert.start();

  Dispatcher upgrade("Upgrade", msgInfo<UpOrderV2Msg>());
  upgrade.subscribe<UpOrderV2Msg, NoSymbol, &Sink::onUpOrder>(sink);
  const Publisher upgradePublisher = upgrade.publisher(msgInfo<UpOrderMsg>(), MsgSymbols::none());
  upgrade.start();

  Dispatcher defaults("Defaults", msgInfo<DefOrderV2Msg>());
  defaults.subscribe<DefOrderV2Msg, NoSymbol, &Sink::onDefOrder>(sink);
  const Publisher defaultsPublisher = defaults.publisher(msgInfo<DefOrderMsg>(), MsgSymbols::none());
  defaults.start();

  const uint32_t capacities[] = {Levels};
  Dispatcher book("Book", msgInfo<BookV2Msg>(), capacities);
  book.subscribe<BookMsg, NoSymbol, &Sink::onBook>(sink);
  book.subscribe<BookV2Msg, NoSymbol, &Sink::onBookV2>(sink);
  const Publisher bookPublisher = book.publisher(msgInfo<BookMsg>(), MsgSymbols::none());
  book.start();

  Dispatcher build("Build", msgInfo<BookMsg>(), capacities);
  build.subscribe<BookMsg, NoSymbol, &Sink::onBook>(sink);
  const Publisher buildPublisher = build.publisher<BookMsg, NoSymbol>();
  build.start();

  OrderV2Msg order2{};
  OrderMsg order1{};
  UpOrderMsg upOrder1{};
  DefOrderMsg defOrder1{};
  MsgBuffer<BookMsg> bookBuffer(Levels);
  for (uint32_t k = 0; k < Levels; ++k) {
    bookBuffer->levels().push()->price = k;
  }
  BookMsg &bookMsg = *bookBuffer;
  MsgBuffer<BookMsg> buildBuffer(Levels);

  std::vector<double> sameNs, convertNs, upgradeNs, defaultsNs, bookNs, buildNs;
  uint64_t allocated = 0;
  for (int round = 0; round < rounds; ++round) {
    sameNs.push_back(nsPerPublish(samePublisher, order2, allocated));
    convertNs.push_back(nsPerPublish(convertPublisher, order1, allocated));
    upgradeNs.push_back(nsPerPublish(upgradePublisher, upOrder1, allocated));
    defaultsNs.push_back(nsPerPublish(defaultsPublisher, defOrder1, allocated));
    bookNs.push_back(nsPerPublish(bookPublisher, bookMsg, allocated));
    buildNs.push_back(nsPerBuild(buildPublisher, buildBuffer, allocated));
  }
  std::printf("ns per publish, median of %d rounds of %llu publishes\n", rounds, (unsigned long long)Publishes);
  std::printf("same     %.2f\nconvert  %.2f\nupgrade  %.2f\ndefaults %.2f (flags %u)\nbook     %.2f\nbuild    %.2f\n",
              median(sameNs), median(convertNs), median(upgradeNs), median(defaultsNs), sink.defFlags, median(bookNs),
              median(buildNs));
  std::printf("allocations during the publishes: %llu (checksum %llu)\n", (unsigned long long)allocated,
              (unsigned long long)sink.total);
  return 0;
}
