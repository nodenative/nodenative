// A handler of the Dispatcher is a function pointer and a context (16 bytes), not a std::function. This benchmark
// measures the call both ways, as publish() makes it: a loop over the subscribers of a message name, each called with
// the symbol and the message.
//   member    subscribe<T, &Node::onQuote>(node): the thunk that the Dispatcher generates, or a std::function of the
//             lambda [node](symbol, quote) { node->onQuote(symbol, quote); }
//   captures  a callable with 40 bytes of captures: the Dispatcher keeps a pointer to it (the caller keeps it alive),
//             std::function copies it, on the heap when it doesn't fit its own buffer
// For 1, 4 and 16 subscribers: the nanoseconds of a call, the median of ROUNDS rounds of 10 million calls. Also the
// sizes, and the allocations of making each kind of handler.
//
// usage: handler_benchmark [ROUNDS]   (15 by default). The machine must be idle: check uptime.

#include <native/engine/Dispatcher.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <new>
#include <vector>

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

using native::engine::Dispatcher;
using native::engine::SymbolId;

struct Quote {
  int64_t bid;
  int64_t ask;
  uint64_t size;
};

struct Node {
  uint64_t total = 0;
  void onQuote(SymbolId symbol, const Quote &quote) { total += quote.size + symbol; }
};

/// A callable larger than the buffer of std::function (16 bytes in libstdc++, 24 in libc++)
struct Wide {
  Node *node;
  uint64_t a, b, c, d;
  void operator()(SymbolId symbol, const Quote &quote) const { node->total += quote.size + symbol + a; }
};

// What the Dispatcher keeps and calls (Dispatcher.hpp): a function pointer and a context
struct Subscription {
  Dispatcher::Handler handler;
  void *context;
};
template <typename T, auto Method, typename Obj> Subscription member(Obj &obj) {
  return {[](void *context, SymbolId symbol, const void *msg) {
            (static_cast<Obj *>(context)->*Method)(symbol, *static_cast<const T *>(msg));
          },
          &obj};
}
template <typename T, typename F> Subscription callable(F &f) {
  return {[](void *context, SymbolId symbol, const void *msg) {
            (*static_cast<F *>(context))(symbol, *static_cast<const T *>(msg));
          },
          &f};
}
using Function = std::function<void(SymbolId, const Quote &)>;

/// Keeps the compiler from knowing what p points to
void opaque(void *p) { asm volatile("" : : "r"(p) : "memory"); }

constexpr uint64_t Calls = 10'000'000;

template <typename F> double nsPerCall(F &&publish, size_t subscribers) {
  Quote quote{100, 101, 1};
  const uint64_t publishes = Calls / subscribers;
  const auto start = std::chrono::steady_clock::now();
  for (uint64_t i = 0; i < publishes; ++i) {
    quote.size = i;
    opaque(&quote);
    publish(SymbolId(i & 7), quote);
  }
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
  return double(ns.count()) / double(publishes * subscribers);
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 15;
  std::printf("sizeof: Subscription %zu, std::function %zu, Wide %zu\n", sizeof(Subscription), sizeof(Function),
              sizeof(Wide));
  {
    Node node;
    Wide wide{&node, 1, 2, 3, 4};
    uint64_t before = allocations.load();
    const Subscription a = member<Quote, &Node::onQuote>(node);
    const Subscription b = callable<Quote>(wide);
    const uint64_t pointers = allocations.load() - before;
    before = allocations.load();
    const Function c = [n = &node](SymbolId symbol, const Quote &quote) { n->onQuote(symbol, quote); };
    const uint64_t small = allocations.load() - before;
    before = allocations.load();
    const Function d = wide;
    const uint64_t large = allocations.load() - before;
    opaque((void *)&a);
    opaque((void *)&b);
    opaque((void *)&c);
    opaque((void *)&d);
    std::printf("allocations: Subscription (both) %llu, std::function of a pointer %llu, of Wide %llu\n",
                static_cast<unsigned long long>(pointers), static_cast<unsigned long long>(small),
                static_cast<unsigned long long>(large));
  }
  std::printf("%-12s %8s %16s %16s\n", "handler", "subs", "pointer (ns)", "function (ns)");
  for (const size_t count : {size_t(1), size_t(4), size_t(16)}) {
    std::vector<Node> nodes(count);
    std::vector<Wide> wides;
    for (Node &node : nodes) {
      wides.push_back({&node, 1, 2, 3, 4});
    }
    std::vector<Subscription> members, callables;
    std::vector<Function> memberFunctions, callableFunctions;
    for (size_t i = 0; i < count; ++i) {
      members.push_back(member<Quote, &Node::onQuote>(nodes[i]));
      callables.push_back(callable<Quote>(wides[i]));
      memberFunctions.emplace_back([n = &nodes[i]](SymbolId symbol, const Quote &quote) { n->onQuote(symbol, quote); });
      callableFunctions.emplace_back(wides[i]);
    }
    for (auto *v : {&members, &callables}) {
      opaque(v->data());
    }
    for (auto *v : {&memberFunctions, &callableFunctions}) {
      opaque(v->data());
    }
    const auto viaPointers = [](std::vector<Subscription> &subscriptions) {
      return [&subscriptions](SymbolId symbol, const Quote &quote) {
        for (const Subscription &target : subscriptions) {
          target.handler(target.context, symbol, &quote);
        }
      };
    };
    const auto viaFunctions = [](std::vector<Function> &functions) {
      return [&functions](SymbolId symbol, const Quote &quote) {
        for (const Function &f : functions) {
          f(symbol, quote);
        }
      };
    };
    std::vector<double> pm, fm, pc, fc;
    for (int round = 0; round < rounds; ++round) {
      pm.push_back(nsPerCall(viaPointers(members), count));
      fm.push_back(nsPerCall(viaFunctions(memberFunctions), count));
      pc.push_back(nsPerCall(viaPointers(callables), count));
      fc.push_back(nsPerCall(viaFunctions(callableFunctions), count));
    }
    std::printf("%-12s %8zu %16.2f %16.2f\n", "member", count, median(pm), median(fm));
    std::printf("%-12s %8zu %16.2f %16.2f\n", "captures", count, median(pc), median(fc));
    uint64_t total = 0;
    for (const Node &node : nodes) {
      total += node.total;
    }
    opaque(&total);
  }
  return 0;
}
