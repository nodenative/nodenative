#pragma once

#include "../log.hpp"
#include "../util/LatencyReporter.hpp"
#include "Config.hpp"
#include "Dispatcher.hpp"
#include "EngineThread.hpp"
#include "Registry.hpp"
#include "Symbol.hpp"
#include "Table.hpp"

#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace native::engine {

class DisruptorSubscriber;
class LvcSubscriber;

/// What a node does with the latencies it measures: the key latency of its params, true (log) or {log, publish}
struct LatencyOptions {
  bool log = false;     ///< the LatencyMonitor node logs them every interval
  bool publish = false; ///< it publishes them, a LatencyMsg each (LatencyMonitorNode.hpp)
  util::LatencyReporter::Options buckets{}; ///< startOffset, bucketSize, bucketCount of its histogram
};

/// The latency section of the config: the LatencyMonitor node that collects the latencies the nodes measure
struct LatencyConfig {
  util::NanoDuration interval = std::chrono::seconds(10);
  std::string thread = "latency";  ///< of the LatencyMonitor node
  std::string message = "Latency"; ///< the name of the LatencyMsg it publishes
  util::LatencyReporter::Options buckets{}; ///< the default buckets of the nodes' histograms
};

/// The latencies of a stage of a node (Engine::addLatency)
struct LatencyEntry {
  std::string node;
  std::string thread; ///< of the node, which records: empty for the thread that starts the engine
  std::string stage;
  LatencyOptions options;
  std::unique_ptr<util::LatencyReporter> reporter;
};

/// Creates the instances of the registry's types that a config activates: symbol tables, message names and nodes, then
/// starts and stops the nodes (see NodeBase for the phases).
class Engine {
public:
  /// Throws std::invalid_argument if the registry has conflicts
  explicit Engine(Registry &registry = Registry::instance());
  ~Engine();
  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;

  /// The name of the instance of the application (-i NAME): it names the shared memory
  const std::string &instance() const { return _instance; }
  void setInstance(std::string instance) { _instance = std::move(instance); }

  /// Puts the symbol tables, and the containers of the nodes that ask for it (shm: true), in the shared memory of the
  /// instance: the folder <dir>/nodenative.<instance>, dir empty for SharedMemory::defaultDir(). Before any symbol
  /// table. Throws std::logic_error after one, std::runtime_error if a process that runs has the instance.
  void shareMemory(std::string dir = {});
  /// nullptr unless shareMemory()
  SharedMemory *sharedMemory() { return _shm.get(); }

  /// Activates a symbol type of the registry, a base or a derived type: room for capacity symbols, each with the
  /// capacities maxDims for its arrays. version is the one of the config, 0 for the newest registered. Throws
  /// std::invalid_argument for an unknown type or version, wrong maxDims, or a type activated twice, std::logic_error
  /// after start().
  SymbolStore &addSymbolTable(std::string_view type, uint64_t capacity, std::span<const uint32_t> maxDims = {},
                              uint32_t version = 0);

  /// Adds a table of reference data (Table.hpp), before start(): then nodes read it from any thread. Throws
  /// std::invalid_argument for a table without a name or with the name of another, std::logic_error after start().
  const Table &addTable(Table table);
  /// Reads a table of the config, {name: venues, csv: ref/venues.csv}, with the reader of its format, and adds it.
  /// Throws ConfigError.
  const Table &loadTable(const ConfigValue &entry);
  /// nullptr if no table has the name
  const Table *findTable(std::string_view name) const;
  /// Throws std::invalid_argument if no table has the name
  const Table &table(std::string_view name) const;
  /// The names of the tables, in the order they were added
  std::vector<std::string> tableNames() const;
  /// Runs a query of SQL over the tables, each a table of DuckDB with its name, and files (read_parquet('a.parquet')),
  /// whose relative paths are relative to dir (empty: the current folder), and returns its result as a table without
  /// a name. params: the values of its parameters $1, $2... (see TableDatabase::query). Needs DuckDB
  /// (-DNNATIVE_DUCKDB=ON): throws std::logic_error without it, std::invalid_argument for an error of the query. From
  /// any thread, one query at a time; not on the path of messages.
  Table query(std::string_view sql, const std::string &dir = {}, std::span<const std::string> params = {});
  /// Runs statements of SQL in the database of query() and drops their results, of any type: SET, INSTALL and LOAD of
  /// an extension, ATTACH, CREATE... The config's duckdb: setup runs its statements here. As query(): relative paths
  /// relative to dir, needs DuckDB, throws std::invalid_argument for an error.
  void execute(std::string_view sql, const std::string &dir = {});
  /// The database of query(): created at the first query, with the tables. Throws std::logic_error without DuckDB.
  TableDatabase &database();

  /// The table of symbol type T, or of a type derived from T, seen as T. T may be an older version than the table.
  /// Throws std::logic_error if no table has T, two derived tables have it, or T is newer than the table (the config).
  /// Keep the result: it is a view that stays valid as long as the engine.
  template <IsSymbol T> SymbolTable<T> getSymbolTable() {
    return SymbolTable<T>(symbolStoreOf(T::SYM_ID, T::SYM_TYPE));
  }

  /// The table of a symbol type, nullptr if not activated
  SymbolStore *findSymbolStore(TypeId id);
  /// The table of a type, or the only table of a type derived from it. Throws std::logic_error otherwise.
  SymbolStore &symbolStoreOf(TypeId id, std::string_view type);
  /// The tables, for the text of the symbols of symbol ID fields (RecordText.hpp): the table of a type, or the only one
  /// of a type derived from it. From any thread once the engine runs, as long as the engine.
  const SymbolTables &symbolTables() const { return _symbolTables; }

  /// The dispatcher of a message name, e.g. TradingStatus of type bool: the first call for a name creates it, the next
  /// ones return it. One name has one type: another type throws std::invalid_argument. Each call can give capacities
  /// for the arrays, and each array gets the largest. The dispatcher uses the newest version the registry knows.
  /// Throws std::invalid_argument for an unknown type or wrong capacities, std::logic_error to create one after start().
  /// version is the one of the config, 0 for the newest registered: a publisher or subscriber of a newer version fails.
  Dispatcher &addMessage(std::string_view name, std::string_view type, std::span<const uint32_t> capacities = {},
                         uint32_t version = 0);
  /// The same with the type T, which doesn't need to be registered
  template <IsMessage T> Dispatcher &addMessage(std::string_view name, std::span<const uint32_t> capacities = {}) {
    return addMessage(name, msgInfo<T>(), capacities);
  }
  Dispatcher &addMessage(std::string_view name, const MsgInfo &info, std::span<const uint32_t> capacities = {});
  /// The dispatcher of a message name, nullptr if unknown
  Dispatcher *findDispatcher(std::string_view name);
  /// The dispatcher of a message name of type T (any version). Throws std::logic_error if unknown or another type.
  template <IsMessage T> Dispatcher &getDispatcher(std::string_view name) {
    Dispatcher *dispatcher = findDispatcher(name);
    if (dispatcher == nullptr) {
      throw std::logic_error("unknown message " + std::string(name));
    }
    if (dispatcher->info().id != T::MSG_ID) {
      throw std::logic_error("message " + std::string(name) + " has type " + std::string(dispatcher->info().type) +
                             ", not " + std::string(T::MSG_TYPE));
    }
    return *dispatcher;
  }

  /// Creates what a config has, in this order: shared memory, symbol tables, message names, nodes. Throws ConfigError
  /// with the location of a wrong value or an unknown key. The logging and vars sections are read before (see
  /// Main.hpp).
  void configure(const ConfigValue &config);

  /// Options of a thread, before a node names it: the threads section of the config. Throws std::invalid_argument for
  /// a thread that has them already or exists, std::logic_error after start().
  void setThreadOptions(const std::string &name, ThreadOptions options);
  /// The thread of this name: created the first time, with its options (setThreadOptions) or the default ones. A node
  /// gets its own with NodeBase::engineThread(). Throws std::logic_error to create one after start().
  EngineThread &thread(const std::string &name);
  /// nullptr if no node named it
  EngineThread *findThread(std::string_view name);

  /// Creates a node from its entry of the config: type, name (the type if none), thread, enabled (true if none), and
  /// what the node reads itself (params...). Returns nullptr for a node that is not enabled. Throws ConfigError for an
  /// unknown type or a name used twice, std::logic_error after start().
  NodeBase *addNode(const ConfigValue &entry);
  /// A node by name, nullptr if unknown
  NodeBase *findNode(std::string_view name);
  size_t nodeCount() const { return _nodes.size(); }

  /// The publisher of a node for a message name of type T about symbols of type S (NoSymbol for none), with the
  /// capacities the node needs: its publish() takes a T and S::Id (MsgPublisher). The message name is added if it is
  /// not (see addMessage), and its dispatcher keeps the node as one of its publishers. Only in the constructor or
  /// init() of the node: throws std::logic_error once the engine started, and std::invalid_argument for another type
  /// or a newer version than the message name's.
  /// The first publisher of a name makes the engine call NodeBase::onRegisterMsg() of every node.
  /// The start checks the symbols of each name (Dispatcher::symbols): its publishers, subscribers and readers name the
  /// same table, with any of its levels and versions, or all NoSymbol.
  template <IsMessage T, IsMsgSymbol S>
  MsgPublisher<T, S>
  registerMsg(const NodeBase &node, std::string_view name, std::span<const uint32_t> capacities = {}) {
    checkNotStarted(node, name);
    Dispatcher &dispatcher = addMessage<T>(name, capacities);
    MsgPublisher<T, S> publisher = dispatcher.template publisher<T, S>(&node);
    announce(dispatcher);
    return publisher;
  }
  /// The same for a type known by its MsgInfo, e.g. from the Registry: a node that publishes what it receives from
  /// another process publishes the bytes of the record (Publisher::publish(symbol, const void *)).
  Publisher registerMsg(const NodeBase &node,
                        std::string_view name,
                        const MsgInfo &info,
                        MsgSymbols symbols,
                        std::span<const uint32_t> capacities = {});
  /// Subscribes (node.*Method)(SymbolId, const T &) to a message name about symbols of type S (NoSymbol for none),
  /// added if it is not: a subscriber can come before the publishers. The dispatcher keeps the node as one of its
  /// subscribers. The method may take S::Id instead of the SymbolId.
  template <IsMessage T, IsMsgSymbol S, auto Method, typename Node>
  void subscribeMsg(Node &node, std::string_view name) {
    checkNotStarted(node, name);
    addMessage<T>(name).template subscribe<T, S, Method>(node, &node);
  }
  /// Subscribes f(SymbolId, const T &), or f(S::Id, const T &), for a node. f is not copied.
  template <IsMessage T, IsMsgSymbol S, typename F>
  void subscribeMsg(const NodeBase &node, std::string_view name, F &f) {
    checkNotStarted(node, name);
    addMessage<T>(name).template subscribe<T, S>(f, &node);
  }
  /// A node that reads a message name through another node, a Disruptor or an LVC node, names the symbols it reads:
  /// the start checks them with those of the name's publishers and subscribers. DisruptorSubscriber::subscribeMsg()
  /// and addLvcSubscriber() call it. info: the version read, nullptr if unknown; node nullptr: the config (the
  /// symbols of an entry of messages). Throws std::logic_error after the start.
  void addReader(const NodeBase *node, std::string_view message, MsgSymbols symbols, const MsgInfo *info = nullptr);
  /// Each message name with its publishers and subscribers, one per line, sorted by name
  std::string describeMessages() const;

  /// A subscriber of node to the Disruptor node named disruptor: keep it, and poll() it on the thread of node. Its
  /// destructor removes it. Only in the constructor or init() of node (the Disruptor node must exist: in init() if it
  /// comes later in the config). Throws std::logic_error after the start or if there is no Disruptor node of this name.
  /// Include DisruptorNode.hpp.
  DisruptorSubscriber addDisruptorSubscriber(NodeBase *node, std::string_view disruptor);
  /// A reader of node for a message name kept by an LVC node (the one whose messages match it): keep it, and get()
  /// the latest message of a symbol on the thread of node. Only in the constructor or init() of node. Throws
  /// std::logic_error after the start, or if no LVC node or two keep the name. S: the symbol type of the messages, or
  /// NoSymbol (see registerMsg). Include LvcNode.hpp.
  template <IsMsgSymbol S> LvcSubscriber addLvcSubscriber(NodeBase *node, std::string_view message);
  LvcSubscriber addLvcSubscriber(NodeBase *node, std::string_view message, MsgSymbols symbols);

  /// A reporter of the latencies of a stage of a node, e.g. "send" (at most 15 characters): the node records them on
  /// its thread, and the LatencyMonitor node, which the engine adds at the start, collects them every interval on its
  /// own thread, then logs them or publishes them as the options say. Throws std::invalid_argument for wrong buckets.
  /// The reporter lives as long as the engine. In the constructor of the node, or in init() if the monitor exists
  /// (another reporter, or the latency section). Throws std::logic_error after the start, std::invalid_argument for a
  /// stage the node has already, or neither log nor publish.
  util::LatencyReporter &addLatency(const NodeBase &node, std::string_view stage, LatencyOptions options);
  /// The reporters, in the order they were added
  const std::deque<LatencyEntry> &latencies() const { return _latencies; }
  /// The latency section of the config: before the start
  void setLatencyConfig(LatencyConfig config);
  const LatencyConfig &latencyConfig() const { return _latencyConfig; }

  /// Starts the threads, then the nodes and the dispatchers: after this, no subscriber, publisher or node can be added.
  /// The phases of a node with a thread run on that thread, one node after the other. If a phase
  /// throws, stops the nodes and throws std::runtime_error with the node and the phase, the error of the node nested.
  /// After init, every message name needs a publisher (Dispatcher::publisher(), registerMsg()): otherwise throws
  /// std::invalid_argument with each name without one and its subscribers. Then the symbols of each name must fit
  /// together (registerMsg()): otherwise throws std::invalid_argument with each name that doesn't.
  void start();
  /// Stops the nodes, in the reverse order, then the threads. Does nothing if not running. Runs every stop phase even
  /// if one throws, then throws the first error. The destructor stops a running engine, and ignores the errors.
  void stop();
  bool running() const { return _state == State::Running; }
  /// A node that can't go on asks the engine to stop: logs "node NAME: why: the engine stops" (logger "engine"),
  /// keeps the first error for failure() and calls onFail(), once. From any thread, the node's own included, which is
  /// why the engine doesn't stop there (stop() waits for the threads): its owner does, woken by onFail(). The engine's
  /// main (runMain()) then stops it and exits with 1.
  void fail(const NodeBase &node, std::string_view why);
  /// Called on the thread of the first fail(), once. Before start().
  void onFail(std::function<void()> callback);
  /// The first error of fail(): "node NAME: why"; empty if none. From any thread.
  std::string failure() const;
  Registry &registry() { return _registry; }
  /// The logger "engine"
  log::Logger *logger() const { return _log; }

private:
  enum class State { Created, Running, Stopped };
  struct NodeEntry {
    std::unique_ptr<NodeBase> node;
    bool receiving = false;  // preStartReceive was called
    bool publishing = false; // preStartPublish was called
  };
  void stopNodes(std::exception_ptr &error);
  /// Calls a phase of a node on its thread
  void callPhase(NodeBase &node, void (NodeBase::*phase)(), const char *phaseName);
  /// Reads the threads section, before the nodes
  void readThreads(const ConfigValue &threads);
  std::vector<const Dispatcher *> sortedDispatchers() const;
  void checkPublishers() const;
  void checkSymbols();
  void checkNotStarted(const NodeBase &node, std::string_view message) const;
  /// Calls onRegisterMsg() of the nodes for a name's first publisher
  void announce(Dispatcher &dispatcher);
  /// Adds the LatencyMonitor node, last, if a node measures latencies or the config has the latency section
  void addLatencyMonitor();

  Registry &_registry;
  log::Logger *_log;
  State _state = State::Created;
  bool _dispatchersStarted = false; // message names are added until then, by nodes in init() too
  std::string _instance;
  std::unique_ptr<SharedMemory> _shm; // before what has segments: destroyed after them
  std::vector<std::unique_ptr<Table>> _tables;
  std::recursive_mutex _databaseLock; // query() from several threads
  std::unique_ptr<TableDatabase> _database;
  std::vector<std::unique_ptr<SymbolStore>> _symbols;
  class Tables final : public SymbolTables {
  public:
    explicit Tables(const Engine &engine) : _engine(engine) {}
    const SymbolStore *find(const RecordInfo &type) const override;

  private:
    const Engine &_engine;
  };
  Tables _symbolTables{*this};
  std::unordered_map<std::string, std::unique_ptr<Dispatcher>> _messages;
  std::map<std::string, std::vector<Dispatcher::Endpoint>, std::less<>> _readers; // addReader(), by message name
  std::map<std::string, ThreadOptions, std::less<>> _threadOptions; // of the threads section
  std::map<std::string, std::string, std::less<>> _threadLocations; // where the section has each, until a node uses it
  std::vector<std::unique_ptr<EngineThread>> _threads;              // before the nodes: destroyed after them
  std::vector<Dispatcher *> _announced;        // message names with a publisher, in the order of registerMsg
  size_t _announcing = SIZE_MAX;               // index in _announced being told to the nodes, SIZE_MAX: none
  LatencyConfig _latencyConfig;
  bool _latencySection = false;        // setLatencyConfig() was called
  std::deque<LatencyEntry> _latencies; // stable; before the nodes: destroyed after them
  mutable std::mutex _failLock;        // fail() from the threads of the nodes
  std::string _failure;
  std::function<void()> _onFail;
  std::vector<NodeEntry> _nodes; // after the dispatchers: destroyed before them
};

} // namespace native::engine
