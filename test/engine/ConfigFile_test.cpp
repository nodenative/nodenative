#include "../TestPlatform.hpp"
#include "test_msgs.hpp"

#include <gtest/gtest.h>
#include <native/crypto/PBKDF2.hpp>
#include <native/crypto/utils.hpp>
#include <native/engine/Main.hpp>
#include <native/engine/Node.hpp>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

#ifndef _WIN32
#include <csignal>
#include <pthread.h>
#endif

using namespace native::engine;
using namespace test_msgs;

namespace {

template <typename F> std::string errorOf(F &&f) {
  try {
    f();
  } catch (const std::exception &e) {
    return e.what();
  }
  return "no error";
}

/// A file in the temporary directory, removed at the end
struct TempFile {
  std::filesystem::path path;
  TempFile(const std::string &name, const std::string &text)
      : path(std::filesystem::temp_directory_path() / (std::to_string(nntest::processId()) + "_" + name)) {
    std::ofstream(path) << text;
  }
  ~TempFile() { std::filesystem::remove(path); }
};

} // namespace

TEST(EngineConfigFile, Scalars) {
  EXPECT_TRUE(scalarValue("~", "").isNull());
  EXPECT_TRUE(scalarValue("", "").isNull());
  EXPECT_EQ(scalarValue("true", "").asBool(), true);
  EXPECT_EQ(scalarValue("False", "").asBool(), false);
  EXPECT_EQ(scalarValue("-42", "").asInt(), -42);
  EXPECT_EQ(scalarValue("0x1F", "").asInt(), 31);
  EXPECT_EQ(scalarValue("0o17", "").asInt(), 15);
  EXPECT_EQ(scalarValue("2.5e3", "").asDouble(), 2500.0);
  EXPECT_EQ(scalarValue(".5", "").asDouble(), 0.5);
  EXPECT_TRUE(std::isinf(scalarValue("-.inf", "").asDouble()));
  EXPECT_EQ(scalarValue("yes", "").asString(), "yes") << "YAML 1.2: yes, no, on, off are texts";
  EXPECT_EQ(scalarValue("1.2.3", "").asString(), "1.2.3");
  EXPECT_EQ(scalarValue("-9223372036854775808", "").asInt(), INT64_MIN);
  EXPECT_EQ(errorOf([] { scalarValue("9223372036854775808", "a.yaml:1:1"); }), "a.yaml:1:1: integer out of range");
}

TEST(EngineConfigFile, Yaml) {
  const ConfigValue config = parseYaml("# a comment\n"
                                       "name: book\n"
                                       "port: 8080\n"
                                       "quoted: '8080'\n"
                                       "ratio: 0.5\n"
                                       "on: yes\n"
                                       "empty:\n"
                                       "list: [1, two, {three: 3}]\n"
                                       "nested:\n"
                                       "  key: value\n",
                                       "a.yaml");
  EXPECT_EQ(config.keys(), (std::vector<std::string>{"name", "port", "quoted", "ratio", "on", "empty", "list",
                                                     "nested"}));
  EXPECT_EQ(config["name"].asString(), "book");
  EXPECT_EQ(config["port"].asInt(), 8080);
  EXPECT_EQ(config["quoted"].asString(), "8080") << "quoted: a text";
  EXPECT_EQ(config["ratio"].asDouble(), 0.5);
  EXPECT_EQ(config["on"].asString(), "yes");
  EXPECT_TRUE(config["empty"].isNull());
  EXPECT_EQ(config["list"][1].asString(), "two");
  EXPECT_EQ(config["list"][2]["three"].asInt(), 3);
  EXPECT_EQ(config["port"].location(), "a.yaml:3:7");
  EXPECT_EQ(config["nested"]["key"].location(), "a.yaml:10:8");

  EXPECT_EQ(errorOf([] { parseYaml("a: 1\na: 2\n", "a.yaml"); }), "a.yaml:2:1: the key a is there twice");
  EXPECT_EQ(errorOf([] { parseYaml("a: [1, 2\n", "a.yaml"); }), "a.yaml:2:1: end of sequence flow not found");
}

TEST(EngineConfigFile, JsonWithComments) {
  const ConfigValue config = parseJson("// a comment\n"
                                       "{\n"
                                       "  \"name\": \"book\", /* another */\n"
                                       "  \"port\": 8080,\n"
                                       "  \"ratio\": 0.5,\n"
                                       "  \"on\": true,\n"
                                       "  \"none\": null,\n"
                                       "  \"list\": [1, \"two\",],\n"
                                       "}\n",
                                       "a.jsonc");
  EXPECT_EQ(config["name"].asString(), "book");
  EXPECT_EQ(config["port"].asInt(), 8080);
  EXPECT_EQ(config["ratio"].asDouble(), 0.5);
  EXPECT_TRUE(config["on"].asBool());
  EXPECT_TRUE(config["none"].isNull());
  EXPECT_EQ(config["list"].size(), 2u) << "a comma at the end";
  EXPECT_EQ(config["name"].location(), "a.jsonc:3:11");
  EXPECT_EQ(config["port"].location(), "a.jsonc:4:11");
  EXPECT_EQ(config["list"][1].location(), "a.jsonc:8:15");

  EXPECT_EQ(errorOf([] { parseJson("{\"a\": 1, \"a\": 2}", "a.json"); }), "a.json:1:10: the key a is there twice");
  EXPECT_EQ(errorOf([] { parseJson("{\n  \"a\": [1 2]\n}", "a.json"); }),
            "a.json:2:11: Missing a comma or ']' after an array element.");
  EXPECT_EQ(errorOf([] { loadConfigFile("a.toml"); }), "a.toml: can't read the file");
}

TEST(EngineConfigFile, Interpolation) {
  nntest::setEnv("NN_TEST_PORT", "9090");
  nntest::unsetEnv("NN_TEST_MISSING");
  Interpolation interpolation;
  interpolation.addValues("arg", {{"instance", "a"}});
  const ConfigValue config = interpolation.apply(parseYaml("port: ${env:NN_TEST_PORT}\n"
                                                           "name: node-${arg:instance}\n"
                                                           "other: ${env:NN_TEST_MISSING:-7}\n"
                                                           "text: ${env:NN_TEST_MISSING:-}\n"
                                                           "literal: $${env:NN_TEST_PORT}\n"
                                                           "list: [\"${arg:instance}\"]\n",
                                                           "a.yaml"));
  EXPECT_EQ(config["port"].asInt(), 9090) << "only ${...}: typed after the replacement";
  EXPECT_EQ(config["port"].location(), "a.yaml:1:7");
  EXPECT_EQ(config["name"].asString(), "node-a");
  EXPECT_EQ(config["other"].asInt(), 7) << "the default";
  EXPECT_TRUE(config["text"].isNull()) << "an empty default";
  EXPECT_EQ(config["literal"].asString(), "${env:NN_TEST_PORT}");
  EXPECT_EQ(config["list"][0].asString(), "a");

  EXPECT_EQ(errorOf([&] { interpolation.apply(parseYaml("a: ${env:NN_TEST_MISSING}", "a.yaml")); }),
            "a.yaml:1:4: no value for ${env:NN_TEST_MISSING}");
  EXPECT_EQ(errorOf([&] { interpolation.apply(parseYaml("a: ${file:x}", "a.yaml")); }),
            "a.yaml:1:4: unknown provider file in ${file:x}");
  EXPECT_EQ(errorOf([&] { interpolation.apply(parseYaml("a: ${env:X", "a.yaml")); }),
            "a.yaml:1:4: ${ without } in ${env:X");
}

TEST(EngineConfigFile, Schema) {
  const ConfigValue schema = loadConfigFile("doc/engine/engine.schema.json");
  EXPECT_NO_THROW(validateConfig(loadConfigFile("samples/engine/engine.yaml"), schema));
  EXPECT_NO_THROW(validateConfig(loadConfigFile("samples/engine/engine.jsonc"), schema));
  EXPECT_EQ(errorOf([&] { validateConfig(parseYaml("nodes:\n  - { type: X, tread: 1 }\n", "a.yaml"), schema); }),
            "a.yaml:2:23: doesn't match the schema at /nodes/0/tread: Object has an additional member 'tread' that is "
            "not allowed by the schema.");
  EXPECT_EQ(errorOf([&] { validateConfig(parseYaml("symbols:\n  - { type: main }\n", "a.yaml"), schema); }),
            "a.yaml:2:5: doesn't match the schema at /symbols/0: Object is missing the following members required by "
            "the schema: 'capacity'.");
  EXPECT_EQ(errorOf([&] { validateConfig(parseYaml("logging: { level: loud }\n", "a.yaml"), schema); }),
            "a.yaml:1:19: doesn't match the schema at /logging/level: Property has a value that is not one of its "
            "allowed enumerated values.");
  EXPECT_NO_THROW(validateConfig(
      parseYaml("threads: [{ name: a, io: busy, cpu: 2, interval: 0s }, { name: 0 }]\n", "a.yaml"), schema));
  EXPECT_EQ(errorOf([&] { validateConfig(parseYaml("threads: [{ name: a, io: spin }]\n", "a.yaml"), schema); }),
            "a.yaml:1:26: doesn't match the schema at /threads/0/io: Property has a value that is not one of its "
            "allowed enumerated values.");
}

namespace {

class ConfigNode : public NodeBase {
public:
  using NodeBase::NodeBase;
  void init() override { _status = registerMsg<BoolMsg, NoSymbol>(publishName("status", "TradingStatus")); }

private:
  Publisher _status;
};

/// Fails the engine from another thread, a while after its start. Param when: stop (POSIX): SIGTERM to the thread
/// that made it (the main's) instead, and fails the engine while it stops.
class FailingNode : public NodeBase {
public:
  FailingNode(Engine &engine, const NodeConfig &config)
      : NodeBase(engine, config),
        _atStop(config.config.has("params") && config.config["params"]["when"].asString() == "stop") {}
  void startReceive() override {
    _thread = std::thread([this] {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      if (!_atStop) {
        engine().fail(*this, "the feed lost its symbols");
      }
#ifndef _WIN32
      else {
        pthread_kill(_main, SIGTERM);
      }
#endif
    });
  }
  void stopReceive() override {
    if (_thread.joinable()) {
      _thread.join();
    }
    if (_atStop) {
      engine().fail(*this, "the feed lost its symbols");
    }
  }

private:
  bool _atStop;
#ifndef _WIN32
  pthread_t _main = pthread_self();
#endif
  std::thread _thread;
};

Registry &configRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addMessage<BoolMsg>();
    r.addMessage<BookMsg>();
    r.addNode("ConfigNode", nodeFactory<ConfigNode>());
    r.addNode("FailingNode", nodeFactory<FailingNode>());
    return r;
  }();
  return registry;
}

} // namespace

TEST(EngineConfigFile, Configure) {
  Engine engine(configRegistry());
  engine.configure(parseYaml("symbols:\n"
                             "  - { type: main, capacity: 10 }\n"
                             "messages:\n"
                             "  - { name: Book, type: md.Book, capacity: { trades: 8, levels: 4 } }\n"
                             "  - { name: Book2, type: md.Book, capacity: [5, 6] }\n"
                             "nodes:\n"
                             "  - { name: a, type: ConfigNode }\n"
                             "  - { name: b, type: ConfigNode, publish: { status: Other } }\n",
                             "a.yaml"));
  EXPECT_EQ(engine.getSymbolTable<MainSymbol>().capacity(), 10u);
  const Dispatcher &book = engine.getDispatcher<BookMsg>("Book");
  EXPECT_EQ(std::vector<uint32_t>(book.capacities().begin(), book.capacities().end()), (std::vector<uint32_t>{4, 8}))
      << "by array name";
  const Dispatcher &book2 = engine.getDispatcher<BookMsg>("Book2");
  EXPECT_EQ(std::vector<uint32_t>(book2.capacities().begin(), book2.capacities().end()), (std::vector<uint32_t>{5, 6}));
  EXPECT_EQ(engine.nodeCount(), 2u);

  const auto configure = [](const char *text) {
    Engine other(configRegistry());
    other.configure(parseYaml(text, "a.yaml"));
  };
  EXPECT_EQ(errorOf([&] { configure("node: []\n"); }),
            "a.yaml:1:7: unknown key node in the config: $schema, vars, "
            "logging, shm, duckdb, threads, latency, tables, symbols, messages, nodes");
  EXPECT_EQ(errorOf([&] { configure("messages:\n  - { name: B, type: md.Book, capacity: { level: 4 } }\n"); }),
            "a.yaml:2:50: capacity of B: md.Book has no array level, only levels, trades");
  EXPECT_EQ(errorOf([&] { configure("messages:\n  - { name: B, type: md.Book, capacity: { levels: 4 } }\n"); }),
            "a.yaml:2:41: capacity of B: no capacity for the array trades");
  EXPECT_EQ(errorOf([&] { configure("messages:\n  - { name: B, type: md.Bok }\n"); }),
            "a.yaml:2:22: message B has an unknown type md.Bok");
  EXPECT_EQ(errorOf([&] { configure("symbols:\n  - { type: main }\n"); }), "a.yaml:2:5: missing capacity");
  EXPECT_EQ(errorOf([&] { configure("symbols:\n  - { type: main, capacity: 1 }\n  - { type: main, capacity: 1 }\n"); }),
            "a.yaml:3:5: symbol type main is activated twice");
  EXPECT_EQ(errorOf([&] { configure("nodes: { a: 1 }\n"); }), "a.yaml:1:8: nodes is a list, found a map");
}

TEST(EngineConfigFile, RunMain) {
  const TempFile config("config.yaml", "vars:\n"
                                       "  status: ${env:NN_TEST_MISSING:-TradingStatus}\n"
                                       "logging: { level: warning }\n"
                                       "nodes:\n"
                                       "  - name: node-${arg:instance}\n"
                                       "    type: ConfigNode\n"
                                       "    publish: { status: \"${var:status}\" }\n");
  const std::string path = config.path.string();
  const auto run = [&](std::vector<const char *> args, std::string *errText = nullptr) {
    args.insert(args.begin(), "engine");
    std::ostringstream err;
    std::ostringstream out;
    const int code = runMain(int(args.size()), args.data(), configRegistry(), err, out);
    if (errText != nullptr) {
      *errText = err.str() + out.str();
    }
    return code;
  };
  std::string text;
  EXPECT_EQ(run({"-c", path.c_str(), "-i", "a", "--check"}, &text), 0) << text;
  const std::string configArg = "--config=" + path;
  EXPECT_EQ(run({configArg.c_str(), "--instance", "b", "--var", "status=Other", "--check"}, &text), 0) << text;
  EXPECT_EQ(run({"-c", path.c_str(), "--check"}, &text), 1) << "no instance";
  EXPECT_NE(text.find("no value for ${arg:instance}"), std::string::npos) << text;
  EXPECT_EQ(run({"-c", path.c_str(), "-i", "a", "--schema", "doc/engine/engine.schema.json", "--check"}, &text), 0)
      << text;
  EXPECT_EQ(run({"-i", "a"}, &text), 2);
  EXPECT_NE(text.find("no config: give -c FILE"), std::string::npos) << text;
  EXPECT_EQ(run({"--help"}, &text), 0);
  EXPECT_NE(text.find("usage: engine -c FILE"), std::string::npos) << text;

  // Symbols that don't fit together stop the main
  const TempFile symbols("symbols.yaml", "logging: { level: warning }\n"
                                         "symbols: [{ type: main, capacity: 4 }]\n"
                                         "messages: [{ name: TradingStatus, type: bool, symbols: main }]\n"
                                         "nodes: [{ name: node, type: ConfigNode }]\n");
  const std::string symbolsPath = symbols.path.string();
  EXPECT_EQ(run({"-c", symbolsPath.c_str(), "--check"}, &text), 1);
  EXPECT_NE(text.find("TradingStatus: none for publisher node; main for the config"), std::string::npos) << text;

  const std::vector<const char *> args{"e", "-c", "x.yaml", "--var", "a=1=2", "--check"};
  const MainOptions options = parseMainOptions(int(args.size()), args.data());
  EXPECT_EQ(options.vars.at("a"), "1=2");
  EXPECT_TRUE(options.check);
}

// A node that fails the engine ends the main, which waited for a signal, with 1 and the error
TEST(EngineConfigFile, RunMainFails) {
  const TempFile config("failing.yaml", "logging: { level: error }\nnodes: [{ name: feed, type: FailingNode }]\n");
  const std::string path = config.path.string();
#ifndef _WIN32
  sigset_t mask;
  pthread_sigmask(SIG_SETMASK, nullptr, &mask); // runMain() blocks the signals that stop it: back after
#endif
  const char *args[] = {"engine", "-c", path.c_str()};
  std::ostringstream err;
  std::ostringstream out;
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(runMain(3, args, configRegistry(), err, out), 1);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
  EXPECT_EQ(err.str(), "engine: node feed: the feed lost its symbols\n");
  // --check: the engine stops at once, and the node fails while it stops (it waits for its thread): 1 too
  const char *check[] = {"engine", "-c", path.c_str(), "--check"};
  std::ostringstream checkErr;
  EXPECT_EQ(runMain(4, check, configRegistry(), checkErr, out), 1);
  EXPECT_EQ(checkErr.str(), "engine: node feed: the feed lost its symbols\n");
#ifndef _WIN32
  // Stopped by SIGTERM, and failed while it stops: its SIGTERM is taken, not left pending for the mask restored below
  const TempFile atStop(
      "failing-at-stop.yaml",
      "logging: { level: error }\nnodes: [{ name: feed, type: FailingNode, params: { when: stop } }]\n");
  const std::string atStopPath = atStop.path.string();
  const char *stopArgs[] = {"engine", "-c", atStopPath.c_str()};
  std::ostringstream stopErr;
  EXPECT_EQ(runMain(3, stopArgs, configRegistry(), stopErr, out), 1);
  EXPECT_EQ(stopErr.str(), "engine: node feed: the feed lost its symbols\n");
  sigset_t pending;
  sigpending(&pending);
  EXPECT_EQ(sigismember(&pending, SIGTERM), 0);
  pthread_sigmask(SIG_SETMASK, &mask, nullptr);
#endif
}

TEST(EngineConfigFile, RunMainSecrets) {
  const auto run = [](const char *option, const std::string &input, std::string &out) {
    const char *args[] = {"engine", option};
    std::ostringstream err;
    std::ostringstream output;
    std::istringstream in(input);
    const int code = runMain(2, args, configRegistry(), err, output, in);
    out = output.str() + err.str();
    return code;
  };
  std::string out;
  ASSERT_EQ(run("--hash-password", "secret\n", out), 0) << out;
  ASSERT_TRUE(out.starts_with("$pbkdf2-sha256$600000$")) << out;
  EXPECT_TRUE(native::crypto::verifyPassword(out.substr(0, out.size() - 1), "secret"));
  EXPECT_EQ(run("--hash-password", "", out), 2);

  ASSERT_EQ(run("--new-token", "", out), 0) << out;
  const size_t newline = out.find('\n');
  ASSERT_TRUE(out.starts_with("token ") && newline != std::string::npos) << out;
  const std::string token = out.substr(6, newline - 6);
  EXPECT_EQ(out.substr(newline + 1), "hash  " + native::crypto::toHex(native::crypto::sha256(token)) + "\n");
}
