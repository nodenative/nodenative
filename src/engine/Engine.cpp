#include "native/engine/Engine.hpp"
#include "native/engine/Node.hpp"

#include <algorithm>

namespace native::engine {

namespace {

using Phase = void (NodeBase::*)();

/// Calls a phase of a node, and names both in its error
void namedPhase(NodeBase &node, Phase phase, const char *phaseName) {
  try {
    (node.*phase)();
  } catch (const std::exception &e) {
    std::throw_with_nested(std::runtime_error("node " + node.name() + ", " + phaseName + ": " + e.what()));
  } catch (...) {
    std::throw_with_nested(std::runtime_error("node " + node.name() + ", " + phaseName + ": unknown error"));
  }
}

std::string describe(const EngineThread &thread) {
  const ThreadOptions &options = thread.options();
  std::string text = thread.name() + " (" + (options.mode == ThreadMode::Busy ? "busy" : "libuv");
  if (options.cpu >= 0) {
    text += ", cpu " + std::to_string(options.cpu);
  }
  if (options.spin.count() > 0) {
    text += ", spin " + util::formatDuration(options.spin);
  }
  return text + ")";
}

} // namespace

Engine::Engine(Registry &registry) : _registry(registry), _log(log::logger("engine")) {
  if (!registry.errors().empty()) {
    std::string text = "the registry has conflicts:";
    for (const std::string &error : registry.errors()) {
      text += "\n  " + error;
    }
    throw std::invalid_argument(text);
  }
}

Engine::~Engine() {
  std::exception_ptr ignored;
  stopNodes(ignored);
}

void Engine::shareMemory(std::string dir) {
  if (_shm != nullptr || !_symbols.empty() || _state != State::Created) {
    throw std::logic_error("shared memory: once, before the symbol tables");
  }
  if (_instance.empty()) {
    throw std::logic_error("shared memory needs the name of the instance (-i NAME)");
  }
  _shm = std::make_unique<SharedMemory>(_instance, std::move(dir));
  NN_LOG_INFO(_log, "shared memory {}", _shm->path());
}

SymbolStore &Engine::addSymbolTable(std::string_view type, uint64_t capacity, std::span<const uint32_t> maxDims,
                                    uint32_t version) {
  if (_state != State::Created) {
    throw std::logic_error("symbol tables are added before start()");
  }
  const RecordInfo *info = version == 0 ? _registry.symbol(type) : _registry.symbol(type, version);
  if (info == nullptr) {
    throw std::invalid_argument(version == 0 || _registry.symbol(type) == nullptr
                                    ? "unknown symbol type " + std::string(type)
                                    : "symbol type " + std::string(type) + " has no version " +
                                          std::to_string(version));
  }
  if (maxDims.size() != info->dims) {
    throw std::invalid_argument("symbol type " + std::string(type) + " has " + std::to_string(info->dims) +
                                " arrays, maxDims has " + std::to_string(maxDims.size()) + " values");
  }
  if (findSymbolStore(info->id) != nullptr) {
    throw std::invalid_argument("symbol type " + std::string(type) + " is activated twice");
  }
  _symbols.push_back(std::make_unique<SymbolStore>(*info, capacity, maxDims.data(), _shm.get()));
  return *_symbols.back();
}

SymbolStore &Engine::symbolStoreOf(TypeId id, std::string_view type) {
  if (SymbolStore *store = findSymbolStore(id)) {
    return *store;
  }
  SymbolStore *found = nullptr;
  for (const std::unique_ptr<SymbolStore> &store : _symbols) {
    if (symbolLevel(store->info(), id) != nullptr) {
      if (found != nullptr) {
        throw std::logic_error("symbol type " + std::string(type) + " is the parent of two tables, " +
                               std::string(found->info().type) + " and " + std::string(store->info().type) +
                               ": use their types");
      }
      found = store.get();
    }
  }
  if (found == nullptr) {
    throw std::logic_error("symbol type " + std::string(type) + " is not activated");
  }
  return *found;
}

const SymbolStore *Engine::Tables::find(const RecordInfo &type) const {
  const SymbolStore *found = nullptr;
  bool twice = false;
  for (const std::unique_ptr<SymbolStore> &store : _engine._symbols) {
    if (store->info().id == type.id) {
      return store.get();
    }
    if (symbolLevel(store->info(), type.id) != nullptr) {
      twice = found != nullptr;
      found = store.get();
    }
  }
  return twice ? nullptr : found;
}

SymbolStore *Engine::findSymbolStore(TypeId id) {
  for (const std::unique_ptr<SymbolStore> &store : _symbols) {
    if (store->info().id == id) {
      return store.get();
    }
  }
  return nullptr;
}

Dispatcher &Engine::addMessage(std::string_view name, std::string_view type, std::span<const uint32_t> capacities,
                               uint32_t version) {
  const RecordInfo *info = _registry.message(type);
  if (info == nullptr) {
    throw std::invalid_argument("message " + std::string(name) + " has an unknown type " + std::string(type));
  }
  if (version != 0) {
    info = _registry.message(type, version);
    if (info == nullptr) {
      throw std::invalid_argument("message " + std::string(name) + ": type " + std::string(type) +
                                  " has no version " + std::to_string(version));
    }
    if (Dispatcher *dispatcher = findDispatcher(name); dispatcher != nullptr && dispatcher->info().version != version) {
      throw std::invalid_argument("message " + std::string(name) + " is version " +
                                  std::to_string(dispatcher->info().version) + ", not " + std::to_string(version));
    }
    if (findDispatcher(name) == nullptr) {
      if (_dispatchersStarted) {
        throw std::logic_error("message " + std::string(name) + " is added after start()");
      }
      return *_messages.emplace(std::string(name), std::make_unique<Dispatcher>(name, *info, capacities))
                  .first->second;
    }
  }
  return addMessage(name, *info, capacities);
}

namespace {

void tell(NodeBase &node, Dispatcher &dispatcher) {
  try {
    node.onRegisterMsg(dispatcher);
  } catch (const std::exception &e) {
    std::throw_with_nested(
        std::runtime_error("node " + node.name() + ", onRegisterMsg " + dispatcher.name() + ": " + e.what()));
  }
}

} // namespace

void Engine::announce(Dispatcher &dispatcher) {
  if (std::ranges::find(_announced, &dispatcher) != _announced.end()) {
    return;
  }
  _announced.push_back(&dispatcher);
  if (_announcing != SIZE_MAX) {
    return; // a node registered it in its onRegisterMsg(): the loop below tells it next
  }
  struct Reset {
    size_t &index;
    ~Reset() { index = SIZE_MAX; }
  } reset{_announcing};
  for (_announcing = _announced.size() - 1; _announcing < _announced.size(); ++_announcing) {
    Dispatcher &announced = *_announced[_announcing];
    for (size_t i = 0; i < _nodes.size(); ++i) {
      tell(*_nodes[i].node, announced);
    }
  }
}

void Engine::checkNotStarted(const NodeBase &node, std::string_view message) const {
  if (_dispatchersStarted) {
    throw std::logic_error("node " + node.name() + " adds a publisher or subscriber of " + std::string(message) +
                           " after the start: only in its constructor or init()");
  }
}

Publisher Engine::registerMsg(const NodeBase &node,
                              std::string_view name,
                              const MsgInfo &info,
                              MsgSymbols symbols,
                              std::span<const uint32_t> capacities) {
  checkNotStarted(node, name);
  Dispatcher &dispatcher = addMessage(name, info, capacities);
  Publisher publisher = dispatcher.publisher(info, symbols, &node);
  announce(dispatcher);
  return publisher;
}

void Engine::addReader(const NodeBase *node, std::string_view message, MsgSymbols symbols, const MsgInfo *info) {
  if (_dispatchersStarted) {
    throw std::logic_error((node != nullptr ? "node " + node->name() : std::string("the config")) +
                           " adds a reader of " + std::string(message) + " after the start");
  }
  auto it = _readers.find(message);
  if (it == _readers.end()) {
    it = _readers.emplace(std::string(message), std::vector<Dispatcher::Endpoint>()).first;
  }
  it->second.push_back({node, info, symbols});
}

Dispatcher &Engine::addMessage(std::string_view name, const MsgInfo &info, std::span<const uint32_t> capacities) {
  if (Dispatcher *dispatcher = findDispatcher(name)) {
    if (dispatcher->id() != info.id) {
      throw std::invalid_argument("message " + std::string(name) + " has type " + std::string(dispatcher->type()) +
                                  ", not " + std::string(info.type));
    }
    dispatcher->addCapacities(capacities);
    return *dispatcher;
  }
  if (_dispatchersStarted) {
    throw std::logic_error("message " + std::string(name) + " is added after start()");
  }
  const RecordInfo *newest = _registry.message(info.id);
  const MsgInfo &main = newest != nullptr && newest->version >= info.version ? *newest : info;
  auto dispatcher = std::make_unique<Dispatcher>(name, main, capacities);
  return *_messages.emplace(std::string(name), std::move(dispatcher)).first->second;
}

Dispatcher *Engine::findDispatcher(std::string_view name) {
  const auto it = _messages.find(std::string(name));
  return it == _messages.end() ? nullptr : it->second.get();
}

NodeBase *Engine::addNode(const ConfigValue &entry) {
  if (_state != State::Created) {
    throw std::logic_error("nodes are added before start()");
  }
  if (entry.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(entry.location(), "expected a node (a map), found " + std::string(entry.kindName()));
  }
  for (const std::string &key : entry.keys()) {
    static constexpr std::string_view Keys[] = {"name",   "type",   "thread",  "enabled",
                                                "params", "publish", "subscribe"};
    if (std::ranges::find(Keys, key) == std::end(Keys)) {
      throw ConfigError(entry[key].location(), "unknown key " + key +
                                                   " in a node: name, type, thread, enabled, params, publish, subscribe");
    }
  }
  NodeConfig config;
  const ConfigValue &type = entry.at("type");
  config.type = type.asString();
  const NodeFactory factory = _registry.node(config.type);
  if (factory == nullptr) {
    throw ConfigError(type.location(), "unknown node type " + config.type);
  }
  if (entry.has("enabled") && !entry["enabled"].asBool()) {
    return nullptr;
  }
  const ConfigValue &name = entry["name"];
  config.name = name.isNull() ? config.type : name.asString();
  if (config.name.empty()) {
    throw ConfigError(name.location(), "a node name can't be empty");
  }
  if (findNode(config.name) != nullptr) {
    throw ConfigError(name.isNull() ? entry.location() : name.location(),
                      "two nodes are named " + config.name +
                          (name.isNull() ? ": give each node of this type a name" : ": give each a different name"));
  }
  const ConfigValue &thread = entry["thread"];
  if (thread.kind() == ConfigValue::Kind::Int) {
    config.thread = std::to_string(thread.asUnsigned());
  } else if (!thread.isNull()) {
    config.thread = thread.asString();
    if (config.thread.empty()) {
      throw ConfigError(thread.location(), "a thread name can't be empty: without thread, the node runs on the "
                                           "thread that starts the engine");
    }
  }
  config.config = entry;
  if (!config.thread.empty()) {
    this->thread(config.thread); // before the node: its constructor may add pollers
  }

  std::unique_ptr<NodeBase> node;
  try {
    node = factory(*this, config);
  } catch (...) {
    // The latencies its constructor added before it failed
    std::erase_if(_latencies, [&](const LatencyEntry &entry) { return entry.node == config.name; });
    throw;
  }
  if (node == nullptr) {
    throw std::logic_error("the factory of node type " + config.type + " returned no node");
  }
  _nodes.push_back({std::move(node)});
  NodeBase *added = _nodes.back().node.get();
  // The names registered before it, by the nodes before or by its constructor
  for (size_t i = 0, known = _announced.size(); i < known; ++i) {
    tell(*added, *_announced[i]);
  }
  return added;
}

std::vector<const Dispatcher *> Engine::sortedDispatchers() const {
  std::vector<const Dispatcher *> sorted;
  for (const auto &[name, dispatcher] : _messages) {
    sorted.push_back(dispatcher.get());
  }
  std::ranges::sort(sorted, {}, &Dispatcher::name);
  return sorted;
}

std::string Engine::describeMessages() const {
  std::string text;
  for (const Dispatcher *dispatcher : sortedDispatchers()) {
    text += dispatcher->describe() + "\n";
  }
  return text;
}

void Engine::checkSymbols() {
  std::string text;
  for (const Dispatcher *dispatcher : sortedDispatchers()) {
    const auto found = _readers.find(dispatcher->name());
    const std::span<const Dispatcher::Endpoint> readers = found != _readers.end()
                                                              ? std::span<const Dispatcher::Endpoint>(found->second)
                                                              : std::span<const Dispatcher::Endpoint>();
    std::string conflict;
    const MsgSymbols symbols = dispatcher->symbols(readers, &conflict);
    if (!conflict.empty()) {
      text += "\n  " + dispatcher->name() + ": " + conflict;
      continue;
    }
    if (symbols.kind != MsgSymbols::Type) {
      continue;
    }
    // The IDs are those of one table: the one of the most derived type. Every type that has a table of its own, and
    // every node that has a table, names that one.
    const SymbolStore *table = nullptr;
    try {
      table = &symbolStoreOf(symbols.type->id, symbols.type->type);
    } catch (const std::logic_error &e) {
      text += "\n  " + dispatcher->name() + ": " + e.what();
      continue;
    }
    std::string others;
    const auto check = [&](const char *role, const Dispatcher::Endpoint &endpoint) {
      if (endpoint.symbols.kind != MsgSymbols::Type) {
        return;
      }
      const SymbolStore *own =
          endpoint.symbols.store != nullptr ? endpoint.symbols.store : findSymbolStore(endpoint.symbols.type->id);
      if (own != nullptr && own != table) {
        others += "; " + std::string(own->info().type) + " for " + Dispatcher::nameOf(role, endpoint);
      }
    };
    std::ranges::for_each(dispatcher->publishers(), [&](const Dispatcher::Endpoint &e) { check("publisher", e); });
    std::ranges::for_each(dispatcher->subscribers(), [&](const Dispatcher::Endpoint &e) { check("subscriber", e); });
    std::ranges::for_each(readers, [&](const Dispatcher::Endpoint &e) { check("reader", e); });
    if (!others.empty()) {
      text += "\n  " + dispatcher->name() + ": the table " + std::string(table->info().type) + others;
    }
  }
  if (!text.empty()) {
    throw std::invalid_argument("the publishers, subscribers and readers of these messages name symbols that don't fit "
                                "together, one table (any of its levels and versions) or NoSymbol:" +
                                text);
  }
}

void Engine::checkPublishers() const {
  std::string text;
  for (const Dispatcher *dispatcher : sortedDispatchers()) {
    if (dispatcher->publishers().empty()) {
      text += "\n  " + dispatcher->describe();
    }
  }
  if (!text.empty()) {
    throw std::invalid_argument("no publisher for these messages:" + text);
  }
}

NodeBase *Engine::findNode(std::string_view name) {
  for (const NodeEntry &entry : _nodes) {
    if (entry.node->name() == name) {
      return entry.node.get();
    }
  }
  return nullptr;
}

void Engine::setThreadOptions(const std::string &name, ThreadOptions options) {
  if (_state != State::Created) {
    throw std::logic_error("threads are set before start()");
  }
  if (_threadOptions.contains(name) || findThread(name) != nullptr) {
    throw std::invalid_argument("thread " + name + " has its options already");
  }
  _threadOptions.emplace(name, options);
}

EngineThread &Engine::thread(const std::string &name) {
  if (EngineThread *found = findThread(name)) {
    return *found;
  }
  if (_state != State::Created) {
    throw std::logic_error("thread " + name + " is created before start()");
  }
  const auto options = _threadOptions.find(name);
  _threadLocations.erase(name);
  _threads.push_back(
      std::make_unique<EngineThread>(name, options == _threadOptions.end() ? ThreadOptions{} : options->second, _log));
  return *_threads.back();
}

EngineThread *Engine::findThread(std::string_view name) {
  for (const std::unique_ptr<EngineThread> &thread : _threads) {
    if (thread->name() == name) {
      return thread.get();
    }
  }
  return nullptr;
}

void Engine::callPhase(NodeBase &node, Phase phase, const char *phaseName) {
  EngineThread *thread = node.engineThread();
  if (thread == nullptr) {
    namedPhase(node, phase, phaseName);
  } else {
    thread->call([&] { namedPhase(node, phase, phaseName); });
  }
}

util::LatencyReporter &Engine::addLatency(const NodeBase &node, std::string_view stage, LatencyOptions options) {
  if (_state != State::Created) {
    throw std::logic_error("node " + node.name() + " adds a latency after the start: in its constructor or init()");
  }
  if (!options.log && !options.publish) {
    throw std::invalid_argument("node " + node.name() + ": a latency " + std::string(stage) +
                                " that is neither logged nor published");
  }
  if (stage.empty() || stage.size() > 15) {
    throw std::invalid_argument("node " + node.name() + ": a latency stage of 1 to 15 characters, not \"" +
                                std::string(stage) + "\"");
  }
  for (const LatencyEntry &entry : _latencies) {
    if (entry.node == node.name() && entry.stage == stage) {
      throw std::invalid_argument("node " + node.name() + " has the latency " + std::string(stage) + " twice");
    }
  }
  auto reporter = std::make_unique<util::LatencyReporter>(options.buckets);
  _latencies.push_back({node.name(), node.thread(), std::string(stage), options, std::move(reporter)});
  return *_latencies.back().reporter;
}

void Engine::setLatencyConfig(LatencyConfig config) {
  if (_state != State::Created) {
    throw std::logic_error("the latency config is set before start()");
  }
  if (config.thread.empty()) {
    throw std::invalid_argument("the latency monitor needs a thread of its own");
  }
  if (config.message.empty()) {
    throw std::invalid_argument("the latency message needs a name");
  }
  if (config.interval <= util::NanoDuration::zero()) {
    throw std::invalid_argument("the latency interval must be positive");
  }
  _latencyConfig = std::move(config);
  _latencySection = true;
}

void Engine::addLatencyMonitor() {
  if (_latencies.empty() && !_latencySection) {
    return;
  }
  for (const NodeEntry &entry : _nodes) {
    if (entry.node->type() == "LatencyMonitor") {
      return;
    }
  }
  ConfigValue entry = ConfigValue::map();
  entry.set("type", "LatencyMonitor");
  entry.set("name", "latency");
  entry.set("thread", _latencyConfig.thread);
  addNode(entry);
}

void Engine::start() {
  if (_state != State::Created) {
    throw std::logic_error(_state == State::Running ? "the engine is already started"
                                                    : "a stopped engine can't start again");
  }
  addLatencyMonitor();
  _state = State::Running;
  NN_LOG_INFO(_log, "starting {} nodes", _nodes.size());
  try {
    for (const std::unique_ptr<EngineThread> &thread : _threads) {
      NN_LOG_INFO(_log, "thread {}", describe(*thread));
      thread->start();
    }
    for (NodeEntry &entry : _nodes) {
      NN_LOG_DEBUG(_log, "node {} of type {}, thread {}", entry.node->name(), entry.node->type(),
                   entry.node->thread().empty() ? std::string("of the engine") : entry.node->thread());
      callPhase(*entry.node, &NodeBase::init, "init");
    }
    for (NodeEntry &entry : _nodes) {
      callPhase(*entry.node, &NodeBase::checkRoles, "config");
    }
    checkPublishers();
    checkSymbols();
    for (const Dispatcher *dispatcher : sortedDispatchers()) {
      NN_LOG_INFO(_log, "message {}", dispatcher->describe());
      if (dispatcher->subscribers().empty()) {
        NN_LOG_WARNING(_log, "message {} has no subscriber", dispatcher->name());
      }
    }
    _dispatchersStarted = true;
    for (auto &[name, dispatcher] : _messages) {
      dispatcher->start();
    }
    for (NodeEntry &entry : _nodes) {
      entry.receiving = true;
      callPhase(*entry.node, &NodeBase::preStartReceive, "preStartReceive");
    }
    for (NodeEntry &entry : _nodes) {
      callPhase(*entry.node, &NodeBase::startReceive, "startReceive");
    }
    for (NodeEntry &entry : _nodes) {
      entry.publishing = true;
      callPhase(*entry.node, &NodeBase::preStartPublish, "preStartPublish");
    }
    for (NodeEntry &entry : _nodes) {
      callPhase(*entry.node, &NodeBase::startPublish, "startPublish");
    }
  } catch (const std::exception &e) {
    NN_LOG_ERROR(_log, "start failed: {}", e.what());
    std::exception_ptr ignored; // the error of start() matters more
    stopNodes(ignored);
    throw;
  } catch (...) {
    NN_LOG_ERROR(_log, "start failed");
    std::exception_ptr ignored;
    stopNodes(ignored);
    throw;
  }
  NN_LOG_INFO(_log, "started");
}

void Engine::fail(const NodeBase &node, std::string_view why) {
  std::function<void()> callback;
  {
    std::lock_guard lock(_failLock);
    if (!_failure.empty()) {
      return;
    }
    _failure = "node " + node.name() + ": " + std::string(why);
    callback = _onFail;
  }
  NN_LOG_ERROR(_log, "{}: the engine stops", failure());
  log::flush(_log);
  if (callback) {
    callback();
  }
}

void Engine::onFail(std::function<void()> callback) {
  if (_state != State::Created) {
    throw std::logic_error("Engine::onFail() after start()");
  }
  std::lock_guard lock(_failLock);
  _onFail = std::move(callback);
}

std::string Engine::failure() const {
  std::lock_guard lock(_failLock);
  return _failure;
}

void Engine::stop() {
  std::exception_ptr error;
  stopNodes(error);
  if (error) {
    std::rethrow_exception(error);
  }
}

void Engine::stopNodes(std::exception_ptr &error) {
  if (_state != State::Running) {
    return;
  }
  _state = State::Stopped;
  NN_LOG_INFO(_log, "stopping");
  const auto run = [&](bool NodeEntry::*side, Phase phase, const char *phaseName) {
    for (auto it = _nodes.rbegin(); it != _nodes.rend(); ++it) {
      if (!((*it).*side)) {
        continue;
      }
      try {
        callPhase(*it->node, phase, phaseName);
      } catch (const std::exception &e) {
        NN_LOG_ERROR(_log, "{}", e.what());
        if (!error) {
          error = std::current_exception();
        }
      }
    }
  };
  run(&NodeEntry::publishing, &NodeBase::preStopPublish, "preStopPublish");
  run(&NodeEntry::publishing, &NodeBase::stopPublish, "stopPublish");
  run(&NodeEntry::receiving, &NodeBase::preStopReceive, "preStopReceive");
  run(&NodeEntry::receiving, &NodeBase::stopReceive, "stopReceive");
  // What the nodes closed finishes closing on their threads
  for (auto it = _threads.rbegin(); it != _threads.rend(); ++it) {
    (*it)->stop();
  }
  NN_LOG_INFO(_log, "stopped");
  log::flush(_log);
}

} // namespace native::engine
