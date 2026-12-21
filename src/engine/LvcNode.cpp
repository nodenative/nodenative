#include "native/engine/LvcNode.hpp"

#include <algorithm>
#include <stdexcept>

namespace native::engine {

namespace {

const ConfigValue &lvcParams(const NodeBase &node) {
  const ConfigValue &params = node.params();
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? node.config().location() : params.location(),
                      "an LVC needs params: symbols and messages");
  }
  for (const std::string &key : params.keys()) {
    if (key != "symbols" && key != "messages" && key != "copies" && key != "shm") {
      throw ConfigError(params[key].location(),
                        "unknown key " + key + " in the params of an LVC: symbols, messages, copies, shm");
    }
  }
  return params;
}

uint64_t symbolCapacity(NodeBase &node) {
  const ConfigValue &symbols = lvcParams(node).at("symbols");
  const std::string &type = symbols.asString();
  const RecordInfo *info = node.engine().registry().symbol(type);
  if (info == nullptr) {
    throw ConfigError(symbols.location(), "unknown symbol type " + type);
  }
  try {
    return node.engine().symbolStoreOf(info->id, info->type).capacity();
  } catch (const std::logic_error &e) {
    throw ConfigError(symbols.location(), e.what());
  }
}

uint32_t readCopies(const NodeBase &node) {
  const ConfigValue &copies = lvcParams(node)["copies"];
  if (copies.isNull()) {
    return 2;
  }
  const uint64_t value = copies.asUnsigned(util::LastValueCache::MaxCopies);
  if (value == 0) {
    throw ConfigError(copies.location(), "copies: from 1 to 4");
  }
  return uint32_t(value);
}

bool readShm(NodeBase &node) {
  const ConfigValue &shm = lvcParams(node)["shm"];
  if (shm.isNull() || !shm.asBool()) {
    return false;
  }
  if (node.engine().sharedMemory() == nullptr) {
    throw ConfigError(shm.location(), "lvc " + node.name() + " is in shared memory: the config needs shm: true");
  }
  return true;
}

std::string threadName(const Dispatcher::Endpoint &endpoint) {
  return endpoint.node == nullptr ? std::string() : endpoint.node->thread();
}

std::string join(const std::vector<std::string> &names) {
  std::string text;
  for (const std::string &name : names) {
    text += (text.empty() ? "" : ", ") + name;
  }
  return text.empty() ? std::string("none") : text;
}

} // namespace

// LvcSubscriber

LvcSubscriber::LvcSubscriber(LvcNode *lvc, NodeBase *node, std::string message)
    : _lvc(lvc), _node(node), _message(std::move(message)) {
  _lvc->_subscribers.push_back(this);
}

LvcSubscriber::LvcSubscriber(LvcSubscriber &&other) noexcept
    : _lvc(std::exchange(other._lvc, nullptr)), _node(other._node), _message(std::move(other._message)),
      _reader(std::exchange(other._reader, std::nullopt)), _cells(std::exchange(other._cells, 0)), _id(other._id),
      _version(other._version), _valueSize(other._valueSize) {
  if (_lvc != nullptr) {
    std::ranges::replace(_lvc->_subscribers, &other, this);
  }
}

LvcSubscriber &LvcSubscriber::operator=(LvcSubscriber &&other) noexcept {
  if (this != &other) {
    reset();
    _lvc = std::exchange(other._lvc, nullptr);
    _node = other._node;
    _message = std::move(other._message);
    _reader = std::exchange(other._reader, std::nullopt);
    _cells = std::exchange(other._cells, 0);
    _id = other._id;
    _version = other._version;
    _valueSize = other._valueSize;
    if (_lvc != nullptr) {
      std::ranges::replace(_lvc->_subscribers, &other, this);
    }
  }
  return *this;
}

void LvcSubscriber::reset() {
  if (_lvc != nullptr) {
    std::erase(_lvc->_subscribers, this);
    _lvc = nullptr;
  }
  _reader.reset();
  _cells = 0; // read() and version() find nothing
}

void LvcSubscriber::wrongType(const MsgInfo &info) const {
  if (_reader == std::nullopt) {
    throw std::logic_error("node " + (_node ? _node->name() : std::string("?")) + " reads " + _message +
                           " from a last value cache that didn't start, or was removed");
  }
  if (info.id != _id) {
    throw std::logic_error("node " + _node->name() + " reads " + _message + " as " + std::string(info.type) +
                           ", the message has another type");
  }
  throw std::logic_error("node " + _node->name() + " reads " + _message + " in " + describeRecord(info) +
                         ", newer than the message name, version " + std::to_string(_version));
}

// LvcNode

LvcNode::LvcNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _filter(MessageFilter::fromConfig(lvcParams(*this).at("messages"))),
      _symbolType(lvcParams(*this).at("symbols").asString()), _cells(symbolCapacity(*this)), _copies(readCopies(*this)),
      _shm(readShm(*this)) {
  if (_cells > UINT32_MAX) {
    throw ConfigError(lvcParams(*this).at("symbols").location(),
                      "a symbol table of " + std::to_string(_cells) + " symbols, an LVC has at most 2^32 cells");
  }
}

LvcNode::~LvcNode() {
  for (LvcSubscriber *subscriber : _subscribers) {
    subscriber->_lvc = nullptr;
    subscriber->_reader.reset();
    subscriber->_cells = 0;
  }
}

LvcNode::Cache *LvcNode::find(std::string_view message) {
  for (Cache &cache : _caches) {
    if (cache.dispatcher->name() == message) {
      return &cache;
    }
  }
  return nullptr;
}

const util::LastValueCache *LvcNode::cache(std::string_view message) const {
  Cache *cache = const_cast<LvcNode *>(this)->find(message);
  return cache != nullptr ? cache->lvc.get() : nullptr;
}

std::vector<std::string> LvcNode::messages() const {
  std::vector<std::string> names;
  for (const Cache &cache : _caches) {
    names.push_back(cache.dispatcher->name());
  }
  return names;
}

std::string LvcNode::describe() const {
  std::string text = "lvc " + name() + " (symbols " + _symbolType + ", " + std::to_string(_cells) + " cells, " +
                     std::to_string(_copies) + " copies" + (_shm ? ", in shared memory" : "") + "):";
  if (_caches.empty()) {
    return text + " no message";
  }
  for (const Cache &cache : _caches) {
    std::vector<std::string> publishers, readers;
    for (const Dispatcher::Endpoint &publisher : cache.dispatcher->publishers()) {
      publishers.push_back(publisher.node != nullptr ? publisher.node->name() : "?");
    }
    for (const LvcSubscriber *subscriber : _subscribers) {
      if (subscriber->_message == cache.dispatcher->name() &&
          std::ranges::find(readers, subscriber->_node->name()) == readers.end()) {
        readers.push_back(subscriber->_node->name());
      }
    }
    text += (&cache == &_caches.front() ? " " : "; ") + cache.dispatcher->name() + " published by " +
            join(publishers) + ", read by " + join(readers);
  }
  return text;
}

void LvcNode::onRegisterMsg(Dispatcher &dispatcher) {
  if (!_filter.matches(dispatcher.name()) || find(dispatcher.name()) != nullptr) {
    return;
  }
  _caches.push_back({this, &dispatcher, {}, nullptr, std::nullopt});
  dispatcher.subscribe(dispatcher.info(), &LvcNode::forward, &_caches.back(), this);
  NN_LOG_DEBUG(logger(), "keeps the last {} of each symbol", dispatcher.name());
}

LvcSubscriber LvcNode::addSubscriber(NodeBase &node, std::string_view message) {
  return LvcSubscriber(this, &node, std::string(message));
}

void LvcNode::preStartReceive() {
  if (_caches.empty()) {
    throw std::invalid_argument("lvc " + name() + " keeps no message: no message name with a publisher matches " +
                                _filter.describe());
  }
  if (_subscribers.empty() && !_shm) {
    throw std::invalid_argument("lvc " + name() +
                                " has no subscriber: nodes get one with Engine::addLvcSubscriber(), other processes "
                                "with shm: true");
  }
  for (const LvcSubscriber *subscriber : _subscribers) {
    if (find(subscriber->_message) == nullptr) {
      throw std::invalid_argument("node " + subscriber->_node->name() + " reads " + subscriber->_message + " from lvc " +
                                  name() + ", which has no publisher of it: it keeps " + join(messages()));
    }
  }
  for (Cache &cache : _caches) {
    const Dispatcher &dispatcher = *cache.dispatcher;
    const uint64_t valueSize = requiredSize(dispatcher.info(), dispatcher.capacities().data());
    if (valueSize > (uint64_t(1) << 30)) {
      throw std::invalid_argument("lvc " + name() + ": message " + dispatcher.name() + " of " +
                                  std::to_string(valueSize) + " bytes, at most 1 GiB");
    }
    cache.lvc = std::make_unique<util::LastValueCache>(dispatcher.name(), uint32_t(_cells), uint32_t(valueSize),
                                                       _copies);
    // One publisher per publishing thread: several lock the cells
    std::vector<std::string> threads;
    for (const Dispatcher::Endpoint &publisher : dispatcher.publishers()) {
      const std::string thread = threadName(publisher);
      if (std::ranges::find(threads, thread) == threads.end()) {
        threads.push_back(thread);
        auto handle = cache.lvc->addPublisher(thread.empty() ? "(engine)" : thread);
        if (!cache.publisher) {
          cache.publisher = handle; // the handles of one cache are the same
        }
      }
    }
    for (LvcSubscriber *subscriber : _subscribers) {
      if (subscriber->_message == dispatcher.name()) {
        // A node may read a name twice: its second reader is "node#2"
        std::string reader = subscriber->_node->name();
        const std::vector<std::string> known = cache.lvc->subscribers();
        for (int n = 2; std::ranges::find(known, reader) != known.end(); ++n) {
          reader = subscriber->_node->name() + "#" + std::to_string(n);
        }
        subscriber->_reader = cache.lvc->addSubscriber(reader);
        subscriber->_cells = _cells;
        subscriber->_id = dispatcher.info().id;
        subscriber->_version = dispatcher.info().version;
        subscriber->_valueSize = uint32_t(valueSize);
      }
    }
    if (_shm) {
      startShared(cache);
    } else {
      cache.lvc->start();
    }
  }
  NN_LOG_INFO(logger(), "{}", describe());
}

void LvcNode::startShared(Cache &cache) {
  const Dispatcher &dispatcher = *cache.dispatcher;
  cache.segment = engine().sharedMemory()->create(SharedMemory::fileName({"lvc", name(), dispatcher.name()}),
                                                  ShmKind::Lvc, cache.lvc->memoryBytes());
  ShmHeader &header = cache.segment.header();
  header.setRecord(dispatcher.info(), dispatcher.capacities().data());
  ShmHeader::setText(header.node, sizeof(header.node), name());
  ShmHeader::setText(header.name, sizeof(header.name), dispatcher.name());
  const RecordInfo &symbols = engine().symbolStoreOf(engine().registry().symbol(_symbolType)->id, _symbolType).info();
  header.symbolType = symbols.id;
  ShmHeader::setText(header.symbolTypeName, sizeof(header.symbolTypeName), symbols.type);
  header.params[0] = _cells;
  header.params[1] = cache.lvc->valueSize();
  header.params[2] = _copies;
  cache.lvc->start(cache.segment.payload());
  cache.segment.ready();
}

void LvcNode::forward(void *context, SymbolId symbol, const void *msg) {
  Cache &cache = *static_cast<Cache *>(context);
  if (symbol >= cache.node->_cells) [[unlikely]] {
    return;
  }
  const MsgInfo &info = cache.dispatcher->info();
  if (info.dims == 0) {
    // The publisher's struct is the version of the name or a newer one: its start is the message
    cache.publisher->publish(uint32_t(symbol), msg, info.size);
    return;
  }
  // A vector message: compact it in a buffer of the thread first
  uint32_t counts[MaxDims];
  const Dim *dims = dimsOf(info, msg);
  for (uint32_t k = 0; k < info.dims; ++k) {
    counts[k] = dims[k].count;
  }
  const uint64_t size = requiredSize(info, counts);
  thread_local std::vector<uint64_t> buffer;
  if (buffer.size() * 8 < size) [[unlikely]] {
    buffer.resize((size + 7) / 8);
  }
  convertRecord(info.size, info, msg, buffer.data());
  cache.publisher->publish(uint32_t(symbol), buffer.data(), uint32_t(size));
}

LvcSubscriber Engine::addLvcSubscriber(NodeBase *node, std::string_view message) {
  if (node == nullptr) {
    throw std::invalid_argument("addLvcSubscriber needs the node that reads");
  }
  if (_dispatchersStarted) {
    throw std::logic_error("node " + node->name() + " adds a reader of " + std::string(message) +
                           " after the start: only in its constructor or init()");
  }
  LvcNode *found = nullptr;
  for (const NodeEntry &entry : _nodes) {
    auto *lvc = dynamic_cast<LvcNode *>(entry.node.get());
    if (lvc == nullptr || !lvc->filter().matches(message)) {
      continue;
    }
    if (found != nullptr) {
      throw std::logic_error("node " + node->name() + " reads " + std::string(message) + ", which the LVC nodes " +
                             found->name() + " and " + lvc->name() + " both keep");
    }
    found = lvc;
  }
  if (found == nullptr) {
    throw std::logic_error("node " + node->name() + " reads " + std::string(message) +
                           ", which no LVC node keeps: ask in init() if the LVC node comes later in the config");
  }
  return found->addSubscriber(*node, message);
}

} // namespace native::engine
