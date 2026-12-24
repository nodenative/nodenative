// Symbol tables: what a lookup costs. A table of N symbols (1000, or 100000: more than the caches closest to the core),
// looked up in a shuffled order:
//   main getIndex   getIndex() of a known symbol, a table of MainSymbol
//   main find       find() of a known symbol
//   main missing    find() of a symbol that is not there
//   main add        getIndex() of new symbols, into an empty table
//   option name     getIndex() of a known symbol through the MainSymbol view of a table of a derived type (3 levels)
//   option full     getIndex() of a known symbol through the table's own type, with all its fields
//   option fill     getIndex() through the table's own type of symbols that the MainSymbol view added: the first time
//                   it fills the fields of the derived levels (since they are filled once), the table is new each round
// The cases run in turns, ROUNDS times: the raw rounds are printed first, then the median, min and max of each case.
//
// usage: symbol_benchmark [ROUNDS] [FILTER]   (5; FILTER: the cases whose name has it, e.g. main)
// The machine must be idle: check uptime before and after.

#include <native/engine/Symbol.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using namespace native::engine;

namespace {

int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct BenchStock {
  NN_SYM("bench.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
};

struct BenchOption {
  NN_SYM("bench.Option", 1)
  BenchStock h;
  int64_t strike;
};

enum class Kind { MainGetIndex, MainFind, MainMissing, MainAdd, OptionName, OptionFull, OptionFill };

struct Case {
  Kind kind;
  uint64_t symbols;
};

std::string nameOf(const Case &test) {
  static const char *names[] = {"main getIndex", "main find",   "main missing", "main add",
                                "option name",   "option full", "option fill"};
  return names[int(test.kind)];
}

uint64_t sink = 0; // what the lookups gave, so that none is optimized away

/// Lookups of all the keys, in their order, `passes` times: ns per lookup
template <typename Lookup> double timed(uint64_t count, uint32_t passes, Lookup &&lookup) {
  uint64_t kept = 0;
  const int64_t start = now();
  for (uint32_t pass = 0; pass < passes; ++pass) {
    for (uint64_t i = 0; i < count; ++i) {
      kept ^= lookup(i);
    }
  }
  const int64_t end = now();
  sink ^= kept;
  return double(end - start) / double(count * passes);
}

struct Keys {
  std::vector<MainSymbol> names, missing;
  std::vector<BenchOption> options;
};

Keys makeKeys(uint64_t count) {
  Keys keys;
  std::vector<uint64_t> order(count);
  for (uint64_t i = 0; i < count; ++i) {
    order[i] = i;
  }
  std::shuffle(order.begin(), order.end(), std::mt19937_64(42));
  for (uint64_t i : order) {
    keys.names.push_back(MainSymbol::of("SYMBOL." + std::to_string(i)));
    keys.missing.push_back(MainSymbol::of("MISSING." + std::to_string(i)));
    BenchOption option{};
    option.h.h = keys.names.back();
    option.h.currency = uint32_t(i % 7);
    option.h.lotSize = 100;
    option.strike = int64_t(i);
    keys.options.push_back(option);
  }
  return keys;
}

double run(const Case &test, const Keys &keys) {
  const uint64_t count = test.symbols;
  // About 2 million lookups per case
  const uint32_t passes = uint32_t(std::max<uint64_t>(1, 2000000 / count));
  if (test.kind == Kind::MainAdd || test.kind == Kind::OptionFill) {
    // A new table each pass: the time of the adds (or the fills) only
    double total = 0;
    for (uint32_t pass = 0; pass < passes; ++pass) {
      SymbolStore store(test.kind == Kind::MainAdd ? symInfo<MainSymbol>() : symInfo<BenchOption>(), count, nullptr);
      SymbolTable<MainSymbol> names(store);
      if (test.kind == Kind::MainAdd) {
        total += timed(count, 1, [&](uint64_t i) { return names.getIndex(keys.names[i]); });
      } else {
        for (uint64_t i = 0; i < count; ++i) {
          names.getIndex(keys.names[i]);
        }
        SymbolTable<BenchOption> options(store);
        total += timed(count, 1, [&](uint64_t i) { return options.getIndex(keys.options[i]); });
      }
    }
    return total / passes;
  }
  const bool option = test.kind == Kind::OptionName || test.kind == Kind::OptionFull;
  SymbolStore store(option ? symInfo<BenchOption>() : symInfo<MainSymbol>(), count, nullptr);
  SymbolTable<MainSymbol> names(store);
  if (option) {
    SymbolTable<BenchOption> options(store);
    for (uint64_t i = 0; i < count; ++i) {
      options.getIndex(keys.options[i]);
    }
    if (test.kind == Kind::OptionFull) {
      return timed(count, passes, [&](uint64_t i) { return options.getIndex(keys.options[i]); });
    }
    return timed(count, passes, [&](uint64_t i) { return names.getIndex(keys.names[i]); });
  }
  for (uint64_t i = 0; i < count; ++i) {
    names.getIndex(keys.names[i]);
  }
  switch (test.kind) {
  case Kind::MainFind:
    return timed(count, passes, [&](uint64_t i) { return names.find(keys.names[i]); });
  case Kind::MainMissing:
    return timed(count, passes, [&](uint64_t i) { return names.find(keys.missing[i]); });
  default:
    return timed(count, passes, [&](uint64_t i) { return names.getIndex(keys.names[i]); });
  }
}

double median(std::vector<double> values) {
  std::sort(values.begin(), values.end());
  return values[values.size() / 2];
}

} // namespace

int main(int argc, char **argv) {
  const int rounds = argc > 1 ? std::atoi(argv[1]) : 5;
  const std::string filter = argc > 2 ? argv[2] : "";
  std::vector<Case> cases;
  for (const uint64_t symbols : {1000u, 100000u}) {
    for (const Kind kind : {Kind::MainGetIndex, Kind::MainFind, Kind::MainMissing, Kind::MainAdd, Kind::OptionName,
                            Kind::OptionFull, Kind::OptionFill}) {
      const Case test{kind, symbols};
      if (nameOf(test).find(filter) != std::string::npos) {
        cases.push_back(test);
      }
    }
  }
  const Keys keys = makeKeys(100000);
  Keys small = makeKeys(1000);
  std::vector<std::vector<double>> results(cases.size());
  std::printf("round\tsymbols\tcase\tns/lookup\n");
  for (int round = 1; round <= rounds; ++round) {
    for (size_t i = 0; i < cases.size(); ++i) {
      const double ns = run(cases[i], cases[i].symbols == 1000 ? small : keys);
      results[i].push_back(ns);
      std::printf("%d\t%llu\t%s\t%.2f\n", round, (unsigned long long)cases[i].symbols, nameOf(cases[i]).c_str(), ns);
    }
  }
  std::printf("\nmedian of %d rounds (min-max), ns per lookup\n%7s %-15s %s\n", rounds, "symbols", "case", "ns");
  for (size_t i = 0; i < cases.size(); ++i) {
    const auto [min, max] = std::minmax_element(results[i].begin(), results[i].end());
    std::printf("%7llu %-15s %.2f (%.2f-%.2f)\n", (unsigned long long)cases[i].symbols, nameOf(cases[i]).c_str(),
                median(results[i]), *min, *max);
  }
  return sink == 42 ? 1 : 0; // never: keeps the lookups
}
