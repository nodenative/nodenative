#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/ConflatedDisruptorNode.hpp>
#include <native/engine/DisruptorNode.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/LvcNode.hpp>
#include <native/engine/SharedMemory.hpp>
#include <native/engine/ShmTool.hpp>
#include <native/util/LastValueCache.hpp>
#include <native/util/MappedFile.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace native::engine;
using namespace test_msgs;
using native::util::LastValueCache;
using native::util::MappedFile;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

bool exists(const std::string &path) {
  struct stat status{};
  return ::stat(path.c_str(), &status) == 0;
}

/// A new folder for the test, removed after it
class ShmDir {
public:
  ShmDir() {
    std::string pattern = testing::TempDir();
    if (!pattern.ends_with('/')) {
      pattern += '/';
    }
    pattern += "nnshm-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back(0);
    if (::mkdtemp(buffer.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    _path = buffer.data();
  }
  ~ShmDir() { std::system(("rm -rf '" + _path + "'").c_str()); }
  const std::string &path() const { return _path; }

private:
  std::string _path;
};

// Publishes Orders and BookUS
class ShmFeedNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override {
    _orders = registerMsg<OrderMsg>("Orders");
    _book = registerMsg<BookMsg>("BookUS", {4, 2});
  }
  void order(SymbolId symbol, uint64_t id) {
    OrderMsg msg{};
    msg.orderId = id;
    msg.price = int64_t(id) * 10;
    msg.qty = 3;
    EXPECT_EQ(_orders.publish(symbol, msg), PublishResult::Ok);
  }
  void book(SymbolId symbol) {
    MsgBuffer<BookMsg> book(4, 2);
    book->seq = 9;
    *book->levels().push() = {100, 5, 0};
    EXPECT_EQ(_book.publish(symbol, *book), PublishResult::Ok);
  }

private:
  Publisher _orders, _book;
};

Registry &registry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<OrderMsg>();
    r.addMessage<BookMsg>();
    r.addNode("ShmFeedNode", nodeFactory<ShmFeedNode>());
    return r;
  }();
  return registry;
}

struct ToolRun {
  int code;
  std::string out, err;
};

ToolRun tool(Registry &types, std::vector<std::string> args) {
  std::vector<const char *> argv{"nnshm"};
  for (const std::string &arg : args) {
    argv.push_back(arg.c_str());
  }
  std::ostringstream out, err;
  const int code = runShmTool(int(argv.size()), argv.data(), types, err, out);
  return {code, out.str(), err.str()};
}

} // namespace

TEST(ShmUtil, MappedLastValueCache) {
  ShmDir dir;
  const std::string path = dir.path() + "/cells";
  LastValueCache cache("quotes", 4, 16, 2);
  MappedFile file = MappedFile::create(path, cache.memoryBytes());
  auto publisher = cache.addPublisher("feed");
  cache.start(file.data());
  const uint64_t value[2] = {7, 8};
  publisher.publish(2, value, sizeof(value));

  // Another mapping of the file, read only, as another process has
  MappedFile mapped = MappedFile::open(path);
  EXPECT_FALSE(mapped.writable());
  LastValueCache view("quotes", 4, 16, 2);
  view.attach(mapped.data());
  auto reader = view.addSubscriber("tool");
  uint64_t read[2] = {};
  const auto found = reader.read(2, read, sizeof(read));
  EXPECT_EQ(found.version, 1u);
  EXPECT_EQ(found.size, 16u);
  EXPECT_EQ(read[0], 7u);
  EXPECT_EQ(read[1], 8u);
  EXPECT_EQ(reader.tryRead(1, read, sizeof(read), 10).version, 0u);
  EXPECT_NE(errorOf([&] { cache.attach(mapped.data()); }).find("attaches"), std::string::npos);

  file.close(); // removed, but still mapped by the reader
  EXPECT_FALSE(exists(path));
  EXPECT_EQ(reader.read(2, read, sizeof(read)).version, 1u);
  MappedFile kept = MappedFile::create(path, 64);
  kept.keep();
  kept.close();
  EXPECT_TRUE(exists(path));
}

TEST(Shm, InstanceLock) {
  ShmDir dir;
  {
    SharedMemory shm("one", dir.path());
    EXPECT_EQ(shm.path(), dir.path() + "/nodenative.one");
    const std::string again = errorOf([&] { SharedMemory("one", dir.path()); });
    EXPECT_EQ(again, "shared memory: instance one runs already, in process " + std::to_string(::getpid()) + " (" +
                         shm.path() + ")");
    const std::vector<ShmInstance> instances = listSharedMemory(dir.path());
    ASSERT_EQ(instances.size(), 1u);
    EXPECT_EQ(instances[0].instance, "one");
    EXPECT_TRUE(instances[0].running);
    EXPECT_EQ(instances[0].pid, ::getpid());
    EXPECT_TRUE(instances[0].segments.empty());
  }
  EXPECT_FALSE(exists(dir.path() + "/nodenative.one"));
  EXPECT_TRUE(listSharedMemory(dir.path()).empty());

  // What a process that ended left: its lock is free
  const std::string left = dir.path() + "/nodenative.two";
  ::mkdir(left.c_str(), 0755);
  std::ofstream(left + "/lock") << "123\n";
  std::ofstream(left + "/symbols.main") << "old";
  const std::optional<ShmInstance> ended = findSharedMemory(dir.path(), "two");
  ASSERT_TRUE(ended);
  EXPECT_FALSE(ended->running);
  EXPECT_EQ(ended->pid, 123);
  EXPECT_EQ(ended->segments, std::vector<std::string>{"symbols.main"});
  {
    SharedMemory shm("two", dir.path());
    EXPECT_FALSE(exists(left + "/symbols.main"));
  }

  EXPECT_NE(errorOf([&] { SharedMemory("a/b", dir.path()); }).find("the instance a/b has"), std::string::npos);
  EXPECT_EQ(SharedMemory::fileName({"lvc", "a b", "x/y.z"}), "lvc.a%20b.x%2Fy%2Ez");
}

// A reader that opens a segment while the engine creates it: it finds no file, or the whole header, never zeros
TEST(Shm, SegmentAppearsWhole) {
  ShmDir dir;
  SharedMemory shm("one", dir.path());
  const std::string path = shm.path() + "/lvc.x";
  std::atomic<bool> stop{false};
  std::atomic<int> opened{0};
  std::string error;
  std::thread reader([&] {
    while (!stop.load(std::memory_order_relaxed)) {
      try {
        ShmSegment segment = ShmSegment::open(path);
        opened.fetch_add(1, std::memory_order_relaxed);
      } catch (const std::system_error &) {
        // no file yet, or no more
      } catch (const std::exception &e) {
        error = e.what();
        return;
      }
    }
  });
  for (int i = 0; i < 2000 && opened.load(std::memory_order_relaxed) < 200; ++i) {
    ShmSegment segment = shm.create("lvc.x", ShmKind::Lvc, 1 << 16);
    segment.ready();
    EXPECT_EQ(listSharedMemory(dir.path())[0].segments, std::vector<std::string>{"lvc.x"});
  }
  stop = true;
  reader.join();
  EXPECT_EQ(error, "");
  EXPECT_GT(opened.load(), 0);
  EXPECT_TRUE(listSharedMemory(dir.path())[0].segments.empty());
}

TEST(Shm, EngineAndTool) {
  ShmDir dir;
  const std::string folder = dir.path() + "/nodenative.demo";
  {
    Engine engine(registry());
    engine.setInstance("demo");
    engine.configure(parseYaml(R"(
shm: { dir: )" + dir.path() + R"( }
symbols: [{ type: main, capacity: 8 }]
nodes:
  - { name: feed, type: ShmFeedNode }
  - { name: last, type: LVC, params: { symbols: main, messages: [Orders, "/Book.*/"], shm: true } }
)",
                               "test.yaml"));
    SymbolTable<MainSymbol> symbols = engine.getSymbolTable<MainSymbol>();
    const SymbolId aapl = symbols.getIndex(MainSymbol::of("AAPL"));
    const SymbolId msft = symbols.getIndex(MainSymbol::of("MSFT"));
    engine.start();
    auto &feed = *dynamic_cast<ShmFeedNode *>(engine.findNode("feed"));
    EXPECT_TRUE(dynamic_cast<LvcNode *>(engine.findNode("last"))->shared());
    feed.order(aapl, 7);
    feed.order(aapl, 8);
    feed.order(msft, 9);
    feed.book(msft);
    ASSERT_NE(engine.findSymbolStore(MainSymbol::SYM_ID)->segment(), nullptr);

    const std::string d = dir.path();
    ToolRun run = tool(registry(), {"--dir", d, "ls"});
    EXPECT_EQ(run.code, 0) << run.err;
    EXPECT_EQ(run.out, "demo: running, process " + std::to_string(::getpid()) + ", " + folder +
                           "\n"
                           "  lvc last BookUS: md.Book version 1, 8 cells by main, 1 set\n"
                           "  lvc last Orders: trading.Order version 1, 8 cells by main, 2 set\n"
                           "  symbols main: main version 1, 2 of 8\n");

    run = tool(registry(), {"symbols", "demo", "main", "--dir", d});
    EXPECT_EQ(run.out, "0 AAPL\n1 MSFT\n");
    run = tool(registry(), {"symbols", "demo", "main", "--dir", d, "--json"});
    EXPECT_EQ(run.out, "{\"name\":\"AAPL\"}\n{\"name\":\"MSFT\"}\n");

    run = tool(registry(), {"--dir", d, "lvc", "demo", "last"});
    EXPECT_EQ(run.code, 0) << run.err;
    EXPECT_EQ(run.out, "BookUS MSFT v1: md.Book{instrumentId: 0, seq: 9, levels: [{price: 100, qty: 5}], trades: []}\n"
                       "Orders AAPL v2: trading.Order{orderId: 8, price: 80, qty: 3}\n"
                       "Orders MSFT v1: trading.Order{orderId: 9, price: 90, qty: 3}\n");
    run = tool(registry(), {"--dir", d, "lvc", "demo", "last", "Orders", "--symbol", "AAPL", "--json"});
    EXPECT_EQ(run.out, R"({"message":"Orders","symbol":"AAPL","version":2,"value":{"orderId":8,"price":80,"qty":3}})"
                       "\n");
    run = tool(registry(), {"--dir", d, "lvc", "demo", "last", "Orders", "--symbol", "#1"});
    EXPECT_EQ(run.out, "Orders MSFT v1: trading.Order{orderId: 9, price: 90, qty: 3}\n");

    // Errors
    run = tool(registry(), {"--dir", d, "lvc", "demo", "last", "--symbol", "IBM"});
    EXPECT_EQ(run.code, 1);
    EXPECT_EQ(run.err, "nnshm: lvc last: no symbol IBM in the table main\n");
    run = tool(registry(), {"--dir", d, "lvc", "demo", "other"});
    EXPECT_EQ(run.err, "nnshm: instance demo has no LVC node other in shared memory\n");
    run = tool(registry(), {"--dir", d, "lvc", "nobody", "last"});
    EXPECT_EQ(run.err, "nnshm: no shared memory of instance nobody in " + d + "\n");
    run = tool(registry(), {"--dir", d, "watch"});
    EXPECT_EQ(run.code, 2);
    EXPECT_EQ(run.err.rfind("nnshm: unknown command watch\nusage: nnshm [--dir DIR] COMMAND\n", 0), 0u) << run.err;

    // A tool without the types of the application
    Registry other;
    other.addMessage<OrderMsg>();
    run = tool(other, {"--dir", d, "lvc", "demo", "last", "BookUS"});
    EXPECT_EQ(run.code, 1);
    EXPECT_NE(run.err.find("message type md.Book version 1 is not registered in this tool"), std::string::npos)
        << run.err;
    run = tool(other, {"--dir", d, "ls"});
    EXPECT_NE(run.out.find("  lvc.last.BookUS: " + folder + "/lvc.last.BookUS: message type md.Book version 1 is not"),
              std::string::npos)
        << run.out;

    // A second engine of the same instance
    Engine second(registry());
    second.setInstance("demo");
    EXPECT_NE(errorOf([&] { second.shareMemory(d); }).find("instance demo runs already"), std::string::npos);
    engine.stop();
  }
  EXPECT_FALSE(exists(folder));
}

TEST(Shm, DisruptorAndTail) {
  ShmDir dir;
  const std::string d = dir.path();
  Engine engine(registry());
  engine.setInstance("rings");
  engine.configure(parseYaml(R"(
shm: { dir: )" + d + R"( }
symbols: [{ type: main, capacity: 8 }]
nodes:
  - { name: feed, type: ShmFeedNode }
  - { name: bus, type: Disruptor, params: { capacity: 8, messages: [Orders, "/Book.*/"], shm: true } }
)",
                             "test.yaml"));
  SymbolTable<MainSymbol> symbols = engine.getSymbolTable<MainSymbol>();
  const SymbolId aapl = symbols.getIndex(MainSymbol::of("AAPL"));
  const SymbolId msft = symbols.getIndex(MainSymbol::of("MSFT"));
  engine.start(); // no subscriber: other processes read it
  auto &bus = *dynamic_cast<DisruptorNode *>(engine.findNode("bus"));
  EXPECT_TRUE(bus.shared());
  EXPECT_TRUE(bus.ring().shared());
  auto &feed = *dynamic_cast<ShmFeedNode *>(engine.findNode("feed"));
  feed.order(aapl, 7);
  feed.book(msft);
  feed.order(msft, 9);

  ToolRun run = tool(registry(), {"--dir", d, "ls", "rings"});
  EXPECT_NE(run.out.find("  disruptor bus: 8 slots of "), std::string::npos) << run.out;
  EXPECT_NE(run.out.find(" bytes, messages Orders, BookUS, 3 published\n"), std::string::npos) << run.out;

  run = tool(registry(), {"--dir", d, "tail", "rings", "bus"});
  EXPECT_EQ(run.code, 0) << run.err;
  EXPECT_EQ(run.out, "#0 Orders AAPL: trading.Order{orderId: 7, price: 70, qty: 3}\n"
                     "#1 BookUS MSFT: md.Book{instrumentId: 0, seq: 9, levels: [{price: 100, qty: 5}], trades: []}\n"
                     "#2 Orders MSFT: trading.Order{orderId: 9, price: 90, qty: 3}\n");
  run = tool(registry(), {"--dir", d, "tail", "rings", "bus", "--messages", "Orders", "--json", "--count", "1"});
  EXPECT_EQ(run.out, R"({"seq":0,"message":"Orders","symbol":"AAPL","value":{"orderId":7,"price":70,"qty":3}})"
                     "\n");
  run = tool(registry(), {"--dir", d, "tail", "rings", "bus", "-f", "--count", "2", "--messages", "BookUS,Orders"});
  EXPECT_EQ(run.out.substr(0, 3), "#0 ");
  EXPECT_EQ(std::count(run.out.begin(), run.out.end(), '\n'), 2);
  run = tool(registry(), {"--dir", d, "tail", "rings", "bus", "--from", "latest"});
  EXPECT_EQ(run.out, "");

  // The ring has 8 slots: the oldest of 13 messages are gone
  for (uint64_t i = 10; i < 20; ++i) {
    feed.order(aapl, i);
  }
  run = tool(registry(), {"--dir", d, "tail", "rings", "bus", "--messages", "Orders"});
  EXPECT_EQ(run.out.substr(0, 3), "#5 ");
  EXPECT_EQ(std::count(run.out.begin(), run.out.end(), '\n'), 8);

  // Errors
  run = tool(registry(), {"--dir", d, "tail", "rings", "bus", "--messages", "Trades"});
  EXPECT_EQ(run.err, "nnshm: disruptor bus doesn't carry Trades\n");
  run = tool(registry(), {"--dir", d, "tail", "rings", "feed"});
  EXPECT_EQ(run.err, "nnshm: instance rings has no Disruptor node feed in shared memory\n");
  run = tool(registry(), {"--dir", d, "tail", "rings", "bus", "--from", "now"});
  EXPECT_EQ(run.code, 2);
  Registry other;
  other.addMessage<OrderMsg>();
  run = tool(other, {"--dir", d, "tail", "rings", "bus", "--messages", "Orders", "--count", "1"});
  EXPECT_EQ(run.code, 0) << "a tool that knows the messages it prints: " << run.err;
  run = tool(other, {"--dir", d, "tail", "rings", "bus"});
  EXPECT_NE(run.err.find("message type md.Book version 1 is not registered in this tool"), std::string::npos)
      << run.err;
  engine.stop();
}

TEST(Shm, ConfigErrors) {
  ShmDir dir;
  Engine engine(registry());
  EXPECT_EQ(errorOf([&] { engine.configure(parseYaml("shm: true\n", "test.yaml")); }),
            "test.yaml:1:6: shared memory needs the name of the instance (-i NAME)");
  const std::string key = errorOf([&] { engine.configure(parseYaml("shm: { size: 1 }\n", "test.yaml")); });
  EXPECT_NE(key.find("unknown key size"), std::string::npos) << key;
  const std::string lvc = errorOf([&] {
    engine.configure(parseYaml(R"(
symbols: [{ type: main, capacity: 8 }]
nodes:
  - { name: last, type: LVC, params: { symbols: main, messages: [Orders], shm: true } }
)",
                               "test.yaml"));
  });
  EXPECT_NE(lvc.find("lvc last is in shared memory: the config needs shm: true"), std::string::npos) << lvc;
  const std::string ring = errorOf([&] {
    Engine other(registry());
    other.configure(parseYaml("nodes: [{ name: bus, type: Disruptor, params: { capacity: 8, messages: [Orders], "
                              "shm: true } }]\n",
                              "test.yaml"));
  });
  EXPECT_NE(ring.find("disruptor bus is in shared memory: the config needs shm: true"), std::string::npos) << ring;
  const std::string conflated = errorOf([&] {
    Engine other(registry());
    other.configure(parseYaml(R"(
symbols: [{ type: main, capacity: 8 }]
nodes: [{ name: prices, type: ConflatedDisruptor, params: { symbols: main, messages: [Orders], shm: true } }]
)",
                              "test.yaml"));
  });
  EXPECT_NE(conflated.find("conflated disruptor prices is in shared memory: the config needs shm: true"),
            std::string::npos)
      << conflated;
}

TEST(Shm, ConflatedDisruptor) {
  ShmDir dir;
  const std::string d = dir.path();
  Engine engine(registry());
  engine.setInstance("cells");
  engine.configure(parseYaml(R"(
shm: { dir: )" + d + R"( }
symbols: [{ type: main, capacity: 8 }]
nodes:
  - { name: feed, type: ShmFeedNode }
  - { name: prices, type: ConflatedDisruptor, params: { symbols: main, messages: [Orders, "/Book.*/"], shm: true } }
)",
                             "test.yaml"));
  SymbolTable<MainSymbol> symbols = engine.getSymbolTable<MainSymbol>();
  const SymbolId aapl = symbols.getIndex(MainSymbol::of("AAPL"));
  const SymbolId msft = symbols.getIndex(MainSymbol::of("MSFT"));
  engine.start(); // no subscriber: other processes read it
  auto &prices = *dynamic_cast<ConflatedDisruptorNode *>(engine.findNode("prices"));
  EXPECT_TRUE(prices.shared());
  EXPECT_NE(prices.describe().find(", in shared memory"), std::string::npos) << prices.describe();
  auto &feed = *dynamic_cast<ShmFeedNode *>(engine.findNode("feed"));
  feed.order(aapl, 7);
  feed.book(msft);
  feed.order(msft, 9);
  feed.order(aapl, 8); // replaces 7

  ToolRun run = tool(registry(), {"--dir", d, "ls", "cells"});
  EXPECT_NE(run.out.find("  conflated disruptor prices: messages Orders, BookUS, 9 cells each by main, 4 published\n"),
            std::string::npos)
      << run.out;
  // A snapshot: the latest message of each cell, by name and symbol
  run = tool(registry(), {"--dir", d, "tail", "cells", "prices"});
  EXPECT_EQ(run.code, 0) << run.err;
  EXPECT_EQ(run.out, "Orders AAPL: trading.Order{orderId: 8, price: 80, qty: 3}\n"
                     "Orders MSFT: trading.Order{orderId: 9, price: 90, qty: 3}\n"
                     "BookUS MSFT: md.Book{instrumentId: 0, seq: 9, levels: [{price: 100, qty: 5}], trades: []}\n");
  run = tool(registry(), {"--dir", d, "tail", "cells", "prices", "--messages", "BookUS", "--json"});
  EXPECT_EQ(
      run.out,
      R"({"message":"BookUS","symbol":"MSFT","value":{"instrumentId":0,"seq":9,"levels":[{"price":100,"qty":5}],"trades":[]}})"
      "\n");
  run = tool(registry(), {"--dir", d, "tail", "cells", "prices", "--from", "latest"});
  EXPECT_EQ(run.out, "");

  // A reader of the segment, as another process has
  const ShmSegment segment = ShmSegment::open(d + "/nodenative.cells/disruptor.prices");
  ConflatedReader reader(segment, ConflatedReader::From::Latest);
  EXPECT_EQ(reader.names(), 2u);
  std::vector<std::pair<uint32_t, uint64_t>> read; // name, order id
  const auto collect = [&](const native::util::Frame &frame) {
    OrderMsg order{};
    if (frame.type == 0) {
      std::memcpy(&order, static_cast<const std::byte *>(frame.data) + sizeof(SymbolId), sizeof(order));
    }
    read.emplace_back(frame.type, order.orderId);
  };
  EXPECT_EQ(reader.poll(collect), 0u);
  feed.order(aapl, 10);
  feed.order(aapl, 11);
  feed.book(msft);
  EXPECT_EQ(reader.poll(collect), 3u) << "three keys";
  EXPECT_EQ(read, (std::vector<std::pair<uint32_t, uint64_t>>{{0, 11}, {1, 0}})) << "11 replaced 10";
  // The ring of keys has 64 slots: lapped, the reader reads every cell again
  read.clear();
  for (uint64_t i = 100; i < 300; ++i) {
    feed.order(i % 2 == 0 ? aapl : msft, i);
  }
  while (reader.poll(collect) != 0) {
  }
  EXPECT_EQ(reader.scans(), 1u);
  ASSERT_GE(read.size(), 2u);
  EXPECT_EQ(read.size(), 2u) << "the keys still in the ring are of versions already read";
  std::ranges::sort(read);
  EXPECT_EQ(read, (std::vector<std::pair<uint32_t, uint64_t>>{{0, 298}, {0, 299}}));
  engine.stop();
}
