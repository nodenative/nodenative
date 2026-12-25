#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/Msg.hpp>
#include <native/engine/MsgPrinterNode.hpp>
#include <native/engine/Registry.hpp>
#include <native/engine/Symbol.hpp>

#include <cstddef>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>

using namespace native::engine;

namespace {

struct RefStockSym {
  NN_SYM("ref.Stock", 1)
  MainSymbol h;
  uint32_t currency;
  uint32_t lotSize;
  NN_FIELDS(RefStockSym, h, currency, lotSize)
};

/// A second table of the same base, whose symbols name a stock
struct RefOptionSym {
  NN_SYM("ref.Option", 1)
  MainSymbol h;
  RefStockSym::Ref underlying;
  int64_t strike;
  NN_FIELDS(RefOptionSym, h, underlying, strike)
};

/// A symbol that names its own table: SymbolRef<T>, as T::Ref comes after its fields
struct RefNodeSym {
  NN_SYM("ref.Node", 1)
  MainSymbol h;
  SymbolRef<RefNodeSym> next;
  NN_FIELDS(RefNodeSym, h, next)
};

struct FillMsg {
  NN_MSG("ref.Fill", 1)
  uint64_t qty;
  RefStockSym::Ref stock;
  RefOptionSym::Ref option;
  RefStockSym::Ref legs[2];
  NN_FIELDS(FillMsg, qty, stock, option, legs)
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<RefStockSym>();
    r.addSymbol<RefOptionSym>();
    r.addMessage<FillMsg>();
    return r;
  }();
  return registry;
}

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

RefStockSym stock(const char *name) {
  RefStockSym symbol{};
  symbol.h = MainSymbol::of(name);
  symbol.currency = 840;
  symbol.lotSize = 100;
  return symbol;
}

/// An engine with stocks AAPL and MSFT, and the option "AAPL C150" on AAPL
struct Tables {
  Engine engine{registry()};
  SymbolTable<RefStockSym> stocks;
  SymbolTable<RefOptionSym> options;
  SymbolId aapl, msft, call;

  Tables()
      : stocks((engine.addSymbolTable("ref.Stock", 8), engine.getSymbolTable<RefStockSym>())),
        options((engine.addSymbolTable("ref.Option", 8), engine.getSymbolTable<RefOptionSym>())) {
    aapl = stocks.getIndex(stock("AAPL"));
    msft = stocks.getIndex(stock("MSFT"));
    RefOptionSym option{};
    option.h = MainSymbol::of("AAPL C150");
    option.underlying = aapl;
    option.strike = 150;
    call = options.getIndex(option);
  }
};

} // namespace

TEST(SymbolRef, Value) {
  using Ref = RefStockSym::Ref;
  static_assert(std::is_same_v<Ref, SymbolRef<RefStockSym>>, "NN_FIELDS declares it");
  static_assert(sizeof(Ref) == 8 && std::is_trivially_copyable_v<Ref> && std::is_standard_layout_v<Ref>);
  static_assert(Ref().value == UndefinedSymbol, "UndefinedSymbol by default");
  static_assert(Ref(0).value == 0 && Ref(0) != Ref() && Ref(0) < Ref(1) && Ref(1) == Ref(1), "the ID, compared");
  static_assert(std::is_constructible_v<Ref, SymbolId> && !std::is_convertible_v<SymbolId, Ref>, "made explicitly");
  static_assert(!std::is_convertible_v<Ref, SymbolId> && !std::is_constructible_v<bool, Ref>, "read in value");
  static_assert(std::is_assignable_v<Ref &, SymbolId> && !std::is_assignable_v<Ref &, int> &&
                    !std::is_assignable_v<Ref &, bool> && !std::is_assignable_v<Ref &, RefOptionSym::Ref>,
                "assigned a SymbolId only");
  static_assert(!std::is_convertible_v<RefOptionSym::Ref, Ref> && !std::is_constructible_v<Ref, RefOptionSym::Ref>,
                "of another type");
  FillMsg fill;
  EXPECT_EQ(fill.stock, Ref());
  EXPECT_EQ(fill.legs[1], Ref()) << "in an array too";
  fill.stock = SymbolId(2);
  EXPECT_EQ(fill.stock.value, 2u);
  fill.stock = {};
  EXPECT_EQ(fill.stock, Ref()) << "the default, not the ID 0";

  // From bytes it is their value, as the other fields: an older version without the field leaves 0
  fill = {};
  fill.qty = 3;
  FillMsg converted;
  convertRecord(uint32_t(offsetof(FillMsg, stock)), msgInfo<FillMsg>(), &fill, &converted);
  EXPECT_EQ(converted.qty, 3u);
  EXPECT_EQ(converted.stock, Ref(0));
  EXPECT_EQ(SymInfo<RefNodeSym>.fields().fields[1].symbol().type, "ref.Node") << "its own table";

  const Field &field = msgInfo<FillMsg>().fields().fields[1];
  EXPECT_EQ(field.name, "stock");
  EXPECT_EQ(field.type, FieldType::SymbolRef);
  EXPECT_EQ(field.size, 8u);
  EXPECT_EQ(&field.symbol(), &SymInfo<RefStockSym>);
  EXPECT_EQ(SymInfo<RefOptionSym>.fields().fields[1].type, FieldType::SymbolRef) << "a symbol names another";
}

// Without tables a SymbolRef is its ID, with the engine's the text of its symbol: both read back
TEST(SymbolRef, Text) {
  Tables t;
  const RecordInfo &info = msgInfo<FillMsg>();
  const SymbolTables *tables = &t.engine.symbolTables();
  FillMsg fill{};
  fill.qty = 3;
  fill.stock = t.msft;
  fill.option = t.call;
  fill.legs[0] = t.aapl;

  EXPECT_EQ(FillMsg::ToJson(fill), R"({"qty":3,"stock":1,"option":0,"legs":[0,null]})");
  EXPECT_EQ(FillMsg::PrettyPrint(fill), "ref.Fill{qty: 3, stock: 1, option: 0, legs: [0, undefined]}");
  EXPECT_EQ(FillMsg::ToCsv(fill), "3,1,0,0,");
  FillMsg back{};
  FillMsg::FromJson(FillMsg::ToJson(fill), back);
  EXPECT_EQ(std::memcmp(&back, &fill, sizeof(fill)), 0);

  EXPECT_EQ(toJson(info, &fill, tables), R"({"qty":3,"stock":"MSFT","option":"AAPL C150","legs":["AAPL",null]})");
  EXPECT_EQ(prettyPrint(info, &fill, tables),
            R"(ref.Fill{qty: 3, stock: "MSFT", option: "AAPL C150", legs: ["AAPL", undefined]})");
  EXPECT_EQ(toCsv(info, &fill, tables), "3,MSFT,AAPL C150,AAPL,");
  back = {};
  fromJson(info, toJson(info, &fill, tables), &back, tables);
  EXPECT_EQ(std::memcmp(&back, &fill, sizeof(fill)), 0);
  back = {};
  fromCsv(info, toCsv(info, &fill, tables), &back, tables);
  EXPECT_EQ(std::memcmp(&back, &fill, sizeof(fill)), 0);
  back = {};
  fromJson(info, R"({"stock":0,"option":null,"legs":[1]})", &back, tables);
  EXPECT_EQ(back.stock.value, t.aapl) << "an ID";
  EXPECT_EQ(back.option, RefOptionSym::Ref()) << "null";
  EXPECT_EQ(back.legs[0].value, t.msft);
  EXPECT_EQ(back.legs[1].value, 0u) << "missing: 0, as the other fields";

  // A symbol that names another
  EXPECT_EQ(toJson(SymInfo<RefOptionSym>, &t.options.at(t.call), tables),
            R"({"h":{"name":"AAPL C150"},"underlying":"AAPL","strike":150})");
  // An ID beyond its table: the ID
  fill.stock = RefStockSym::Ref(7);
  EXPECT_EQ(toCsv(info, &fill, tables), "3,7,AAPL C150,AAPL,");
}

TEST(SymbolRef, TextErrors) {
  Tables t;
  const RecordInfo &info = msgInfo<FillMsg>();
  const SymbolTables *tables = &t.engine.symbolTables();
  FillMsg fill{};
  const auto json = [&](const char *text, const SymbolTables *with) {
    return errorOf([&] { fromJson(info, text, &fill, with); });
  };
  EXPECT_EQ(json(R"({"stock":"AAPL"})", nullptr),
            "stock: AAPL is not the ID of a symbol ref.Stock, and there is no table for its text");
  EXPECT_EQ(json(R"({"stock":"IBM"})", tables), "stock: no symbol IBM in the table ref.Stock");
  EXPECT_EQ(json(R"({"stock":2})", tables), "stock: no symbol 2 in the table ref.Stock") << "AAPL and MSFT only";
  EXPECT_EQ(json(R"({"stock":true})", tables), "stock: a boolean is not a symbol: its text, its ID or null");
  EXPECT_EQ(json(R"({"stock":""})", tables), "stock: the text \"\" is not a symbol: its text, its ID or null");
  EXPECT_EQ(json(R"({"stock":-1})", tables), "stock: -1 is not a symbol: its text, its ID or null");
  EXPECT_EQ(json(R"({"legs":["AAPL","IBM"]})", tables), "legs[1]: no symbol IBM in the table ref.Stock");
  EXPECT_EQ(errorOf([&] { fromCsv(info, "1,IBM,,,", &fill, tables); }), "stock: no symbol IBM in the table ref.Stock");
  EXPECT_EQ(errorOf([&] { fromCsv(info, "1,18446744073709551615,,,", &fill, tables); }),
            "stock: no symbol 18446744073709551615 in the table ref.Stock");
  fromCsv(info, "1,18446744073709551615,,,", &fill, nullptr);
  EXPECT_EQ(fill.stock, RefStockSym::Ref()) << "UndefinedSymbol as a number, without tables";
  EXPECT_EQ(fill.option, RefOptionSym::Ref()) << "an empty cell";

  const Field &field = info.fields().fields[1];
  uint64_t value = 0;
  EXPECT_EQ(errorOf([&] { detail::setFieldInt(field, &value, -1, "p"); }), "p: -1 is not the ID of a symbol");
  EXPECT_EQ(errorOf([&] { detail::setFieldBool(field, &value, true, "p"); }), "p: true is not the ID of a symbol");
  EXPECT_EQ(errorOf([&] { detail::setFieldFloat(field, &value, 1.5, "p"); }), "p: 1.5 is not an integer");
  EXPECT_EQ(errorOf([&] { detail::setFieldNanos(field, &value, 0, false, "p"); }), "p: 0s is not the ID of a symbol");
  detail::setFieldFloat(field, &value, 2.0, "p");
  EXPECT_EQ(value, 2u);
  detail::setFieldUInt(field, &value, UndefinedSymbol, "p");
  EXPECT_EQ(value, UndefinedSymbol);
  detail::setFieldUInt(field, &value, 0, "p");
  EXPECT_EQ(value, 0u);
  detail::setFieldText(field, &value, "MSFT", "p", tables);
  EXPECT_EQ(value, t.msft);
  detail::setFieldText(field, &value, "", "p", tables);
  EXPECT_EQ(value, UndefinedSymbol);
}

// The table of a type, or the only one of a type derived from it
TEST(SymbolRef, EngineTables) {
  Tables t;
  const SymbolTables &tables = t.engine.symbolTables();
  EXPECT_EQ(tables.find(SymInfo<RefStockSym>), &t.stocks.store());
  EXPECT_EQ(tables.find(SymInfo<RefOptionSym>), &t.options.store());
  EXPECT_EQ(tables.find(SymInfo<MainSymbol>), nullptr) << "both derive from main";

  Engine one(registry());
  one.addSymbolTable("ref.Stock", 4);
  const SymbolId ibm = one.getSymbolTable<RefStockSym>().getIndex(stock("IBM"));
  EXPECT_EQ(one.symbolTables().find(SymInfo<MainSymbol>), &one.getSymbolTable<RefStockSym>().store());
  EXPECT_EQ(one.symbolTables().find(SymInfo<RefOptionSym>), nullptr);
  struct Named {
    MainSymbol::Ref name;
    RefOptionSym::Ref option;
    NN_FIELDS(Named, name, option)
  };
  const Named named{MainSymbol::Ref(ibm), RefOptionSym::Ref(1)};
  EXPECT_EQ(toJson(RecordInfoOf<Named>::get(), &named, &one.symbolTables()), R"({"name":"IBM","option":1})")
      << "a level of a table; a type without a table: its ID";
}

// A table of reference data names the symbols of another by their text, in the order of the config
TEST(SymbolRef, SymbolsOfTables) {
  const std::string tables = R"(
tables:
  - name: stocks
    rows:
      - { name: AAPL, currency: 840, lotSize: 100 }
      - { name: MSFT, currency: 840, lotSize: 100 }
  - name: options
    rows:
      - { name: MSFT P300, underlying: MSFT, strike: 300 }
      - { name: AAPL C150, underlying: AAPL, strike: 150 }
      - { name: SPX C5000, strike: 5000 }
)";
  Engine engine(registry());
  engine.configure(parseYaml(tables + R"(symbols:
  - { type: ref.Stock, capacity: 8, table: stocks }
  - { type: ref.Option, capacity: 8, table: options }
)",
                             "test.yaml"));
  SymbolTable<RefOptionSym> options = engine.getSymbolTable<RefOptionSym>();
  SymbolTable<RefStockSym> stocks = engine.getSymbolTable<RefStockSym>();
  ASSERT_EQ(options.size(), 3u);
  EXPECT_EQ(options.at(0).underlying.value, stocks.find(stock("MSFT")));
  EXPECT_EQ(options.at(1).underlying.value, stocks.find(stock("AAPL")));
  EXPECT_EQ(options.at(2).underlying, RefStockSym::Ref()) << "a null cell";
  EXPECT_EQ(options.at(2).strike, 5000);

  Engine reversed(registry());
  const std::string error = errorOf([&] {
    reversed.configure(parseYaml(tables + R"(symbols:
  - { type: ref.Option, capacity: 8, table: options }
  - { type: ref.Stock, capacity: 8, table: stocks }
)",
                                 "test.yaml"));
  });
  EXPECT_NE(error.find("table options, row 1, column underlying: MSFT is not the ID of a symbol ref.Stock, and there "
                       "is no table for its text"),
            std::string::npos)
      << error;
}

TEST(SymbolRef, Printer) {
  Tables t;
  t.engine.addMessage<FillMsg>("Fills");
  ConfigValue params = ConfigValue::map();
  params.set("messages", ConfigValue::list()).push("Fills");
  params.set("symbols", "ref.Stock");
  ConfigValue entry = ConfigValue::map();
  entry.set("type", "MsgPrinter");
  entry.set("name", "printer");
  entry.set("params", std::move(params));
  t.engine.addNode(entry);
  auto &print = *dynamic_cast<MsgPrinterNode *>(t.engine.findNode("printer"));
  FillMsg fill{};
  fill.qty = 3;
  fill.stock = t.aapl;
  EXPECT_EQ(print.format(*t.engine.findDispatcher("Fills"), t.msft, &fill),
            R"(Fills MSFT: ref.Fill{qty: 3, stock: "AAPL", option: undefined, legs: [undefined, undefined]})");
}
