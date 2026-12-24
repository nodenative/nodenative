#include "native/engine/ShmSubscriberNode.hpp"
#include "native/engine/ConflatedDisruptorNode.hpp"

#include "NetIo.hpp"
#include "NodeParams.hpp"
#include "native/Timer.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

namespace native::engine {

namespace {

constexpr auto CheckEvery = std::chrono::seconds(1); // whether the instance still runs, or runs again
constexpr uint32_t Batch = 256;                      // messages read in one step

const std::initializer_list<std::string_view> Keys = {"instance", "disruptor", "messages", "symbols", "remoteSymbols",
                                                      "from",     "wait",      "dir",      "latency"};

int64_t steadyNow() {
  return std::chrono::duration_cast<util::NanoDuration>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

/// A message name it publishes
struct ShmSubscriberNode::Name {
  std::string name;
  const MsgInfo *info;
  TypeId type;         // of the instance
  uint32_t remoteSize; // of the struct, in the version of the instance
  uint32_t remoteVersion; // that version
  std::vector<uint32_t> capacities;
  Publisher publisher;
  std::unique_ptr<RecordBuffer> converted; // for an older version than ours
};

/// The mapped instance
struct ShmSubscriberNode::Remote {
  ShmSegment ring;
  ShmSegment symbols; // not mapped without symbols
  std::optional<util::DisruptorReader> reader; // of a Disruptor
  std::optional<ConflatedReader> conflated;    // or of a ConflatedDisruptor
  std::vector<int32_t> byRemote; // name of the instance (frame type) -> index in _names, -1: not published
  // Its symbols
  uint64_t symbolCapacity = 0, slotSize = 0;
  uint32_t symbolSize = 0;    // of its struct
  uint32_t prefix = 0;        // of its struct, what our table reads: all of it, or the struct of a parent (levels)
  bool arrays = false;        // the prefix has the descriptors of our arrays
  uint32_t *filled = nullptr; // SymbolStore::filled() of its symbols, nullptr from older builds (all filled)
  struct Mapped {
    SymbolId id;     // ours, UndefinedSymbol when our table had no room
    uint32_t filled; // what it had filled when we read it, up to prefix: prefix once all
  };
  std::vector<Mapped> local; // by its ID
};

ShmSubscriberNode::ShmSubscriberNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
  const ConfigValue &params = readParams(config, config.type, Keys);
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a ShmSubscriber publishes from a thread of its own: give the node a thread");
  }
  _instance = params.at("instance").asString();
  _disruptor = params.at("disruptor").asString();
  if (params.has("messages")) {
    _filter = MessageFilter::fromConfig(params["messages"]);
  }
  _store = readSymbols(engine, params);
  if (params.has("remoteSymbols")) {
    if (_store == nullptr) {
      throw ConfigError(params["remoteSymbols"].location(), "remoteSymbols: with symbols, the local table");
    }
    _remoteSymbols = params["remoteSymbols"].asString();
  } else if (_store != nullptr) {
    _remoteSymbols = std::string(_store->info().type);
  }
  if (_store != nullptr) {
    const uint32_t none[MaxDims] = {};
    _symbolKey = std::make_unique<RecordBuffer>(_store->info(), none);
  }
  _latest = true;
  if (params.has("from")) {
    const ConfigValue &from = params["from"];
    if (from.asString() != "latest" && from.asString() != "oldest") {
      throw ConfigError(from.location(), "from: latest (the messages published from the start) or oldest (those "
                                         "still in the ring first)");
    }
    _latest = from.asString() == "latest";
  }
  _wait = params.has("wait") ? readInterval(params, "wait", {}) : util::NanoDuration::zero();
  if (params.has("dir")) {
    _dir = params["dir"].asString();
  } else {
    _dir = engine.sharedMemory() != nullptr ? engine.sharedMemory()->dir() : SharedMemory::defaultDir();
  }
  _io = engineThread();
  _latency = readLatency(engine, *this, "publish");
}

ShmSubscriberNode::~ShmSubscriberNode() = default;

std::vector<std::string> ShmSubscriberNode::messages() const {
  std::vector<std::string> names;
  for (const Name &name : _names) {
    names.push_back(name.name);
  }
  return names;
}

void ShmSubscriberNode::init() {
  const auto deadline = std::chrono::steady_clock::now() + _wait;
  for (;;) {
    const std::string missing = attach(true);
    if (missing.empty()) {
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      throw std::runtime_error(missing +
                               (_wait > util::NanoDuration::zero() ? " after " + util::formatDuration(_wait) : ""));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

std::string ShmSubscriberNode::attach(bool first) {
  if (!sharedMemoryRunning(_dir, _instance)) {
    return "instance " + _instance + " doesn't run: no shared memory of it in " + _dir;
  }
  const std::string folder = SharedMemory::folder(_dir, _instance);
  auto remote = std::make_unique<Remote>();
  try {
    remote->ring = ShmSegment::open(folder + "/" + SharedMemory::fileName({"disruptor", _disruptor}));
  } catch (const std::system_error &) {
    return "instance " + _instance + " has no Disruptor node " + _disruptor + " in shared memory";
  }
  const ShmHeader &header = remote->ring.header();
  if (header.state.load(std::memory_order_acquire) != ShmState::Running) {
    return "disruptor " + _disruptor + " of instance " + _instance + " doesn't run yet";
  }
  const uint64_t count = header.params[3], ringOffset = header.params[4];
  const bool conflated = header.kind == ShmKind::ConflatedDisruptor;
  if ((header.kind != ShmKind::Disruptor && !conflated) || count * sizeof(ShmMessage) > ringOffset ||
      ringOffset > remote->ring.payloadSize()) {
    throw std::runtime_error(remote->ring.path() + ": not a disruptor");
  }
  const std::string of = " of disruptor " + _disruptor + " of instance " + _instance;
  // Its message names: those we publish
  const auto *catalog = static_cast<const ShmMessage *>(remote->ring.payload());
  remote->byRemote.assign(count, -1);
  for (uint32_t i = 0; i < count; ++i) {
    const ShmMessage &message = catalog[i];
    const std::string name(message.text(message.name));
    const std::string type(message.text(message.typeName));
    if (first) {
      if (_filter && !_filter->matches(name)) {
        continue;
      }
      const MsgInfo *info = engine().registry().message(type);
      if (info == nullptr || info->id != message.type || info->dims != message.dims) {
        throw std::runtime_error("message " + name + of + " has type " + type + ", which this process doesn't " +
                                 (info == nullptr ? "register" : "register with the same layout"));
      }
      std::vector<uint32_t> capacities(message.maxDims, message.maxDims + message.dims);
      Name local{name,
                 info,
                 message.type,
                 message.recordSize,
                 message.version,
                 capacities,
                 engine().registerMsg(*this, name, *info,
                                      _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(),
                                      capacities),
                 nullptr};
      local.converted = std::make_unique<RecordBuffer>(*info, local.capacities.data());
      _names.push_back(std::move(local));
      remote->byRemote[i] = int32_t(_names.size() - 1);
      continue;
    }
    // Started again: the same names with the same types
    for (size_t k = 0; k < _names.size(); ++k) {
      Name &local = _names[k];
      if (local.name != name) {
        continue;
      }
      if (local.type != message.type || !std::equal(local.capacities.begin(), local.capacities.end(), message.maxDims,
                                                    [](uint32_t ours, uint32_t theirs) { return theirs <= ours; })) {
        throw std::runtime_error("message " + name + of + " changed its type or capacities: restart this engine");
      }
      local.remoteSize = message.recordSize;
      local.remoteVersion = message.version;
      remote->byRemote[i] = int32_t(k);
    }
  }
  if (first && _names.empty()) {
    throw std::runtime_error("none of the messages" + of + " matches " + (_filter ? _filter->describe() : "") +
                             ": it carries " + [&] {
                               std::string names;
                               for (uint32_t i = 0; i < count; ++i) {
                                 names += (i == 0 ? "" : ", ") + std::string(catalog[i].text(catalog[i].name));
                               }
                               return names;
                             }());
  }
  // Its symbols
  if (_store != nullptr) {
    try {
      remote->symbols = ShmSegment::open(folder + "/" + SharedMemory::fileName({"symbols", _remoteSymbols}));
    } catch (const std::system_error &) {
      throw std::runtime_error("instance " + _instance + " has no symbol table " + _remoteSymbols +
                               " in shared memory");
    }
    const ShmHeader &symbols = remote->symbols.header();
    const RecordInfo &info = _store->info();
    // Its type, or another level of the hierarchy of ours: the start of its struct that both have
    remote->prefix = symbols.kind == ShmKind::Symbols ? sharedPrefix(remote->symbols, info) : 0;
    remote->arrays = info.dims != 0 && remote->prefix >= info.dimsOffset + info.dims * sizeof(Dim);
    if (remote->prefix == 0 || (remote->arrays && symbols.dims != info.dims)) {
      throw std::runtime_error("symbol table " + _remoteSymbols + " of instance " + _instance + " has type " +
                               std::string(symbols.text(symbols.typeName)) + ", not " + std::string(info.type) +
                               " like the local table, nor a level of its hierarchy with the same identity");
    }
    remote->symbolCapacity = symbols.params[0];
    remote->slotSize = symbols.params[1];
    remote->symbolSize = symbols.recordSize;
    if (remote->symbolCapacity * remote->slotSize > remote->symbols.payloadSize() ||
        (symbols.params[2] != 0 &&
         (symbols.params[2] % 4 != 0 ||
          symbols.params[2] + remote->symbolCapacity * sizeof(uint32_t) > remote->symbols.payloadSize()))) {
      throw std::runtime_error(remote->symbols.path() + ": not a symbol table");
    }
    if (symbols.params[2] != 0) {
      remote->filled =
          reinterpret_cast<uint32_t *>(static_cast<std::byte *>(remote->symbols.payload()) + symbols.params[2]);
    }
  }
  if (conflated) {
    remote->conflated.emplace(remote->ring,
                              first && _latest ? ConflatedReader::From::Latest : ConflatedReader::From::Snapshot);
  } else {
    remote->reader.emplace(static_cast<const std::byte *>(remote->ring.payload()) + ringOffset,
                           uint32_t(header.params[0]), uint32_t(header.params[1]), uint32_t(header.params[2]),
                           first && _latest ? util::DisruptorReader::From::Latest
                                            : util::DisruptorReader::From::Oldest);
  }
  _remote = std::move(remote);
  _attaches.fetch_add(1, std::memory_order_relaxed);
  _attached.store(true, std::memory_order_release);
  NN_LOG_INFO(logger(), "reads {} {} of instance {}{}: {}", conflated ? "conflated disruptor" : "disruptor", _disruptor,
              _instance,
              _store != nullptr ? ", symbols " + _remoteSymbols + " into " + std::string(_store->info().type) : "",
              [&] {
                std::string names;
                for (const Name &name : _names) {
                  names += (names.empty() ? "" : ", ") + name.name;
                }
                return names;
              }());
  return {};
}

void ShmSubscriberNode::startPublish() {
  _nextCheck = steadyNow();
  // Nothing wakes the thread for the ring of another process: libuv mode polls it every interval of the thread
  _poller = _io->addPoller([this] { return step(); }, true);
  _ticker = _io->startTimer(std::chrono::milliseconds(100), [this] { tick(); });
}

void ShmSubscriberNode::preStopPublish() {
  if (_ticker) {
    _io->removePoller(_poller);
    _ticker->close();
    _ticker.reset();
  }
}

bool ShmSubscriberNode::step() {
  if (_remote == nullptr) {
    return false;
  }
  const auto handler = [this](const util::Frame &frame) { handle(frame); };
  if (_remote->conflated) {
    return _remote->conflated->poll(handler, Batch) != 0; // loses nothing: only the older messages of a key
  }
  const uint32_t read = _remote->reader->poll(handler, Batch);
  _lost.store(_lostBefore + _remote->reader->lost(), std::memory_order_relaxed);
  return read != 0;
}

void ShmSubscriberNode::tick() {
  const int64_t now = steadyNow();
  if (now < _nextCheck) {
    return;
  }
  _nextCheck = now + std::chrono::duration_cast<util::NanoDuration>(CheckEvery).count();
  if (const uint64_t lost = _lost.load(std::memory_order_relaxed); lost != _lostLogged) {
    NN_LOG_WARNING(logger(), "lost {} messages of instance {}: its publishers overwrote them before they were read",
                   lost - _lostLogged, _instance);
    _lostLogged = lost;
  }
  if (_remote != nullptr) {
    // Its ring is Stopped when its node is gone; its lock is free when its process ended, however it ended; when it
    // ended without stopping its ring and runs again, its ring is a new file
    if (_remote->ring.header().state.load(std::memory_order_acquire) == ShmState::Running &&
        sharedMemoryRunning(_dir, _instance) && _remote->ring.atPath()) {
      return;
    }
    step(); // what it published last
    _lostBefore = _lost.load(std::memory_order_relaxed);
    _remote.reset();
    _attached.store(false, std::memory_order_release);
    NN_LOG_WARNING(logger(), "instance {} stopped: waits for it to run again", _instance);
    return;
  }
  try {
    if (const std::string missing = attach(false); !missing.empty()) {
      return; // later
    }
  } catch (const std::exception &e) {
    NN_LOG_ERROR(logger(), "{}", e.what());
    _nextCheck = now + std::chrono::duration_cast<util::NanoDuration>(std::chrono::seconds(10)).count();
  }
}

SymbolId ShmSubscriberNode::localSymbol(SymbolId remote) {
  Remote &from = *_remote;
  if (remote < from.local.size()) [[likely]] {
    Remote::Mapped &mapped = from.local[remote];
    if (mapped.filled < from.prefix) [[unlikely]] {
      fillMore(remote);
    }
    return mapped.id;
  }
  if (remote >= from.symbolCapacity) {
    return UndefinedSymbol;
  }
  // New symbols of the instance: the ones it added up to its size, which it stored after them
  const uint64_t size =
      std::min(from.symbols.header().counters[0].load(std::memory_order_acquire), from.symbolCapacity);
  const RecordInfo &info = _store->info();
  const auto *slots = static_cast<const std::byte *>(from.symbols.payload());
  while (from.local.size() < size) {
    const std::byte *slot = slots + from.local.size() * from.slotSize;
    // What is filled, before the copy: only that, since a fill may write the rest meanwhile
    const uint32_t filled = std::min(filledOf(from.local.size()), from.prefix);
    SymbolId id = UndefinedSymbol;
    if (validRecord(from.arrays ? info.dims : 0, from.arrays ? info.dimsOffset : 0, from.symbolSize, slot,
                    from.slotSize)) {
      id = _store->internRecord(slot, from.prefix, _symbolKey->data(), filled);
      if (id == UndefinedSymbol && !_fullLogged) {
        NN_LOG_ERROR(logger(), "symbol table {} is full: the messages of the new symbols of instance {} are dropped",
                     info.type, _instance);
        _fullLogged = true;
      }
    }
    from.local.push_back({id, id == UndefinedSymbol ? from.prefix : filled});
  }
  return remote < from.local.size() ? from.local[remote].id : UndefinedSymbol;
}

uint32_t ShmSubscriberNode::filledOf(SymbolId remote) const {
  const Remote &from = *_remote;
  if (from.filled == nullptr) {
    return from.symbolSize;
  }
  return std::min(std::atomic_ref<uint32_t>(from.filled[remote]).load(std::memory_order_acquire), from.symbolSize);
}

void ShmSubscriberNode::fillMore(SymbolId remote) {
  // A fill there before the message was published is seen: the message came after it
  Remote::Mapped &mapped = _remote->local[remote];
  const uint32_t filled = std::min(filledOf(remote), _remote->prefix);
  if (filled > mapped.filled) {
    const auto *slot = static_cast<const std::byte *>(_remote->symbols.payload()) + remote * _remote->slotSize;
    _store->internRecord(slot, _remote->prefix, _symbolKey->data(), filled);
    mapped.filled = filled;
  }
}

void ShmSubscriberNode::handle(const util::Frame &frame) {
  const uint64_t start = _latency != nullptr ? util::cpuTicks() : 0;
  const Remote &from = *_remote;
  if (frame.type >= from.byRemote.size() || from.byRemote[frame.type] < 0) {
    return; // a name it doesn't publish
  }
  Name &local = _names[size_t(from.byRemote[frame.type])];
  const auto drop = [this] { _dropped.store(_dropped.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); };
  if (frame.size < sizeof(SymbolId)) {
    drop();
    return;
  }
  SymbolId symbol;
  std::memcpy(&symbol, frame.data, sizeof(symbol));
  if (_store == nullptr) {
    symbol = UndefinedSymbol;
  } else if (symbol != UndefinedSymbol) {
    symbol = localSymbol(symbol);
    if (symbol == UndefinedSymbol) {
      drop();
      return;
    }
  }
  const MsgInfo &info = *local.info;
  const void *record = static_cast<const std::byte *>(frame.data) + sizeof(SymbolId);
  if (!validRecord(info.dims, info.dimsOffset, local.remoteSize, record, frame.size - sizeof(SymbolId))) {
    drop();
    return;
  }
  bool asIs = local.remoteSize >= info.size;
  if (info.dims > 0) {
    const Dim *dims = dimsOf(info, record);
    for (uint32_t k = 0; k < info.dims; ++k) {
      if (dims[k].count > local.capacities[k]) {
        drop();
        return;
      }
      asIs = asIs && dims[k].elemSize >= info.elemSize[k];
    }
  }
  if (!asIs) {
    convertRecord(local.remoteSize, local.remoteVersion, info, record, local.converted->data());
    record = local.converted->data();
  }
  local.publisher.publish(symbol, record);
  if (_latency != nullptr) {
    _latency->recordSince(start);
  }
  _received.store(_received.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

} // namespace native::engine
