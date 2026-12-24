#include "native/engine/LvcNode.hpp"

#include "NodeParams.hpp"
#include "native/util/Cpu.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace native::engine {

namespace {

const ConfigValue &lvcParams(const NodeBase &node) {
  const ConfigValue &params = node.params();
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? node.config().location() : params.location(),
                      "an LVC needs params: symbols and messages");
  }
  for (const std::string &key : params.keys()) {
    if (key != "symbols" && key != "messages" && key != "copies" && key != "shm" && key != "from") {
      throw ConfigError(params[key].location(),
                        "unknown key " + key + " in the params of an LVC: symbols, messages, copies, shm, from");
    }
  }
  if (params.has("from")) {
    for (const char *key : {"copies", "shm"}) {
      if (params.has(key)) {
        throw ConfigError(params[key].location(), std::string(key) + ": an LVC with from keeps no cell of its own");
      }
    }
  }
  return params;
}

MessageFilter readFilter(const NodeBase &node) {
  const ConfigValue &params = lvcParams(node);
  if (!params.has("messages") && params.has("from")) {
    return MessageFilter({"/.*/"}); // every name of the other LVC
  }
  return MessageFilter::fromConfig(params.at("messages"));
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

constexpr auto CheckEvery = std::chrono::seconds(1); // whether the instance still runs, or runs again
constexpr auto RetryAfterError = std::chrono::seconds(10);

std::string join(const std::vector<std::string> &names) {
  std::string text;
  for (const std::string &name : names) {
    text += (text.empty() ? "" : ", ") + name;
  }
  return text.empty() ? std::string("none") : text;
}

} // namespace

// LvcRemoteSymbols

SymbolId detail::LvcRemoteSymbols::resolve(SymbolId local) const {
  const RecordInfo &info = _store->info();
  if (local >= _store->size()) {
    return UndefinedSymbol; // not an ID of the table yet
  }
  std::lock_guard lock(_lock);
  const uint64_t entry = _map[local].load(std::memory_order_relaxed);
  if ((entry & Found) != 0) {
    return entry & ~Found;
  }
  // Its new symbols, up to its size, which it stored after them
  const uint64_t size = std::min(_size->load(std::memory_order_acquire), _capacity);
  const auto *slots = static_cast<const std::byte *>(_segment.payload());
  const auto keyOf = [&](SymbolId remote) {
    // The fields in the version of the table, like SymbolStore::internRecord()
    std::memset(_key.data(), 0, info.size);
    std::memcpy(_key.data(), slots + remote * _slotSize, std::min(_prefix, info.size));
    return static_cast<const void *>(_key.data());
  };
  for (; _scanned < size; ++_scanned) {
    if (validRecord(_dims, _dims != 0 ? info.dimsOffset : 0, _recordSize, slots + _scanned * _slotSize, _slotSize)) {
      _index.emplace(info.symbolHash(keyOf(_scanned)), _scanned);
    }
  }
  const void *symbol = _store->slot(local);
  const auto [first, last] = _index.equal_range(info.symbolHash(symbol));
  for (auto it = first; it != last; ++it) {
    if (info.symbolEqual(keyOf(it->second), symbol)) {
      _map[local].store(Found | it->second, std::memory_order_release);
      return it->second;
    }
  }
  _map[local].store(_scanned, std::memory_order_release); // looked at again when its table grows
  return UndefinedSymbol;
}

// LvcRemoteCells

util::LastValueCache::Value
detail::LvcRemoteCells::readConverted(uint32_t remote, void *out, uint32_t capacity, uint64_t known) const {
  const RecordInfo &to = *convertTo;
  if (to.dims == 0 && capacity >= to.size) {
    // No arrays: the older record is the beginning of the newer one, copied into out, which upgrade() completes
    const util::LastValueCache::Value value =
        reader->tryReadChanged(remote, out, recordSize, LvcRemoteName::ReadAttempts, known);
    if (value.size == UINT32_MAX) [[unlikely]] {
      return {0, 0}; // its publisher died in the middle of a write
    }
    if (value.version == 0 || value.version == known) {
      return value;
    }
    const uint32_t copied = std::min(value.size, recordSize);
    std::memset(static_cast<std::byte *>(out) + copied, 0, to.size - copied);
    if (to.upgrade != nullptr) {
      to.upgrade(out, version);
    }
    return {value.version, to.size};
  }
  // The buffers of the thread grow at its first reads, not at the next ones
  thread_local std::vector<uint64_t> raw, converted;
  const uint32_t rawSize = cache->valueSize();
  if (raw.size() * 8 < rawSize) [[unlikely]] {
    raw.resize((rawSize + 7) / 8);
  }
  const util::LastValueCache::Value value =
      reader->tryReadChanged(remote, raw.data(), rawSize, LvcRemoteName::ReadAttempts, known);
  if (value.size == UINT32_MAX) [[unlikely]] {
    return {0, 0}; // its publisher died in the middle of a write
  }
  if (value.version == 0 || value.version == known) {
    return value;
  }
  if (!validRecord(to.dims, to.dimsOffset, recordSize, raw.data(), value.size)) [[unlikely]] {
    return {0, 0};
  }
  uint32_t counts[MaxDims];
  const Dim *dims = dimsOf(to, raw.data()); // at the same place in all versions
  for (uint32_t k = 0; k < to.dims; ++k) {
    counts[k] = dims[k].count;
  }
  const uint64_t size = requiredSize(to, counts);
  if (size <= capacity) {
    convertRecord(recordSize, version, to, raw.data(), out);
  } else {
    if (converted.size() * 8 < size) {
      converted.resize((size + 7) / 8);
    }
    convertRecord(recordSize, version, to, raw.data(), converted.data());
    std::memcpy(out, converted.data(), capacity);
  }
  return {value.version, uint32_t(size)};
}

// LvcSubscriber

LvcSubscriber::LvcSubscriber(LvcNode *lvc, NodeBase *node, std::string message)
    : _lvc(lvc), _node(node), _message(std::move(message)) {
  _lvc->_subscribers.push_back(this);
}

LvcSubscriber::LvcSubscriber(LvcSubscriber &&other) noexcept
    : _lvc(std::exchange(other._lvc, nullptr)), _node(other._node), _message(std::move(other._message)),
      _reader(std::exchange(other._reader, std::nullopt)), _from(std::exchange(other._from, nullptr)),
      _cells(std::exchange(other._cells, 0)), _id(other._id), _version(other._version), _valueSize(other._valueSize) {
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
    _from = std::exchange(other._from, nullptr);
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
  _from = nullptr;
  _cells = 0; // read() and version() find nothing
}

void LvcCycleCache::prepare() {
  if (_open) {
    throw std::logic_error("node " + (_subscriber._node ? _subscriber._node->name() : std::string("?")) +
                           " begins a cycle of " + _subscriber._message + " while another one is open");
  }
  const void *source = current();
  if (source == nullptr) {
    _subscriber.wrongType(MsgInfo{}); // didn't start, or was removed
  }
  // The first cycle, or the other instance runs again: its versions start again, so every symbol is read again
  const uint64_t cells = _subscriber._cells;
  const uint32_t valueSize = _subscriber._valueSize;
  const uint64_t stride = sizeof(Entry) + util::detail::align8(valueSize);
  if (!_entries || cells != _cells || stride != _stride) {
    _entries = util::detail::alignedBytes((cells + 1) * stride);
  } else {
    std::memset(_entries.get(), 0, (cells + 1) * stride);
  }
  _cells = cells;
  _stride = stride;
  _valueSize = valueSize;
  _source = source;
  _remote = _subscriber._from != nullptr ? static_cast<const detail::LvcRemoteCells *>(source) : nullptr;
}

void LvcCycleCache::settle(Entry &e, util::LastValueCache::Value value) {
  if (value.version != e.version) {
    e.version = value.version;
    e.size = value.size;
    if (value.version == 0) [[unlikely]] {
      std::memset(e.value(), 0, _valueSize); // the symbol has no message in this run of the other instance
    }
    ++_copies;
  } else {
    ++_unchanged;
  }
}

void LvcCycleCache::read(Entry &e, SymbolId symbol) {
  if (_remote != nullptr && _remote->convertTo != nullptr) [[unlikely]] {
    readConverted(e, symbol); // in a function of its own: the copy below keeps its registers
    return;
  }
  e.cycle = _cycle;
  e.previous = e.version;
  util::LastValueCache::Value value{0, 0};
  if (_remote == nullptr) {
    value = _subscriber._reader->readChanged(uint32_t(symbol), e.value(), _valueSize, e.version);
  } else if (const SymbolId remote = _remote->symbols->remote(symbol); remote < _remote->cells) {
    value = _remote->reader->tryReadChanged(uint32_t(remote), e.value(), _valueSize,
                                            detail::LvcRemoteName::ReadAttempts, e.version);
    if (value.size == UINT32_MAX) [[unlikely]] {
      value = {0, 0}; // its publisher died in the middle of a write
    }
  }
  settle(e, value);
}

NN_NOINLINE void LvcCycleCache::readConverted(Entry &e, SymbolId symbol) {
  e.cycle = _cycle;
  e.previous = e.version;
  util::LastValueCache::Value value{0, 0};
  if (const SymbolId remote = _remote->symbols->remote(symbol); remote < _remote->cells) {
    value = _remote->readConverted(uint32_t(remote), e.value(), _valueSize, e.version);
  }
  settle(e, value);
}

void LvcSubscriber::wrongType(const MsgInfo &info) const {
  if (_reader == std::nullopt && _from == nullptr) {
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

/// The other instance, and the thread that watches it
struct LvcNode::From {
  std::string instance, node, dir;
  util::NanoDuration wait;
  SymbolStore *store; // the local table
  std::thread thread;
  std::mutex mutex;
  std::condition_variable wake;
  bool stopping = false;
};

/// One run of the other instance: its symbols, and the cells of each name of _names
struct LvcNode::Run {
  detail::LvcRemoteSymbols symbols;
  std::deque<detail::LvcRemoteCells> cells;
};

LvcNode::LvcNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _filter(readFilter(*this)), _symbolType(lvcParams(*this).at("symbols").asString()),
      _cells(symbolCapacity(*this)), _copies(readCopies(*this)), _shm(readShm(*this)) {
  const ConfigValue &params = lvcParams(*this);
  if (_cells > UINT32_MAX) {
    throw ConfigError(params.at("symbols").location(),
                      "a symbol table of " + std::to_string(_cells) + " symbols, an LVC has at most 2^32 cells");
  }
  if (!params.has("from")) {
    return;
  }
  const ConfigValue &from = params["from"];
  if (from.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(from.location(), "from: the instance and the LVC node to read, {instance: md, node: prices}");
  }
  for (const std::string &key : from.keys()) {
    if (key != "instance" && key != "node" && key != "wait" && key != "dir") {
      throw ConfigError(from[key].location(), "unknown key " + key + " in from: instance, node, wait, dir");
    }
  }
  _from = std::make_unique<From>();
  _from->instance = from.at("instance").asString();
  _from->node = from.at("node").asString();
  _from->wait = from.has("wait") ? readInterval(from, "wait", {}) : util::NanoDuration::zero();
  if (from.has("dir")) {
    _from->dir = from["dir"].asString();
  } else {
    _from->dir = engine.sharedMemory() != nullptr ? engine.sharedMemory()->dir() : SharedMemory::defaultDir();
  }
  const RecordInfo *info = engine.registry().symbol(_symbolType);
  _from->store = &engine.symbolStoreOf(info->id, info->type);
}

LvcNode::~LvcNode() {
  stopReceive();
  for (LvcSubscriber *subscriber : _subscribers) {
    subscriber->_lvc = nullptr;
    subscriber->_reader.reset();
    subscriber->_from = nullptr;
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
  for (const detail::LvcRemoteName &remote : _names) {
    names.push_back(remote.name);
  }
  return names;
}

std::string LvcNode::describe() const {
  const auto readers = [&](const std::string &message) {
    std::vector<std::string> nodes;
    for (const LvcSubscriber *subscriber : _subscribers) {
      if (subscriber->_message == message && std::ranges::find(nodes, subscriber->_node->name()) == nodes.end()) {
        nodes.push_back(subscriber->_node->name());
      }
    }
    return join(nodes);
  };
  if (_from != nullptr) {
    std::string text = "lvc " + name() + " (symbols " + _symbolType + ", from lvc " + _from->node + " of instance " +
                       _from->instance + "):";
    for (const detail::LvcRemoteName &remote : _names) {
      text += (&remote == &_names.front() ? " " : "; ") + remote.name + " read by " + readers(remote.name);
    }
    return _names.empty() ? text + " no message" : text;
  }
  std::string text = "lvc " + name() + " (symbols " + _symbolType + ", " + std::to_string(_cells) + " cells, " +
                     std::to_string(_copies) + " copies" + (_shm ? ", in shared memory" : "") + "):";
  if (_caches.empty()) {
    return text + " no message";
  }
  for (const Cache &cache : _caches) {
    std::vector<std::string> publishers;
    for (const Dispatcher::Endpoint &publisher : cache.dispatcher->publishers()) {
      publishers.push_back(publisher.node != nullptr ? publisher.node->name() : "?");
    }
    text += (&cache == &_caches.front() ? " " : "; ") + cache.dispatcher->name() + " published by " + join(publishers) +
            ", read by " + readers(cache.dispatcher->name());
  }
  return text;
}

void LvcNode::onRegisterMsg(Dispatcher &dispatcher) {
  if (_from != nullptr || !_filter.matches(dispatcher.name()) || find(dispatcher.name()) != nullptr) {
    return;
  }
  _caches.push_back({this, &dispatcher, {}, nullptr, std::nullopt});
  dispatcher.subscribe(dispatcher.info(), MsgSymbols::ofOrNone(*readSymbols(engine(), lvcParams(*this))),
                       &LvcNode::forward, &_caches.back(), this);
  NN_LOG_DEBUG(logger(), "keeps the last {} of each symbol", dispatcher.name());
}

LvcSubscriber LvcNode::addSubscriber(NodeBase &node, std::string_view message) {
  return LvcSubscriber(this, &node, std::string(message));
}

void LvcNode::preStartReceive() {
  if (_from != nullptr) {
    startRemote();
    return;
  }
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

void LvcNode::startRemote() {
  if (_subscribers.empty()) {
    throw std::invalid_argument("lvc " + name() + " has no subscriber: nodes get one with Engine::addLvcSubscriber()");
  }
  for (const LvcSubscriber *subscriber : _subscribers) {
    if (std::ranges::find(_names, subscriber->_message, &detail::LvcRemoteName::name) == _names.end()) {
      _names.emplace_back().name = subscriber->_message;
    }
  }
  const auto deadline = std::chrono::steady_clock::now() + _from->wait;
  for (;;) {
    const std::string missing = attach(true);
    if (missing.empty()) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error(
          "lvc " + name() + ": " + missing +
          (_from->wait > util::NanoDuration::zero() ? " after " + util::formatDuration(_from->wait) : ""));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  for (LvcSubscriber *subscriber : _subscribers) {
    const auto remote = std::ranges::find(_names, subscriber->_message, &detail::LvcRemoteName::name);
    subscriber->_from = &*remote;
    subscriber->_cells = _cells;
    subscriber->_id = remote->type;
    subscriber->_version = remote->readVersion;
    subscriber->_valueSize = remote->valueSize;
  }
  NN_LOG_INFO(logger(), "{}", describe());
}

std::string LvcNode::attach(bool first) {
  const From &from = *_from;
  const std::string of = "lvc " + from.node + " of instance " + from.instance;
  if (!sharedMemoryRunning(from.dir, from.instance)) {
    return "instance " + from.instance + " doesn't run: no shared memory of it in " + from.dir;
  }
  const std::string folder = SharedMemory::folder(from.dir, from.instance);
  auto run = std::make_unique<Run>();
  std::string symbolTypeName;
  for (const detail::LvcRemoteName &remote : _names) {
    detail::LvcRemoteCells &cells = run->cells.emplace_back();
    try {
      cells.segment = ShmSegment::open(folder + "/" + SharedMemory::fileName({"lvc", from.node, remote.name}));
    } catch (const std::system_error &) {
      return of + " has no " + remote.name + " in shared memory";
    }
    const ShmHeader &header = cells.segment.header();
    if (header.state.load(std::memory_order_acquire) != ShmState::Running) {
      return of + " doesn't run yet";
    }
    if (header.kind != ShmKind::Lvc || header.params[0] > UINT32_MAX || header.params[1] > (uint64_t(1) << 30) ||
        header.params[2] == 0 || header.params[2] > util::LastValueCache::MaxCopies) {
      throw std::runtime_error(cells.segment.path() + ": not an LVC");
    }
    cells.cache = std::make_unique<util::LastValueCache>(remote.name, uint32_t(header.params[0]),
                                                         uint32_t(header.params[1]), uint32_t(header.params[2]));
    if (cells.cache->memoryBytes() > cells.segment.payloadSize()) {
      throw std::runtime_error(cells.segment.path() + ": not an LVC");
    }
    cells.cells = header.params[0];
    const std::string type(header.text(header.typeName));
    const RecordInfo *info = engine().registry().message(type);
    if (info == nullptr || info->id != header.type || info->dims != header.dims) {
      throw std::runtime_error("message " + remote.name + " of " + of + " has type " + type +
                               ", which this process doesn't " +
                               (info == nullptr ? "register" : "register with the same layout"));
    }
    if (!first && (header.type != remote.type || header.version < remote.typeVersion)) {
      throw std::runtime_error("message " + remote.name + " of " + of + " has another type or an older version, " +
                               describeRecord(*info) + ": restart this engine");
    }
    // The local version of the name: the config's, else the newest one this process registers. Older records of the
    // run are converted to it.
    const Dispatcher *dispatcher = engine().findDispatcher(remote.name);
    const RecordInfo &local = dispatcher != nullptr ? dispatcher->info() : *info;
    if (local.id != header.type) {
      throw std::runtime_error("message " + remote.name + " of " + of + " has type " + type + ", here it is " +
                               std::string(local.type));
    }
    cells.version = header.version;
    cells.recordSize = header.recordSize;
    cells.convertTo = header.version < local.version ? &local : nullptr;
    symbolTypeName = header.text(header.symbolTypeName); // ours, or another level of the hierarchy: checked below
    cells.reader = cells.cache->addSubscriber(name());
    cells.cache->attach(cells.segment.payload());
    cells.symbols = &run->symbols;
  }
  // Its symbols
  detail::LvcRemoteSymbols &symbols = run->symbols;
  try {
    symbols._segment = ShmSegment::open(folder + "/" + SharedMemory::fileName({"symbols", symbolTypeName}));
  } catch (const std::system_error &) {
    return "instance " + from.instance + " has no symbol table " + symbolTypeName + " in shared memory";
  }
  const ShmHeader &header = symbols._segment.header();
  const RecordInfo &info = from.store->info();
  if (header.kind != ShmKind::Symbols || header.params[0] * header.params[1] > symbols._segment.payloadSize()) {
    throw std::runtime_error(symbols._segment.path() + ": not a symbol table");
  }
  // Its type, or another level of the hierarchy of ours: the start of its struct that both have
  const uint32_t prefix = sharedPrefix(symbols._segment, info);
  const bool arrays = info.dims != 0 && prefix >= info.dimsOffset + info.dims * sizeof(Dim);
  if (prefix == 0 || (arrays && header.dims != info.dims)) {
    throw std::runtime_error(of + " has symbols " + symbolTypeName + ", not " + std::string(info.type) +
                             " like the local table, nor a level of its hierarchy with the same identity");
  }
  symbols._prefix = prefix;
  symbols._dims = arrays ? info.dims : 0;
  symbols._store = from.store;
  symbols._size = &header.counters[0];
  symbols._capacity = header.params[0];
  symbols._slotSize = header.params[1];
  symbols._recordSize = header.recordSize;
  symbols._map = std::make_unique<std::atomic<uint64_t>[]>(_cells); // 0: not found among 0 symbols
  symbols._key.resize((info.size + 7) / 8);
  // The readers switch to it
  for (size_t i = 0; i < _names.size(); ++i) {
    detail::LvcRemoteName &remote = _names[i];
    const ShmHeader &cells = run->cells[i].segment.header();
    if (first) {
      const detail::LvcRemoteCells &runCells = run->cells[i];
      remote.type = cells.type;
      remote.typeVersion = cells.version;
      remote.dims = cells.dims;
      remote.readVersion = cells.version;
      remote.valueSize = runCells.cache->valueSize();
      if (runCells.convertTo != nullptr) {
        remote.readVersion = runCells.convertTo->version;
        remote.valueSize = std::max(remote.valueSize, uint32_t(requiredSize(*runCells.convertTo, cells.maxDims)));
      }
    }
    remote.current.store(&run->cells[i], std::memory_order_release);
  }
  _runs.push_back(std::move(run));
  _attaches.fetch_add(1, std::memory_order_relaxed);
  _attached.store(true, std::memory_order_release);
  NN_LOG_INFO(logger(), "reads {} in shared memory, symbols {}", of, symbolTypeName);
  return {};
}

bool LvcNode::runs(const Run &run) const {
  // Its cells are Stopped when its node is gone; its lock is free when its process ended, however it ended; when it
  // ended without stopping its cells and runs again, its cells are a new file
  for (const detail::LvcRemoteCells &cells : run.cells) {
    if (cells.segment.header().state.load(std::memory_order_acquire) != ShmState::Running) {
      return false;
    }
  }
  return sharedMemoryRunning(_from->dir, _from->instance) && run.cells.front().segment.atPath();
}

void LvcNode::startReceive() {
  if (_from != nullptr) {
    _from->thread = std::thread([this] { watch(); });
  }
}

void LvcNode::stopReceive() {
  if (_from == nullptr || !_from->thread.joinable()) {
    return;
  }
  {
    std::lock_guard lock(_from->mutex);
    _from->stopping = true;
  }
  _from->wake.notify_all();
  _from->thread.join();
}

void LvcNode::watch() {
  std::unique_lock lock(_from->mutex);
  auto wait = std::chrono::steady_clock::duration(CheckEvery);
  while (!_from->wake.wait_for(lock, wait, [this] { return _from->stopping; })) {
    wait = CheckEvery;
    if (_attached.load(std::memory_order_relaxed)) {
      if (!runs(*_runs.back())) {
        _attached.store(false, std::memory_order_release);
        NN_LOG_WARNING(logger(), "instance {} stopped: its last values are read until it runs again", _from->instance);
      }
      continue;
    }
    try {
      attach(false);
    } catch (const std::exception &e) {
      NN_LOG_ERROR(logger(), "{}", e.what());
      wait = RetryAfterError;
    }
  }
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

LvcSubscriber Engine::addLvcSubscriber(NodeBase *node, std::string_view message, MsgSymbols symbols) {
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
  addReader(node, message, symbols);
  return found->addSubscriber(*node, message);
}

} // namespace native::engine
