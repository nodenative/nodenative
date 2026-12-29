#include "native/engine/ShmSubscriberNode.hpp"
#include "native/engine/ConflatedDisruptorNode.hpp"

#include "NetIo.hpp"
#include "NodeParams.hpp"
#include "native/Timer.hpp"
#include "native/util/Cpu.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>

namespace native::engine {

namespace {

constexpr auto CheckEvery = std::chrono::seconds(1); // whether the instance still runs, or runs again
constexpr uint32_t Batch = 256;                      // messages read in one step

const std::initializer_list<std::string_view> Keys = {"instance",      "disruptor",      "messages", "symbols",
                                                      "remoteSymbols", "unknownSymbols", "from",     "wait",
                                                      "dir",           "latency"};

int64_t steadyNow() {
  return std::chrono::duration_cast<util::NanoDuration>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// The map of a symbol ID field whose type has no table in the instance
constexpr uint32_t NoMap = UINT32_MAX;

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
  std::unique_ptr<RecordBuffer> converted;  // for an older version than ours, or to write our IDs
  std::vector<detail::SymbolIdPlace> refs;  // with symbols: its symbol ID fields
  detail::SymbolIdFields fields;            // their values
  std::vector<uint32_t> refTables;          // by field: our table of its symbols, in _tables
  bool convert = false;                     // an older version than ours, or symbol ID fields: converted()
};

/// A symbol table of the instance
struct ShmSubscriberNode::Table {
  std::string file;
  ShmSegment segment;
  uint64_t capacity = 0, slotSize = 0;
  uint32_t symbolSize = 0;    // of its struct
  uint32_t *filled = nullptr; // SymbolStore::filled() of its symbols, nullptr from older builds (all filled)

  /// Maps it: throws std::system_error if it isn't there
  void open(const std::string &folder, std::string name) {
    file = std::move(name);
    segment = ShmSegment::open(folder + "/" + file);
    const ShmHeader &header = segment.header();
    capacity = header.params[0];
    slotSize = header.params[1];
    symbolSize = header.recordSize;
  }
  /// Whether its sizes fit in its segment; then sets filled
  bool valid() {
    const ShmHeader &header = segment.header();
    if (capacity * slotSize > segment.payloadSize() ||
        (header.params[2] != 0 &&
         (header.params[2] % 4 != 0 || header.params[2] + capacity * sizeof(uint32_t) > segment.payloadSize()))) {
      return false;
    }
    if (header.params[2] != 0) {
      filled = reinterpret_cast<uint32_t *>(static_cast<std::byte *>(segment.payload()) + header.params[2]);
    }
    return true;
  }
};

/// A table of the instance, read into one of ours
struct ShmSubscriberNode::Map {
  uint32_t table = 0;  // in Remote::tables
  uint32_t ours = 0;   // in _tables
  uint32_t prefix = 0; // of its struct, what our table reads: all of it, or the struct of a parent (levels)
  bool arrays = false; // the prefix has the descriptors of our arrays
  bool busy = false;   // extend() adds its symbols
  struct Mapped {
    SymbolId id;     // ours, UndefinedSymbol when our table had no room, Unknown when it doesn't have it
    uint32_t filled; // what it had filled when we read it, up to prefix: prefix once all
  };
  std::vector<Mapped> local;    // by its ID
  uint64_t same = 0;            // its IDs below it are ours too, of symbols filled up to prefix
  std::vector<uint32_t> fields; // by symbol ID field of our table (OurTable::places): the map of the table it names
  std::vector<uint64_t> copy;   // a slot whose symbol ID fields get our IDs, aligned to 8
};

/// The mapped instance
struct ShmSubscriberNode::Remote {
  ShmSegment ring;
  std::optional<util::DisruptorReader> reader; // of a Disruptor
  std::optional<ConflatedReader> conflated;    // or of a ConflatedDisruptor
  std::vector<int32_t> byRemote; // name of the instance (frame type) -> index in _names, -1: not published
  // With symbols, its tables: [0] the one of the messages' symbols, then all the others once a symbol ID field needs
  // one (listed)
  std::vector<Table> tables;
  bool listed = false;
  Map main;                                    // its table of the messages' symbols, into ours
  std::vector<Map> maps;                       // those that symbol ID fields name: map i > 0 is maps[i - 1]
  std::vector<std::vector<uint32_t>> nameMaps; // by index in _names, then by symbol ID field: the map of its table
  uint32_t depth = 0; // extend(), fillMore() or fillDeferred() run: the outermost one calls fillDeferred()
  std::vector<std::pair<Map *, SymbolId>> deferred; // symbols added partly filled, which add() names to fill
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
  _unknownSymbols = readUnknownSymbols(params);
  if (_unknownSymbols != UnknownSymbols::Add && _store == nullptr) {
    throw ConfigError(params["unknownSymbols"].location(),
                      "unknownSymbols needs symbols: without, the IDs of the instance's symbols go as they are");
  }
  if (_store != nullptr) {
    const uint32_t none[MaxDims] = {};
    _tables.push_back(
        {_store, std::make_unique<RecordBuffer>(_store->info(), none), {}, {}, identitySize(_store->info())});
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

uint32_t ShmSubscriberNode::ourTable(const detail::SymbolIdPlace &place, const std::string &of) {
  SymbolStore *store = nullptr;
  try {
    store = &engine().symbolStoreOf(place.symbols->id, place.symbols->type);
  } catch (const std::logic_error &e) {
    throw ConfigError(params()["symbols"].location(), "ShmSubscriber " + name() + ": the symbol ID fields of " + of +
                                                          " come from another instance by the symbols they name, and " +
                                                          e.what());
  }
  const auto at = std::ranges::find(_tables, store, &OurTable::store);
  if (at != _tables.end()) {
    return uint32_t(at - _tables.begin());
  }
  const uint32_t none[MaxDims] = {};
  _tables.push_back({store, std::make_unique<RecordBuffer>(store->info(), none), {}, {}, identitySize(store->info())});
  return uint32_t(_tables.size() - 1);
}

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
                 nullptr,
                 {},
                 {},
                 {},
                 false};
      local.converted = std::make_unique<RecordBuffer>(*info, local.capacities.data());
      if (_store != nullptr) {
        // The IDs of its symbol ID fields are the instance's: each names a table of ours
        local.refs = detail::symbolIdPlaces(*info);
        local.fields = detail::symbolIdFields(local.refs);
        for (const detail::SymbolIdPlace &place : local.refs) {
          local.refTables.push_back(ourTable(place, "message " + name));
        }
      }
      local.convert = local.remoteSize < info->size || !local.refs.empty();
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
      local.convert = local.remoteSize < local.info->size || !local.refs.empty();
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
  if (first && _store != nullptr) {
    // The symbol ID fields of the symbols of our tables, and the tables they name
    for (size_t i = 0; i < _tables.size(); ++i) { // _tables grows
      std::vector<detail::SymbolIdPlace> places = detail::symbolIdPlaces(_tables[i].store->info());
      std::vector<uint32_t> tables;
      for (const detail::SymbolIdPlace &place : places) {
        tables.push_back(ourTable(place, "symbol type " + std::string(_tables[i].store->info().type)));
      }
      _tables[i].places = std::move(places);
      _tables[i].tables = std::move(tables);
    }
  }
  // Its symbols
  if (_store != nullptr) {
    Table &table = remote->tables.emplace_back();
    try {
      table.open(folder, SharedMemory::fileName({"symbols", _remoteSymbols}));
    } catch (const std::system_error &) {
      throw std::runtime_error("instance " + _instance + " has no symbol table " + _remoteSymbols +
                               " in shared memory");
    }
    const ShmHeader &symbols = table.segment.header();
    const RecordInfo &info = _store->info();
    // Its type, or another level of the hierarchy of ours: the start of its struct that both have
    Map &main = remote->main;
    main.prefix = symbols.kind == ShmKind::Symbols ? sharedPrefix(table.segment, info) : 0;
    main.arrays = info.dims != 0 && main.prefix >= info.dimsOffset + info.dims * sizeof(Dim);
    if (main.prefix == 0 || (main.arrays && symbols.dims != info.dims)) {
      throw std::runtime_error("symbol table " + _remoteSymbols + " of instance " + _instance + " has type " +
                               std::string(symbols.text(symbols.typeName)) + ", not " + std::string(info.type) +
                               " like the local table, nor a level of its hierarchy with the same identity");
    }
    if (!table.valid()) {
      throw std::runtime_error(table.segment.path() + ": not a symbol table");
    }
    mapTables(*remote, folder);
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

void ShmSubscriberNode::mapTables(Remote &remote, const std::string &folder) {
  // The instance's table of a symbol ID field, as its engine finds it (Engine::symbolStoreOf()): of the field's type,
  // else the only one of a type derived from it
  const auto tableOf = [&](const RecordInfo &type, const std::string &of) -> uint32_t {
    if (!remote.listed) {
      remote.listed = true;
      const std::optional<ShmInstance> instance = findSharedMemory(_dir, _instance);
      for (const std::string &file : instance ? instance->segments : std::vector<std::string>{}) {
        if (!file.starts_with("symbols.") || file == remote.tables[0].file) {
          continue;
        }
        Table table;
        try {
          table.open(folder, file);
        } catch (const std::system_error &) {
          continue; // gone meanwhile
        }
        if (table.segment.header().kind == ShmKind::Symbols && table.valid()) {
          remote.tables.push_back(std::move(table));
        }
      }
    }
    const auto typeOf = [&](uint32_t table) {
      const ShmHeader &header = remote.tables[table].segment.header();
      return std::string(header.text(header.typeName));
    };
    for (uint32_t i = 0; i < remote.tables.size(); ++i) {
      if (remote.tables[i].segment.header().type == type.id) {
        return i;
      }
    }
    std::optional<uint32_t> found;
    for (uint32_t i = 0; i < remote.tables.size(); ++i) {
      if (symbolsOfType(remote.tables[i].segment, type.id)) {
        if (found) {
          throw std::runtime_error("the symbol ID fields of " + of + " name symbols of type " + std::string(type.type) +
                                   ", and instance " + _instance + " has two tables of types derived from it, " +
                                   typeOf(*found) + " and " + typeOf(i));
        }
        found = i;
      }
    }
    if (!found) {
      NN_LOG_WARNING(
          logger(),
          "the symbol ID fields of {} name symbols of type {}, and instance {} has no table of them in "
          "shared memory: the messages that name one are dropped, and the symbols' fields are UndefinedSymbol",
          of, type.type, _instance);
      return NoMap;
    }
    return *found;
  };
  // The map of a table of the instance into one of ours
  const auto mapOf = [&](uint32_t table, uint32_t ours, const std::string &of) -> uint32_t {
    if (table == NoMap) {
      return NoMap;
    }
    if (table == 0 && ours == 0) {
      return 0;
    }
    for (uint32_t i = 0; i < remote.maps.size(); ++i) {
      if (remote.maps[i].table == table && remote.maps[i].ours == ours) {
        return i + 1;
      }
    }
    const RecordInfo &info = _tables[ours].store->info();
    const ShmSegment &symbols = remote.tables[table].segment;
    Map map;
    map.table = table;
    map.ours = ours;
    map.prefix = sharedPrefix(symbols, info);
    map.arrays = info.dims != 0 && map.prefix >= info.dimsOffset + info.dims * sizeof(Dim);
    if (map.prefix == 0 || (map.arrays && symbols.header().dims != info.dims)) {
      throw std::runtime_error("the symbol ID fields of " + of + " name symbols of type " +
                               std::string(symbols.header().text(symbols.header().typeName)) + " in instance " +
                               _instance + ", which the local table " + std::string(info.type) +
                               " can't read: no level of its hierarchy with the same identity");
    }
    remote.maps.push_back(std::move(map));
    return uint32_t(remote.maps.size());
  };
  remote.nameMaps.resize(_names.size());
  for (size_t k = 0; k < _names.size(); ++k) {
    const Name &name = _names[k];
    const std::string of = "message " + name.name;
    for (size_t p = 0; p < name.refs.size(); ++p) {
      remote.nameMaps[k].push_back(mapOf(tableOf(*name.refs[p].symbols, of), name.refTables[p], of));
    }
  }
  // The fields of the symbols of each map, and the maps they need: maps grows
  for (uint32_t i = 0; i <= remote.maps.size(); ++i) {
    const OurTable &ours = _tables[mapAt(remote, i).ours];
    const std::string of = "symbol type " + std::string(ours.store->info().type);
    std::vector<uint32_t> fields;
    for (size_t p = 0; p < ours.places.size(); ++p) {
      fields.push_back(mapOf(tableOf(*ours.places[p].symbols, of), ours.tables[p], of));
    }
    Map &map = mapAt(remote, i);
    if (!fields.empty()) {
      map.copy.resize((remote.tables[map.table].slotSize + 7) / 8);
    }
    map.fields = std::move(fields);
  }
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

NN_ALWAYS_INLINE ShmSubscriberNode::Map &ShmSubscriberNode::mapAt(Remote &remote, uint32_t map) {
  return map == 0 ? remote.main : remote.maps[map - 1];
}

SymbolId ShmSubscriberNode::localSymbol(SymbolId remote) { return localOf(_remote->main, remote, true); }

SymbolId ShmSubscriberNode::localOf(Map &map, SymbolId remote, bool fill) {
  if (remote < map.local.size()) [[likely]] {
    const Map::Mapped &mapped = map.local[remote];
    if (fill && mapped.filled < map.prefix) [[unlikely]] {
      fillMore(map, remote);
      return map.local[remote].id; // fillMore() may add symbols to it
    }
    return mapped.id;
  }
  return extend(map, remote);
}

NN_NOINLINE SymbolId ShmSubscriberNode::extend(Map &map, SymbolId remote) {
  Remote &from = *_remote;
  const Table &table = from.tables[map.table];
  if (map.busy || remote >= table.capacity) {
    return UndefinedSymbol;
  }
  // The symbols it added up to its size, which it stored after them
  const uint64_t size = std::min(table.segment.header().counters[0].load(std::memory_order_acquire), table.capacity);
  if (remote >= size) {
    return UndefinedSymbol;
  }
  map.busy = true;
  ++from.depth;
  while (map.local.size() <= remote) {
    const SymbolId next = map.local.size();
    // What is filled, before the copy: only that, since a fill may write the rest meanwhile
    const uint32_t filled = std::min(filledOf(table, next), map.prefix);
    uint32_t added = filled;
    const SymbolId id = add(map, next, added);
    map.local.push_back({id, id >= Unknown ? map.prefix : added});
    if (added < filled && id < Unknown) {
      from.deferred.emplace_back(&map, next);
    }
  }
  map.busy = false;
  advanceSame(map);
  if (--from.depth == 0 && !from.deferred.empty()) {
    fillDeferred();
  }
  return map.local[remote].id;
}

SymbolId ShmSubscriberNode::add(Map &map, SymbolId remote, uint32_t &filled) {
  Remote &from = *_remote;
  const Table &table = from.tables[map.table];
  OurTable &ours = _tables[map.ours];
  const RecordInfo &info = ours.store->info();
  const auto *slot = static_cast<const std::byte *>(table.segment.payload()) + remote * table.slotSize;
  if (!validRecord(map.arrays ? info.dims : 0, map.arrays ? info.dimsOffset : 0, table.symbolSize, slot,
                   table.slotSize)) {
    return UndefinedSymbol;
  }
  const void *record = slot;
  if (!map.fields.empty()) {
    // Its identity and arrays name symbols the instance had before it: those are added first. Its other fields may
    // name later ones, which a fill set: it is filled up to the first one not added yet, and the rest after it.
    detail::forEachSymbolId(info, ours.places, static_cast<const void *>(slot), map.prefix,
                            [&](size_t place, const uint64_t &value) {
                              const auto at = uint32_t(reinterpret_cast<const std::byte *>(&value) - slot);
                              const bool field = ours.places[place].dim < 0;
                              if ((field && at + 8 > filled) || map.fields[place] == NoMap) {
                                return; // not filled: a fill may write it meanwhile
                              }
                              const SymbolId id = value; // read once: the bytes of other processes
                              Map &named = mapAt(from, map.fields[place]);
                              if (!field || at < ours.identity) {
                                localOf(named, id, false);
                              } else if (id >= named.local.size() && id < from.tables[named.table].capacity) {
                                filled = at;
                              }
                            });
    record = translated(map, slot, UndefinedSymbol, 0, filled);
  }
  if (_unknownSymbols != UnknownSymbols::Add) {
    const SymbolId id = ours.store->fillRecord(record, map.prefix, ours.key->data(), filled);
    return id != UndefinedSymbol ? id : Unknown;
  }
  const SymbolId id = ours.store->internRecord(record, map.prefix, ours.key->data(), filled);
  if (id == UndefinedSymbol && !_fullLogged) {
    NN_LOG_ERROR(logger(),
                 "symbol table {} is full: the new symbols of instance {} are not added, the messages that name them "
                 "are dropped",
                 info.type, _instance);
    _fullLogged = true;
  }
  return id;
}

void ShmSubscriberNode::fillMore(Map &map, SymbolId remote) {
  // A fill there before the message was published is seen: the message came after it
  Remote &from = *_remote;
  const Table &table = from.tables[map.table];
  const uint32_t had = map.local[remote].filled;
  const uint32_t filled = std::min(filledOf(table, remote), map.prefix);
  if (filled <= had) {
    return;
  }
  OurTable &ours = _tables[map.ours];
  const auto *slot = static_cast<const std::byte *>(table.segment.payload()) + remote * table.slotSize;
  const void *record = slot;
  ++from.depth;
  if (!map.fields.empty()) {
    // The symbols that the new fields name, then the fields with our IDs, after the bytes of our symbol
    for (size_t place = 0; place < ours.places.size(); ++place) {
      const detail::SymbolIdPlace &field = ours.places[place];
      if (field.dim >= 0 || map.fields[place] == NoMap) {
        continue;
      }
      for (uint32_t i = 0; i < field.count; ++i) {
        const uint32_t at = field.offset + i * 8;
        if (at < had || at + 8 > filled) {
          continue;
        }
        SymbolId value;
        std::memcpy(&value, slot + at, 8);
        localOf(mapAt(from, map.fields[place]), value, false);
      }
    }
    record = translated(map, slot, map.local[remote].id, had, filled);
  }
  ours.store->internRecord(record, map.prefix, ours.key->data(), filled);
  map.local[remote].filled = filled;
  advanceSame(map);
  if (--from.depth == 0 && !from.deferred.empty()) {
    fillDeferred();
  }
}

void ShmSubscriberNode::fillDeferred() {
  Remote &from = *_remote;
  ++from.depth;
  for (size_t i = 0; i < from.deferred.size(); ++i) { // grows
    const auto [map, remote] = from.deferred[i];
    fillMore(*map, remote);
  }
  from.deferred.clear();
  --from.depth;
}

const void *
ShmSubscriberNode::translated(Map &map, const std::byte *slot, SymbolId ours, uint32_t from, uint32_t filled) {
  const Table &table = _remote->tables[map.table];
  const OurTable &our = _tables[map.ours];
  const RecordInfo &info = our.store->info();
  auto *copy = reinterpret_cast<std::byte *>(map.copy.data());
  // Our symbol before from; then what the instance filled; the rest 0, but the descriptors of the arrays and the
  // arrays, which a symbol has from its start
  if (from > 0) {
    our.store->read(ours, copy, from);
  }
  std::memcpy(copy + from, slot + from, filled - from);
  std::memset(copy + filled, 0, table.symbolSize - std::min(filled, table.symbolSize));
  if (map.arrays) {
    const uint32_t descriptors = info.dimsOffset, size = info.dims * uint32_t(sizeof(Dim));
    if (from == 0) {
      std::memcpy(copy + descriptors, slot + descriptors, size);
      std::memcpy(copy + table.symbolSize, slot + table.symbolSize, table.slotSize - table.symbolSize);
    } else {
      std::memset(copy + descriptors, 0, size); // a symbol that is there keeps its arrays
    }
  }
  Remote &remote = *_remote;
  detail::forEachSymbolId(info, our.places, static_cast<void *>(copy), map.prefix, [&](size_t place, SymbolId &value) {
    if (reinterpret_cast<std::byte *>(&value) < copy + from) {
      return; // ours already
    }
    const uint32_t named = map.fields[place];
    const Map *of = named != NoMap ? &mapAt(remote, named) : nullptr;
    value = of != nullptr && value < of->local.size() ? of->local[value].id : UndefinedSymbol;
    value = value >= Unknown ? UndefinedSymbol : value;
  });
  return copy;
}

NN_ALWAYS_INLINE bool ShmSubscriberNode::sameIds(const Name &local, uint32_t name, const void *record) {
  const MsgInfo &info = *local.info;
  bool ours = local.remoteSize >= info.size; // our layout, or a newer one
  for (uint32_t k = 0; k < info.dims; ++k) {
    ours &= dimsOf(info, record)[k].elemSize >= info.elemSize[k];
  }
  Remote &from = *_remote;
  const std::vector<uint32_t> &maps = from.nameMaps[name];
  return ours && detail::allSymbolIdFields(info, local.fields, record, [&](uint32_t place, SymbolId value) {
           // UndefinedSymbol + 1 is 0
           return value + 1 <= (maps[place] != NoMap ? mapAt(from, maps[place]).same : 0);
         });
}

// Out of line: the messages that need none keep their registers
NN_NOINLINE const void *ShmSubscriberNode::converted(Name &local, uint32_t name, const void *record) {
  const MsgInfo &info = *local.info;
  if (local.remoteVersion < info.version) [[unlikely]] {
    return convertedOlder(local, name, record);
  }
  if (!local.fields.empty() && sameIds(local, name, record)) {
    return record;
  }
  convertRecord(local.remoteSize, info, record, local.converted->data());
  if (local.fields.empty()) {
    return local.converted->data();
  }
  _translated.store(_translated.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  Remote &from = *_remote;
  const std::vector<uint32_t> &maps = from.nameMaps[name];
  bool all = true;
  detail::forEachSymbolIdField(info, local.fields, local.converted->data(), [&](uint32_t place, SymbolId &value) {
    if (value != UndefinedSymbol) {
      value = ourField(from, maps[place], value);
      all &= value != UndefinedSymbol;
    }
  });
  return all ? local.converted->data() : nullptr;
}

// The fields of the instance's version get the local IDs before upgrade(), which may copy them. Those it doesn't have
// get their defaults, or the value of upgrade(). Out of line: the other versions keep their registers.
NN_NOINLINE const void *ShmSubscriberNode::convertedOlder(Name &local, uint32_t name, const void *record) {
  const MsgInfo &info = *local.info;
  void *out = local.converted->data();
  convertRecord(local.remoteSize, info, record, out);
  if (!local.refs.empty()) {
    _translated.store(_translated.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    Remote &from = *_remote;
    const std::vector<uint32_t> &maps = from.nameMaps[name];
    bool all = true;
    detail::forEachConvertedSymbolId(
        info, local.refs, out, record, local.remoteSize, [&](size_t place, SymbolId &value) {
          if (value == UndefinedSymbol) {
            return;
          }
          value = ourField(from, maps[place], value);
          all = all && value != UndefinedSymbol;
        });
    if (!all) {
      return nullptr;
    }
  }
  if (info.upgrade != nullptr) {
    info.upgrade(out, local.remoteVersion);
  }
  return out;
}

SymbolId ShmSubscriberNode::ourField(Remote &from, uint32_t map, SymbolId remote) {
  if (map == NoMap) {
    return UndefinedSymbol;
  }
  Map &named = mapAt(from, map);
  const SymbolId id = localOf(named, remote, true);
  if (id == Unknown) [[unlikely]] {
    _unknownAt = {&named, remote};
    return UndefinedSymbol;
  }
  return id;
}

NN_NOINLINE NN_COLD void ShmSubscriberNode::unknown(const Map &map, SymbolId remote, const Name &local) {
  _unknown.store(_unknown.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (_unknownSymbols == UnknownSymbols::Fail) {
    // The identity of a symbol there doesn't change: its name, read in place
    const Table &table = _remote->tables[map.table];
    const RecordInfo &info = _tables[map.ours].store->info();
    const auto *slot = static_cast<const std::byte *>(table.segment.payload()) + remote * table.slotSize;
    engine().fail(*this, "message " + local.name + " of instance " + _instance + " names the symbol " +
                             std::string(info.type) + " " + symbolName(info, slot) +
                             ", which our table doesn't have (unknownSymbols: fail)");
  }
}

void ShmSubscriberNode::advanceSame(Map &map) {
  // A table that only this node fills gets the instance's IDs: its messages that name only those pass as they came
  while (map.same < map.local.size() && map.local[map.same].id == map.same &&
         map.local[map.same].filled >= map.prefix) {
    ++map.same;
  }
}

uint32_t ShmSubscriberNode::filledOf(const Table &table, SymbolId remote) const {
  if (table.filled == nullptr) {
    return table.symbolSize;
  }
  return std::min(std::atomic_ref<uint32_t>(table.filled[remote]).load(std::memory_order_acquire), table.symbolSize);
}

void ShmSubscriberNode::handle(const util::Frame &frame) {
  const uint64_t start = _latency != nullptr ? util::cpuTicks() : 0;
  const Remote &from = *_remote;
  if (frame.type >= from.byRemote.size() || from.byRemote[frame.type] < 0) {
    return; // a name it doesn't publish
  }
  const auto name = uint32_t(from.byRemote[frame.type]);
  Name &local = _names[name];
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
    const SymbolId remote = symbol;
    symbol = localSymbol(remote);
    if (symbol >= Unknown) {
      if (symbol == Unknown) {
        unknown(from.main, remote, local);
      } else {
        drop();
      }
      return;
    }
  }
  const MsgInfo &info = *local.info;
  const void *record = static_cast<const std::byte *>(frame.data) + sizeof(SymbolId);
  if (!validRecord(info.dims, info.dimsOffset, local.remoteSize, record, frame.size - sizeof(SymbolId))) {
    drop();
    return;
  }
  bool asIs = !local.convert;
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
    record = converted(local, name, record);
    if (record == nullptr) {
      if (_unknownAt.map != nullptr) {
        unknown(*std::exchange(_unknownAt.map, nullptr), _unknownAt.remote, local);
      } else {
        drop();
      }
      return;
    }
  }
  local.publisher.publish(symbol, record);
  if (_latency != nullptr) {
    _latency->recordSince(start);
  }
  _received.store(_received.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

} // namespace native::engine
