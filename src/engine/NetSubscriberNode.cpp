#include "native/engine/NetNodes.hpp"

#include "NetIo.hpp"
#include "NetQuic.hpp"
#include "NetTls.hpp"
#include "NodeParams.hpp"
#include "native/Timer.hpp"
#include "native/util/Cpu.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <utility>

namespace native::engine {

namespace {

constexpr auto Tick = std::chrono::milliseconds(100);
/// Datagrams read in one step, before the other work of the thread
constexpr size_t DatagramsPerStep = 64;
constexpr uint64_t MaxRemoteSymbols = uint64_t(1) << 24; // the publisher's indexes: a vector maps them to ours

// clang-format off
const std::initializer_list<std::string_view> TcpKeys = {
    "connect", "messages", "symbols", "unknownSymbols", "reconnect", "timeout", "receiveBuffer", "snapshot", "tls",
    "latency"};
const std::initializer_list<std::string_view> UdpKeys = {
    "address", "interface", "receiveBuffer", "messages", "symbols", "unknownSymbols", "recover", "snapshot", "quic",
    "reconnect", "latency"};
// clang-format on
constexpr auto RecoveryTimeout = std::chrono::seconds(5);
/// QUIC: a connected subscriber writes at most that often (its acknowledgements), unless it has a request to send.
/// The datagrams are never sent again: the acknowledgements only feed the publisher's congestion control, and one per
/// message would cost each side a system call per message. Far below the 25 ms of max_ack_delay.
constexpr uint64_t QuicAckInterval = 1'000'000; // ns
constexpr auto RecoveryRetry = std::chrono::seconds(1);

} // namespace

// NetSubscriberNode

NetSubscriberNode::NetSubscriberNode(Engine &engine,
                                     const NodeConfig &config,
                                     const char *kind,
                                     std::initializer_list<std::string_view> keys)
    : NodeBase(engine, config), _kind(kind) {
  const ConfigValue &params = readParams(config, config.type, keys);
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a " + config.type + " publishes from a thread of its own: give the node a thread");
  }
  _store = readSymbols(engine, params);
  if (_store != nullptr) {
    const uint32_t none[MaxDims] = {};
    _tables.push_back({_store, std::make_unique<RecordBuffer>(_store->info(), none), {}, {}});
  }
  _unknownSymbols = readUnknownSymbols(params);
  if (_unknownSymbols != UnknownSymbols::Add && _store == nullptr) {
    throw ConfigError(params["unknownSymbols"].location(),
                      "unknownSymbols needs symbols: without, the IDs of the publisher's symbols go as they are");
  }
  _io = engineThread();
  _latency = readLatency(engine, *this, "publish");
}

NetSubscriberNode::~NetSubscriberNode() = default;

bool NetSubscriberNode::readSnapshot() {
  if (!params().has("snapshot") || !params()["snapshot"].asBool()) {
    return false;
  }
  trackKeys(); // the latest values and the live messages meet: only a newer message of a key is published
  return true;
}

void NetSubscriberNode::snapshotReceived(const Source &source) {
  NN_LOG_INFO(logger(), "{} {}: latest values of publisher {} received, up to message {}", _kind, name(),
              source.publisher, source.recoveredUpTo);
  _snapshots.fetch_add(1, std::memory_order_release);
}

void NetSubscriberNode::init() {
  for (MessageType &type : readMessageTypes(engine(), params().at("messages"))) {
    Publisher publisher =
        engine().registerMsg(*this, type.name, *type.info,
                             _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(), type.capacities);
    LocalName local{type.name, type.info, std::move(type.capacities), publisher, nullptr, {}, {}};
    local.converted = std::make_unique<Conversion>(RecordBuffer(*local.info, local.capacities.data()));
    if (_store != nullptr) {
      // The IDs of its symbol ID fields are the publisher's: each names a table of ours
      local.refs = detail::symbolIdPlaces(*local.info);
      local.converted->fields = detail::symbolIdFields(local.refs);
      for (const detail::SymbolIdPlace &place : local.refs) {
        local.refTables.push_back(ourTable(place, "message " + local.name));
      }
    }
    _names.push_back(std::move(local));
  }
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

uint32_t NetSubscriberNode::ourTable(const detail::SymbolIdPlace &place, const std::string &of) {
  SymbolStore *store = nullptr;
  try {
    store = &engine().symbolStoreOf(place.symbols->id, place.symbols->type);
  } catch (const std::logic_error &e) {
    throw ConfigError(params()["symbols"].location(), _kind + " " + name() + ": the symbol ID fields of " + of +
                                                          " come from other processes by the symbols they name, and " +
                                                          e.what());
  }
  const auto at = std::ranges::find(_tables, store, &OurTable::store);
  if (at != _tables.end()) {
    return uint32_t(at - _tables.begin());
  }
  const uint32_t none[MaxDims] = {};
  _tables.push_back({store, std::make_unique<RecordBuffer>(store->info(), none), {}, {}});
  return uint32_t(_tables.size() - 1);
}

void NetSubscriberNode::preStartPublish() { openSockets(); }

void NetSubscriberNode::startPublish() {
  _poller = _io->addPoller([this] { return step(); });
  _ticker = _io->startTimer(Tick, [this] { tick(); });
}

void NetSubscriberNode::preStopPublish() {
  if (_ticker) {
    _io->removePoller(_poller);
    _ticker->close();
    _ticker.reset();
  }
  closeSockets();
}

bool NetSubscriberNode::handle(
    Source &source, std::span<const std::byte> data, size_t &offset, std::string &error, Origin origin) {
  for (;;) {
    wire::Frame frame;
    const wire::ReadResult result = wire::readFrame(data, offset, frame, error);
    if (result == wire::ReadResult::Incomplete) {
      return true;
    }
    if (result == wire::ReadResult::Invalid) {
      return false;
    }
    switch (frame.header.kind) {
    case wire::Kind::Hello: {
      wire::HelloView hello;
      if (!wire::readHello(frame, hello, error)) {
        return false;
      }
      if (origin == Origin::Recovery && hello.session != source.session) {
        error = "the publisher started again";
        return false;
      }
      source.recoveryPort = hello.recoveryPort;
      if (hello.session != source.session) {
        // A new publisher, or the same one started again: its numbers start again
        source = Source{};
        source.session = hello.session;
        source.publisher = std::string(hello.publisher);
        source.recoveryPort = hello.recoveryPort;
        source.snapshotDue = true;
        NN_LOG_INFO(logger(), "{} {}: publisher {}, session {:016x}", _kind, name(), source.publisher, hello.session);
        if (_store != nullptr && hello.levelCount != 0) {
          // The levels of its symbol type: what our table reads of its symbols, the same for the whole session
          SymbolLevel levels[MaxSymbolLevels];
          for (uint32_t i = 0; i < hello.levelCount; ++i) {
            levels[i] = hello.level(i);
          }
          source.levelsType = levels[0].type;
          source.levelsPrefix = commonPrefix({levels, hello.levelCount}, levels[hello.identity].type, _store->info());
          if (source.levelsPrefix == 0) {
            NN_LOG_ERROR(
                logger(),
                "{} {}: the symbols of publisher {} have no type in common with table {}, or another identity: "
                "its messages with symbols are dropped",
                _kind, name(), source.publisher, _store->info().type);
          }
        }
      }
      break;
    }
    case wire::Kind::Name: {
      wire::NameView view;
      if (!wire::readName(frame, view, error)) {
        return false;
      }
      if (view.name.nameId >= 65536) {
        error = "message name number " + std::to_string(view.name.nameId) + ", at most 65535";
        return false;
      }
      if (source.names.size() <= view.name.nameId) {
        source.names.resize(view.name.nameId + 1);
      }
      Source::Name &remote = source.names[view.name.nameId];
      const bool first = !remote.known;
      remote = {-1, view.name.fixedSize, view.name.version, true, false};
      for (size_t i = 0; i < _names.size(); ++i) {
        const LocalName &local = _names[i];
        if (local.name != view.text) {
          continue;
        }
        const MsgInfo &info = *local.info;
        if (view.name.type != info.id || view.name.dims != info.dims ||
            (info.dims > 0 && view.name.dimsOffset != info.dimsOffset)) {
          if (first) {
            NN_LOG_ERROR(logger(), "message {} of publisher {} has type {} version {}, not {}: not published",
                         local.name, source.publisher, view.type, view.name.version, describeRecord(info));
          }
        } else {
          remote.local = int32_t(i);
        }
      }
      if (remote.local >= 0) {
        const LocalName &local = _names[size_t(remote.local)];
        remote.convert = remote.fixedSize < local.info->size || !local.refs.empty();
      }
      if (_store != nullptr && (view.tableCount != 0 || (remote.local >= 0 && !_names[remote.local].refs.empty()))) {
        if (source.nameMaps.size() <= view.name.nameId) {
          source.nameMaps.resize(view.name.nameId + 1);
        }
        mapRefs(source, remote, source.nameMaps[view.name.nameId], view, first);
      }
      break;
    }
    case wire::Kind::Symbol: {
      wire::SymbolView view;
      if (!wire::readSymbol(frame, view, error)) {
        return false;
      }
      if (_store != nullptr) {
        if (view.symbol.index >= MaxRemoteSymbols) {
          error =
              "symbol index " + std::to_string(view.symbol.index) + ", at most " + std::to_string(MaxRemoteSymbols - 1);
          return false;
        }
        // The table of the messages' symbols, or one that symbol ID fields name: its type tells (an older publisher
        // has only the first, and no levels in its Hello). Before the Hello, nothing tells: a UDP subscriber that
        // started later gets them again in the next announcement, after the Hello.
        if (source.session != 0 && (source.levelsType == 0 || view.symbol.type == source.levelsType)) {
          receiveSymbol(source, source.symbols, source.partly, 0, source.mainRefs, prefixOf(source, view), view);
        }
        for (Source::RefMap &map : source.refMaps) {
          if (map.type == view.symbol.type && map.table >= 0) {
            receiveSymbol(source, map.symbols, map.partly, uint32_t(map.table), map.refs,
                          std::min(map.prefix, view.symbol.fixedSize), view);
          }
        }
      }
      break;
    }
    case wire::Kind::Message: {
      bool ok = true;
      handleMessage(source, frame, error, ok, origin);
      if (!ok) {
        return false;
      }
      break;
    }
    case wire::Kind::Heartbeat: {
      wire::Heartbeat heartbeat;
      if (!wire::readHeartbeat(frame, heartbeat, error)) {
        return false;
      }
      if ((frame.header.flags & wire::Conflated) != 0) {
        // The end of latest values: they are known up to lastSequence
        source.recoveredUpTo = std::max(source.recoveredUpTo, heartbeat.lastSequence);
        if (origin == Origin::Recovery) {
          source.recovered = true;
          return true; // the rest of the stream is not read
        }
        ++source.latestRuns;
        if (heartbeat.lastSequence >= source.nextSequence) {
          source.nextSequence = heartbeat.lastSequence + 1; // TCP: the messages go on from there
        }
        break;
      }
      if (origin == Origin::Live) {
        _heartbeats.fetch_add(1, std::memory_order_relaxed);
      }
      if (origin == Origin::Live && source.nextSequence != 0 && heartbeat.lastSequence >= source.nextSequence) {
        _gaps.fetch_add(heartbeat.lastSequence - source.nextSequence + 1, std::memory_order_relaxed);
        source.lostUpTo = heartbeat.lastSequence;
        source.nextSequence = heartbeat.lastSequence + 1;
      }
      break;
    }
    case wire::Kind::Snapshot:
      error = "a Snapshot frame, which only subscribers send";
      return false;
    case wire::Kind::Part:
      if (!handlePart(source, frame, error, origin)) {
        return false;
      }
      break;
    }
  }
}

bool NetSubscriberNode::handlePart(Source &source, const wire::Frame &frame, std::string &error, Origin origin) {
  wire::PartView view;
  if (!wire::readPart(frame, view, error)) {
    return false;
  }
  Source::Assembly &part = source.part;
  if (view.part.id != part.id) {
    // The next frame in parts (or the first of a new connection): the one before is given up if it didn't end
    part.id = view.part.id;
    part.total = view.part.total;
    part.filled = 0;
    part.done = false;
    if (part.capacity < part.total) {
      part.data = std::make_unique<uint64_t[]>(part.total / 8);
      part.capacity = part.total;
    }
  } else if (view.part.total != part.total) {
    error =
        "Part frames of one frame with sizes " + std::to_string(part.total) + " and " + std::to_string(view.part.total);
    return false;
  }
  if (part.done) {
    return true;
  }
  if (view.part.offset != part.filled) {
    part.done = true; // a piece lost or out of order: the frame is lost (a Message: the next one shows the gap)
    return true;
  }
  auto *bytes = reinterpret_cast<std::byte *>(part.data.get());
  std::memcpy(bytes + part.filled, view.bytes.data(), view.bytes.size());
  part.filled += uint32_t(view.bytes.size());
  if (part.filled < part.total) {
    return true;
  }
  part.done = true;
  wire::Header header;
  std::memcpy(&header, bytes, sizeof(header));
  if (header.size != part.total || header.kind == wire::Kind::Part) {
    error = "Part frames of " + std::to_string(part.total) + " bytes that don't make one frame";
    return false;
  }
  // The frame's own Hello may start the source again: its bytes stay alive until handled
  std::unique_ptr<uint64_t[]> whole = std::move(part.data);
  const size_t capacity = std::exchange(part.capacity, 0);
  size_t offset = 0;
  const bool ok = handle(source, {bytes, header.size}, offset, error, origin);
  if (source.part.data == nullptr) {
    source.part.data = std::move(whole);
    source.part.capacity = capacity;
  }
  return ok;
}

void NetSubscriberNode::handleMessage(
    Source &source, const wire::Frame &frame, std::string &error, bool &ok, Origin origin) {
  wire::MessageView view;
  if (!wire::readMessage(frame, view, error)) {
    ok = false;
    return;
  }
  const auto drop = [&] { _dropped.fetch_add(1, std::memory_order_relaxed); };
  const uint64_t sequence = frame.header.sequence;
  const bool conflated = (frame.header.flags & wire::Conflated) != 0;
  if (!conflated && origin == Origin::Live) {
    if (source.nextSequence != 0) {
      if (sequence < source.nextSequence) {
        drop(); // late or twice
        return;
      }
      if (sequence > source.nextSequence) {
        _gaps.fetch_add(sequence - source.nextSequence, std::memory_order_relaxed);
        source.lostUpTo = sequence - 1;
      }
    }
    source.nextSequence = sequence + 1;
  }

  const uint32_t id = view.message.nameId;
  if (id >= source.names.size() || !source.names[id].known) {
    drop(); // its Name frame didn't come yet (UDP: the next announcement)
    return;
  }
  const Source::Name &remote = source.names[id];
  if (remote.local < 0) {
    return; // not one of ours
  }
  LocalName &local = _names[size_t(remote.local)];
  SymbolId symbol = UndefinedSymbol;
  if (view.message.symbol != wire::NoSymbol) {
    if (_store == nullptr) {
      symbol = view.message.symbol;
    } else {
      if (view.message.symbol >= source.symbols.ours.size() ||
          (symbol = source.symbols.ours[view.message.symbol]) >= Unknown) {
        if (symbol == Unknown) {
          unknown(source, source.symbols, view.message.symbol, local);
        } else {
          drop(); // its Symbol frame didn't come yet, or our table is full
        }
        return;
      }
    }
  }
  if (_trackKeys) {
    // Live messages and the latest values of a recovery meet: only a newer message of the key is published
    const uint64_t slot = view.message.symbol == wire::NoSymbol ? 0 : view.message.symbol + 1;
    if (slot >= MaxRemoteSymbols) {
      drop();
      return;
    }
    if (source.keyLast.size() <= id) {
      source.keyLast.resize(id + 1);
    }
    std::vector<uint64_t> &last = source.keyLast[id];
    if (last.size() <= slot) {
      last.resize(std::max<size_t>(slot + 1, last.size() * 2), 0);
    }
    if (sequence <= last[slot]) {
      return; // we have this message, or a newer one of the key
    }
    last[slot] = sequence;
  }
  const MsgInfo &info = *local.info;
  if (!validRecord(info.dims, info.dimsOffset, remote.fixedSize, view.record, view.message.size)) {
    drop();
    return;
  }
  bool asIs = !remote.convert; // and its arrays have our elements' sizes
  if (info.dims > 0) {
    const Dim *dims = dimsOf(info, view.record);
    for (uint32_t k = 0; k < info.dims; ++k) {
      if (dims[k].count > local.capacities[k]) {
        drop(); // our dispatchers and rings are sized for the capacities of the config
        return;
      }
      asIs = asIs && dims[k].elemSize >= info.elemSize[k];
    }
  }
  const void *msg = view.record;
  if (!asIs) {
    msg = converted(source, remote, local, view.record, id);
    if (msg == nullptr) {
      if (_unknownAt.map != nullptr) {
        unknown(source, *std::exchange(_unknownAt.map, nullptr), _unknownAt.index, local);
      } else {
        drop(); // a symbol whose Symbol frame didn't come yet, or that no table of ours reads
      }
      return;
    }
  }
  local.publisher.publish(symbol, msg);
  if (_latency != nullptr && origin == Origin::Live) {
    _latency->recordSince(_readTicks);
  }
  _received.store(_received.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (conflated) {
    _conflated.store(_conflated.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  }
}

NetSubscriberNode::Received NetSubscriberNode::receiveFrames(
    netio::Socket &socket, netio::Tls *tls, StreamBuffer &buffer, Source &source, std::string &error, Origin origin) {
  if (buffer.data == nullptr) {
    buffer.size = 1u << 16;
    buffer.data = std::make_unique<uint64_t[]>(buffer.size / 8);
  } else if (buffer.filled == buffer.size) {
    // A frame larger than the buffer: room for it, aligned to 8 like the frames in it
    auto larger = std::make_unique<uint64_t[]>(buffer.size * 2 / 8);
    std::memcpy(larger.get(), buffer.data.get(), buffer.filled);
    buffer.data = std::move(larger);
    buffer.size *= 2;
  }
  std::byte *bytes = buffer.bytes();
  const size_t room = buffer.size - buffer.filled;
  const ssize_t count = tls != nullptr ? tls->receive(bytes + buffer.filled, room)
                                       : netio::receiveSome(socket, bytes + buffer.filled, room);
  if (count == 0) {
    error = "closed by the publisher";
    return Received::Closed;
  }
  if (count < 0) {
    if (tls != nullptr && !tls->error().empty()) {
      error = tls->error();
      return Received::Error;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return Received::Nothing;
    }
    error = netio::errorText(errno);
    return Received::Error;
  }
  if (origin == Origin::Live) {
    readDone();
  }
  buffer.filled += size_t(count);
  size_t offset = 0;
  if (!handle(source, {bytes, buffer.filled}, offset, error, origin)) {
    error = "wrong data: " + error;
    return Received::Error;
  }
  // The start of a frame stays: to the start of the buffer, still aligned to 8
  std::memmove(bytes, bytes + offset, buffer.filled - offset);
  buffer.filled -= offset;
  return Received::Frames;
}

uint32_t NetSubscriberNode::filledOf(const wire::SymbolView &view) {
  return view.symbol.filled == 0 ? view.symbol.fixedSize : std::min(view.symbol.filled, view.symbol.fixedSize);
}

uint32_t NetSubscriberNode::prefixOf(const Source &source, const wire::SymbolView &view) const {
  if (view.symbol.type == source.levelsType) {
    return std::min(source.levelsPrefix, view.symbol.fixedSize); // the record has no more, whatever the Hello said
  }
  // An older publisher, without levels in its Hello: its type, if it is ours or one of our parents
  const SymbolLevel level{view.symbol.type, view.symbol.version, view.symbol.fixedSize};
  return commonPrefix({&level, 1}, 0, _store->info());
}

void NetSubscriberNode::receiveSymbol(const Source &source,
                                      Source::IdMap &symbols,
                                      std::unordered_map<uint64_t, uint32_t> &partly,
                                      uint32_t table,
                                      const std::vector<int32_t> &refs,
                                      uint32_t prefix,
                                      const wire::SymbolView &view) {
  const uint64_t index = view.symbol.index;
  if (symbols.ours.size() <= index) {
    symbols.ours.resize(index + 1, UndefinedSymbol);
  }
  // An index is the same symbol for the whole session of the publisher: a symbol announced again is known, and costs
  // no lookup. One that failed (our table full, a record not valid, a symbol our table doesn't have) is tried again.
  // One received partly filled is filled when it comes with more.
  SymbolId &local = symbols.ours[index];
  const uint32_t filled = std::min(filledOf(view), prefix);
  if (local >= Unknown) {
    local = internSymbol(source, table, refs, view, prefix);
    if (local == Unknown && _unknownSymbols == UnknownSymbols::Fail) {
      const RecordInfo &info = _tables[table].store->info();
      symbols.unknown[index] = std::string(info.type) + " " + symbolName(info, _tables[table].key->data());
    }
    if (local < Unknown && filled < prefix) {
      partly[index] = filled;
    }
    // A table that only this publisher fills gets its IDs: its messages that name only those pass as they came
    while (symbols.same < symbols.ours.size() && symbols.ours[symbols.same] == symbols.same) {
      ++symbols.same;
    }
  } else if (!partly.empty()) {
    auto at = partly.find(index);
    if (at != partly.end() && filled > at->second && internSymbol(source, table, refs, view, prefix) == local) {
      at->second = filled;
      if (filled >= prefix) {
        partly.erase(at);
      }
    }
  }
}

void NetSubscriberNode::mapRefs(Source &source,
                                const Source::Name &remote,
                                std::vector<int32_t> &fieldMaps,
                                const wire::NameView &view,
                                bool first) {
  SymbolLevel levels[MaxSymbolLevels];
  const auto levelsOf = [&](uint32_t table) {
    const wire::NameTable named = view.table(table);
    for (uint32_t i = 0; i < named.levelCount; ++i) {
      levels[i] = view.level(named.firstLevel + i);
    }
    return named;
  };
  // Each table of the publisher goes into one of ours, from the first Name that names it, also a Name we don't
  // publish: the publisher sends a symbol once. When several of ours read it, the first field that names it decides.
  for (uint32_t t = 0; t < view.tableCount; ++t) {
    const wire::NameTable named = levelsOf(t);
    if (named.frames == source.levelsType ||
        std::ranges::find(source.refMaps, named.frames, &Source::RefMap::type) != source.refMaps.end()) {
      continue;
    }
    Source::RefMap map;
    map.type = named.frames;
    uint32_t readers = 0;
    for (size_t r = 0; r < _tables.size(); ++r) {
      const uint32_t prefix =
          commonPrefix({levels, named.levelCount}, levels[named.identity].type, _tables[r].store->info());
      if (prefix != 0) {
        ++readers;
        map.table = int32_t(r);
        map.prefix = prefix;
      }
    }
    if (readers <= 1) {
      source.refMaps.push_back(std::move(map));
    }
  }
  // The fields of the symbols of each table, once for the session. mapFields() may add maps (a table that several of
  // ours read): until none is added.
  const auto describe = [&] {
    for (bool added = true; added;) {
      added = false;
      for (uint32_t t = 0; t < view.tableCount; ++t) {
        const wire::NameTable named = view.table(t);
        const TypeId type = named.frames;
        if (type == source.levelsType) {
          if (!source.mainDescribed) {
            source.mainDescribed = true;
            source.mainRefs = mapFields(source, view, _tables[0].places, _tables[0].tables, true, named.firstRef,
                                        named.refCount, true, "symbols of " + std::string(_store->info().type));
          }
          continue;
        }
        const auto at = std::ranges::find(source.refMaps, type, &Source::RefMap::type);
        if (at != source.refMaps.end() && at->table >= 0 && !at->described) {
          const size_t m = size_t(at - source.refMaps.begin()), maps = source.refMaps.size();
          const OurTable &ours = _tables[size_t(at->table)];
          source.refMaps[m].described = true;
          std::vector<int32_t> refs =
              mapFields(source, view, ours.places, ours.tables, true, named.firstRef, named.refCount, true,
                        "symbols of " + std::string(ours.store->info().type));
          source.refMaps[m].refs = std::move(refs);
          added = added || source.refMaps.size() != maps;
        }
      }
    }
  };
  describe();
  if (remote.local < 0) {
    return;
  }
  const LocalName &local = _names[size_t(remote.local)];
  fieldMaps.assign(local.refs.size(), Source::NoMap);
  if (local.refs.empty()) {
    return;
  }
  if (view.tableCount == 0) {
    // An older version of the message may have none of the fields
    if (first && detail::hasSymbolIds(*local.info, local.refs, remote.fixedSize)) {
      NN_LOG_ERROR(logger(),
                   "{} {}: message {} of publisher {} comes without the tables of its symbol ID fields (the publisher "
                   "has no symbols, or is older): those that name a symbol are dropped",
                   _kind, name(), local.name, source.publisher);
    }
    return;
  }
  const size_t maps = source.refMaps.size();
  fieldMaps =
      mapFields(source, view, local.refs, local.refTables, false, 0, view.refCount, first, "message " + local.name);
  if (source.refMaps.size() != maps) {
    describe();
  }
}

std::vector<int32_t> NetSubscriberNode::mapFields(Source &source,
                                                  const wire::NameView &view,
                                                  std::span<const detail::SymbolIdPlace> places,
                                                  std::span<const uint32_t> tables,
                                                  bool ofTable,
                                                  uint32_t firstRef,
                                                  uint32_t refCount,
                                                  bool log,
                                                  const std::string &of) {
  std::vector<int32_t> maps(places.size(), Source::NoMap);
  SymbolLevel levels[MaxSymbolLevels];
  for (size_t p = 0; p < places.size(); ++p) {
    const detail::SymbolIdPlace &place = places[p];
    const auto refAt = [&](uint32_t i) { return ofTable ? view.tableRef(firstRef + i) : view.ref(i); };
    uint32_t i = 0;
    while (i < refCount &&
           !(refAt(i).offset == place.offset && refAt(i).dim == place.dim && refAt(i).count == place.count)) {
      ++i;
    }
    if (i == refCount) {
      continue; // the publisher's version doesn't have it: its default after the conversion, or what upgrade() sets
    }
    const wire::NameTable named = view.table(refAt(i).table);
    for (uint32_t l = 0; l < named.levelCount; ++l) {
      levels[l] = view.level(named.firstLevel + l);
    }
    const uint32_t ours = tables[p];
    int32_t map = Source::NoMap;
    if (named.frames == source.levelsType) {
      if (ours == 0) {
        map = Source::MainMap;
      }
    } else if (auto at = std::ranges::find(source.refMaps, named.frames, &Source::RefMap::type);
               at == source.refMaps.end()) {
      // Several of our tables read it: this field decides
      const uint32_t prefix =
          commonPrefix({levels, named.levelCount}, levels[named.identity].type, _tables[ours].store->info());
      if (prefix != 0) {
        map = int32_t(source.refMaps.size());
        source.refMaps.push_back({named.frames, int32_t(ours), prefix, {}, {}, {}, false});
      }
    } else if (at->table == int32_t(ours)) {
      map = int32_t(at - source.refMaps.begin());
    }
    maps[p] = map;
    if (map == Source::NoMap && log) {
      NN_LOG_ERROR(logger(),
                   "{} {}: the symbol ID fields of {} from publisher {} name symbols of {} that our table {} doesn't "
                   "read: their table has no type in common with it, tells symbols apart by another type, or goes into "
                   "another table of ours. {}",
                   _kind, name(), of, source.publisher, place.symbols->type, _tables[ours].store->info().type,
                   ofTable ? "Those fields are UndefinedSymbol here." : "Its messages that name one are dropped.");
      log = false;
    }
  }
  return maps;
}

SymbolId NetSubscriberNode::ourSymbol(const Source &source, int32_t map, uint64_t index) {
  const Source::IdMap *symbols = idMap(source, map);
  return symbols != nullptr ? symbols->at(index) : UndefinedSymbol;
}

SymbolId NetSubscriberNode::ourField(const Source &source, int32_t map, uint64_t index) {
  const Source::IdMap *symbols = idMap(source, map);
  const SymbolId id = symbols != nullptr ? symbols->at(index) : UndefinedSymbol;
  if (id == Unknown) [[unlikely]] {
    _unknownAt = {symbols, index};
    return UndefinedSymbol;
  }
  return id;
}

NN_NOINLINE NN_COLD void
NetSubscriberNode::unknown(const Source &source, const Source::IdMap &map, uint64_t index, const LocalName &local) {
  _unknown.store(_unknown.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (_unknownSymbols == UnknownSymbols::Fail) {
    const auto name = map.unknown.find(index);
    engine().fail(*this, "message " + local.name + " of publisher " + source.publisher + " names the symbol " +
                             (name != map.unknown.end() ? name->second : "#" + std::to_string(index)) +
                             ", which our table doesn't have (unknownSymbols: fail)");
  }
}

NN_ALWAYS_INLINE bool NetSubscriberNode::sameIds(
    const Source &source, const Source::Name &remote, const LocalName &local, const void *record, uint32_t name) {
  const MsgInfo &info = *local.info;
  bool ours = remote.fixedSize >= info.size; // our layout, or a newer one
  for (uint32_t k = 0; k < info.dims; ++k) {
    ours &= dimsOf(info, record)[k].elemSize >= info.elemSize[k];
  }
  const std::vector<int32_t> &maps = source.nameMaps[name];
  return ours && detail::allSymbolIdFields(info, local.converted->fields, record, [&](uint32_t place, SymbolId value) {
           const Source::IdMap *map = idMap(source, maps[place]);
           return value + 1 <= (map != nullptr ? map->same : 0); // UndefinedSymbol + 1 is 0
         });
}

NN_ALWAYS_INLINE bool
NetSubscriberNode::translateIds(const Source &source, const std::vector<int32_t> &maps, LocalName &local) {
  bool all = true;
  Conversion &converted = *local.converted;
  detail::forEachSymbolIdField(*local.info, converted.fields, converted.record.data(),
                               [&](uint32_t place, SymbolId &value) {
                                 if (value != UndefinedSymbol) {
                                   value = ourField(source, maps[place], value);
                                   all &= value != UndefinedSymbol;
                                 }
                               });
  return all;
}

// Out of line: the messages that need none keep their registers
NN_NOINLINE const void *NetSubscriberNode::converted(
    const Source &source, const Source::Name &remote, LocalName &local, const void *record, uint32_t name) {
  if (remote.version < local.info->version) [[unlikely]] {
    return convertedOlder(source, remote, local, record, name);
  }
  Conversion &converted = *local.converted;
  if (!converted.fields.empty() && sameIds(source, remote, local, record, name)) {
    return record;
  }
  convertRecord(remote.fixedSize, *local.info, record, converted.record.data());
  if (converted.fields.empty()) {
    return converted.record.data();
  }
  _translated.store(_translated.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  return translateIds(source, source.nameMaps[name], local) ? converted.record.data() : nullptr;
}

// The fields of the publisher's version get our IDs before upgrade(), which may copy them. Those it doesn't have get
// their defaults, or the value of upgrade(). Out of line: the other versions keep their registers.
NN_NOINLINE const void *NetSubscriberNode::convertedOlder(
    const Source &source, const Source::Name &remote, LocalName &local, const void *record, uint32_t name) {
  const MsgInfo &info = *local.info;
  void *out = local.converted->record.data();
  convertRecord(remote.fixedSize, info, record, out);
  if (!local.refs.empty()) {
    _translated.store(_translated.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    const std::vector<int32_t> &maps = source.nameMaps[name];
    bool all = true;
    detail::forEachConvertedSymbolId(info, local.refs, out, record, remote.fixedSize,
                                     [&](size_t place, SymbolId &value) {
                                       if (value == UndefinedSymbol) {
                                         return;
                                       }
                                       value = ourField(source, maps[place], value);
                                       all = all && value != UndefinedSymbol;
                                     });
    if (!all) {
      return nullptr;
    }
  }
  if (info.upgrade != nullptr) {
    info.upgrade(out, remote.version);
  }
  return out;
}

SymbolId NetSubscriberNode::internSymbol(const Source &source,
                                         uint32_t table,
                                         const std::vector<int32_t> &refs,
                                         const wire::SymbolView &view,
                                         uint32_t prefix) {
  OurTable &ours = _tables[table];
  const RecordInfo &info = ours.store->info();
  // The arrays come with the struct of the type that declares them, or of one derived from it
  const bool arrays = info.dims != 0 && prefix >= info.dimsOffset + info.dims * sizeof(Dim);
  if (prefix == 0 || !validRecord(arrays ? info.dims : 0, arrays ? info.dimsOffset : 0, view.symbol.fixedSize,
                                  view.record, view.symbol.size)) {
    return UndefinedSymbol;
  }
  const void *record = view.record;
  if (!ours.places.empty()) {
    // Its symbol ID fields name the publisher's symbols: ours instead. One the publisher didn't send before (a cycle of
    // SymbolIds), or of a table we don't read, is UndefinedSymbol.
    _symbolCopy.resize((view.symbol.size + 7) / 8);
    std::memcpy(_symbolCopy.data(), view.record, view.symbol.size);
    detail::forEachSymbolId(
        info, ours.places, static_cast<void *>(_symbolCopy.data()), prefix, [&](size_t place, SymbolId &value) {
          const SymbolId id = ourSymbol(source, place < refs.size() ? refs[place] : Source::NoMap, value);
          value = id >= Unknown ? UndefinedSymbol : id;
        });
    record = _symbolCopy.data();
  }
  // The fields the publisher filled: the others are 0 there, and stay to fill here
  if (_unknownSymbols != UnknownSymbols::Add) {
    const SymbolId id = ours.store->fillRecord(record, prefix, ours.key->data(), filledOf(view));
    return id != UndefinedSymbol ? id : Unknown;
  }
  return ours.store->internRecord(record, prefix, ours.key->data(), filledOf(view));
}

// TcpSubscriberNode

TcpSubscriberNode::TcpSubscriberNode(Engine &engine, const NodeConfig &config)
    : NetSubscriberNode(engine, config, "tcp subscriber", TcpKeys) {
  _address = params().at("connect").asString();
  netio::resolveParam(params(), "connect");
  _reconnect = readInterval(params(), "reconnect", std::chrono::seconds(1));
  _timeout = readInterval(params(), "timeout", std::chrono::seconds(5));
  _receiveBuffer = params().has("receiveBuffer") ? int(params()["receiveBuffer"].asUnsigned(INT32_MAX)) : 0;
  _snapshot = readSnapshot();
  if (params().has("tls")) {
    // The certificate must be for the host of connect, unless serverName says another name
    std::string_view host = std::string_view(_address).substr(0, _address.rfind(':'));
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
      host = host.substr(1, host.size() - 2);
    }
    _serverName = host;
    _tls = netio::readClientTls(params()["tls"], _serverName);
  }
  _buffer.size = 1u << 20;
  _buffer.data = std::make_unique<uint64_t[]>(_buffer.size / 8);
}

TcpSubscriberNode::~TcpSubscriberNode() = default;

void TcpSubscriberNode::disconnect(const std::string &why) {
  if (_socket) {
    NN_LOG_WARNING(logger(), "{} {}: disconnected from {}: {}", kind(), name(), _address, why);
    if (_session) {
      _session->shutdown();
      _session.reset();
    }
    io().unwatch(_socket->fd());
    _socket.reset();
  }
  _connecting = false;
  _connected.store(false, std::memory_order_relaxed);
  _buffer.filled = 0;
  _request = Request::None;
  _nextAttempt = std::chrono::steady_clock::now() + _reconnect;
}

bool TcpSubscriberNode::step() {
  if (!_socket) {
    return false;
  }
  if (_connecting) {
    const int result = netio::connectResult(*_socket);
    if (result == EINPROGRESS) {
      return false;
    }
    if (result != 0) {
      disconnect(netio::errorText(result));
      return true;
    }
    _connecting = false;
    _lastReceive = std::chrono::steady_clock::now(); // the handshake too must end within timeout
    if (_snapshot) {
      _request = Request::ToSend;
      _requestOut.clear();
      wire::appendSnapshot(_requestOut);
    }
    io().watch(_socket->fd(), true, false);
    if (!_tls) {
      markConnected("");
      return true;
    }
    try {
      _session = netio::Tls::client(_tls, _socket->fd(), _serverName);
    } catch (const std::exception &e) {
      disconnect(e.what());
      return true;
    }
  }
  if (_session && !_session->established()) {
    const int done = _session->handshake();
    if (done < 0) {
      disconnect("TLS handshake failed: " + _session->error());
      return true;
    }
    io().watch(_socket->fd(), true, _session->wantsWrite());
    if (done == 0) {
      return false;
    }
    // TLS 1.3: the publisher checks the subscriber's certificate after the subscriber's part of the handshake, so the
    // connection counts at the first frames, which only an accepted subscriber gets
    _accepted = false;
  }
  if (_request == Request::ToSend && !sendSnapshotRequest()) {
    return true;
  }
  std::string error;
  switch (receiveFrames(*_socket, _session.get(), _buffer, _source, error, Origin::Live)) {
  case Received::Nothing:
    if (_session) {
      io().watch(_socket->fd(), true, _session->wantsWrite());
    }
    return false;
  case Received::Frames:
    _lastReceive = std::chrono::steady_clock::now();
    if (_session && !_accepted) {
      _accepted = true;
      markConnected(", " + _session->describe());
    }
    if (_request == Request::Sent && _source.latestRuns != _runsAtRequest) {
      _request = Request::None;
      snapshotReceived(_source);
    }
    return true;
  case Received::Closed:
  case Received::Error:
    disconnect(error);
    return true;
  }
  return true;
}

bool TcpSubscriberNode::sendSnapshotRequest() {
  const ssize_t count = _session ? _session->send(_requestOut.data(), _requestOut.size())
                                 : netio::sendSome(*_socket, _requestOut.data(), _requestOut.size());
  if (count < 0) {
    disconnect(_session ? _session->error() : netio::errorText(errno));
    return false;
  }
  _requestOut.erase(0, size_t(count));
  if (_requestOut.empty()) {
    _request = Request::Sent;
    _runsAtRequest = _source.latestRuns;
    _requested = std::chrono::steady_clock::now();
  }
  return true;
}

void TcpSubscriberNode::markConnected(const std::string &how) {
  _connected.store(true, std::memory_order_relaxed);
  _connections.fetch_add(1, std::memory_order_relaxed);
  NN_LOG_INFO(logger(), "{} {}: connected to {}{}", kind(), name(), _address, how);
}

void TcpSubscriberNode::tick() {
  const auto now = std::chrono::steady_clock::now();
  if (_socket && !_connecting && now - _lastReceive > _timeout) {
    disconnect("nothing received for " + util::formatDuration(_timeout));
  }
  if (_request == Request::Sent && now - _requested > RecoveryTimeout) {
    NN_LOG_WARNING(logger(),
                   "{} {}: no latest values from {} after {}: the TcpPublisher keeps them with snapshot or "
                   "conflate",
                   kind(), name(), _address, util::formatDuration(RecoveryTimeout));
    _request = Request::None;
  }
  if (!_socket && now >= _nextAttempt) {
    connect();
  }
}

void TcpSubscriberNode::connect() {
  try {
    _socket = std::make_unique<netio::Socket>(netio::tcpConnect(netio::resolve(_address), {0, _receiveBuffer}));
    _connecting = true;
    io().watch(_socket->fd(), false, true); // wakes up when connected
  } catch (const std::exception &e) {
    disconnect(e.what());
  }
}

void TcpSubscriberNode::closeSockets() {
  if (_session) {
    _session->shutdown();
    _session.reset();
  }
  if (_socket) {
    io().unwatch(_socket->fd());
    _socket.reset();
  }
  _connected.store(false, std::memory_order_relaxed);
}

// UdpSubscriberNode

/// The connection to a UdpPublisher with QUIC: its datagrams, the stream of a recovery
struct UdpSubscriberNode::QuicLink final : netio::Quic::Events {
  explicit QuicLink(UdpSubscriberNode &node)
      : node(node), datagram(std::make_unique<uint64_t[]>(netio::DatagramReceiver::MaxDatagram / 8)) {}
  UdpSubscriberNode &node;
  std::unique_ptr<netio::Quic> quic;
  std::unique_ptr<uint64_t[]> datagram; // aligned to 8: the records are read in place
  int64_t recoveryStream = -1;
  bool snapshotDue = false;  // with snapshot: the latest values of this connection are asked for
  bool snapshotting = false; // the recovery in flight is the snapshot, not a gap's
  StreamBuffer recovery;
  std::chrono::steady_clock::time_point recoveryStarted{}, nextRecovery{};

  void onHandshake(netio::Quic &) override {} // connected at the first frames: the publisher may still refuse it
  void onDatagram(netio::Quic &, std::span<const std::byte> data) override {
    if (data.size() > netio::DatagramReceiver::MaxDatagram) {
      return;
    }
    if (!node._connected.load(std::memory_order_relaxed)) {
      // TLS 1.3: the publisher checks the subscriber's certificate after the subscriber's part of the handshake, so
      // the connection counts at the first frames, which only an accepted subscriber gets
      node._connected.store(true, std::memory_order_relaxed);
      node._connections.fetch_add(1, std::memory_order_relaxed);
      snapshotDue = node._snapshot;
      NN_LOG_INFO(node.logger(), "{} {}: connected to {}, {}", node.kind(), node.name(), node._address,
                  quic->describe());
    }
    auto *bytes = reinterpret_cast<std::byte *>(datagram.get());
    std::memcpy(bytes, data.data(), data.size());
    size_t offset = 0;
    std::string error;
    if (!node.handle(node._quicSource, {bytes, data.size()}, offset, error) || offset != data.size()) {
      node._invalid.fetch_add(1, std::memory_order_relaxed);
    }
  }
  void onStreamData(netio::Quic &, int64_t id, std::span<const std::byte> data, bool fin) override {
    if (id != recoveryStream) {
      return; // of a recovery given up
    }
    if (recovery.data == nullptr) {
      recovery.size = 1u << 16;
      recovery.data = std::make_unique<uint64_t[]>(recovery.size / 8);
    }
    if (recovery.filled + data.size() > recovery.size) {
      // Room for a frame larger than the buffer, aligned to 8 like the frames in it
      size_t size = recovery.size;
      while (recovery.filled + data.size() > size) {
        size *= 2;
      }
      auto larger = std::make_unique<uint64_t[]>(size / 8);
      std::memcpy(larger.get(), recovery.data.get(), recovery.filled);
      recovery.data = std::move(larger);
      recovery.size = size;
    }
    std::byte *bytes = recovery.bytes();
    std::memcpy(bytes + recovery.filled, data.data(), data.size());
    recovery.filled += data.size();
    size_t offset = 0;
    std::string error;
    Source &source = node._quicSource;
    if (!node.handle(source, {bytes, recovery.filled}, offset, error, Origin::Recovery)) {
      end("wrong data: " + error);
      return;
    }
    std::memmove(bytes, bytes + offset, recovery.filled - offset);
    recovery.filled -= offset;
    if (source.recovered) {
      if (snapshotting) {
        snapshotDue = false;
        node.snapshotReceived(source);
      } else {
        NN_LOG_INFO(node.logger(), "{} {}: latest values of publisher {} received, up to message {}", node.kind(),
                    node.name(), source.publisher, source.recoveredUpTo);
        node._recoveries.fetch_add(1, std::memory_order_release);
      }
      end({});
    } else if (fin) {
      end("the publisher ended the stream without the latest values");
    }
  }
  /// The recovery ended: why is empty if it succeeded
  void end(const std::string &why) {
    if (!why.empty()) {
      NN_LOG_WARNING(node.logger(), "{} {}: recovery from publisher {} failed: {}", node.kind(), node.name(),
                     node._quicSource.publisher, why);
      nextRecovery = std::chrono::steady_clock::now() + RecoveryRetry;
    }
    recoveryStream = -1;
    recovery.filled = 0;
  }
  /// After a gap (recover), or when connected (snapshot), asks the publisher for the latest values on a new stream
  void recover() {
    Source &source = node._quicSource;
    const auto now = std::chrono::steady_clock::now();
    const bool gap = node._recover && source.lostUpTo > source.recoveredUpTo;
    const bool snapshot = snapshotDue && source.session != 0; // after the Hello, which says if the publisher keeps them
    if (recoveryStream >= 0 || (!gap && !snapshot) || now < nextRecovery) {
      return;
    }
    if (source.recoveryPort == 0) {
      if (snapshot) {
        NN_LOG_WARNING(node.logger(), "{} {}: publisher {} keeps no latest values (recovery: true): no snapshot",
                       node.kind(), node.name(), source.publisher);
        snapshotDue = false;
      }
      return;
    }
    recoveryStream = quic->openStream();
    if (recoveryStream < 0) {
      return;
    }
    quic->writeStream(recoveryStream, {}, true); // the request: an empty stream
    recoveryStarted = now;
    source.recovered = false;
    snapshotting = snapshot;
    if (snapshot) {
      NN_LOG_INFO(node.logger(), "{} {}: gets the latest values of publisher {}", node.kind(), node.name(),
                  source.publisher);
    } else {
      NN_LOG_INFO(node.logger(), "{} {}: messages of publisher {} lost up to {}: gets the latest values", node.kind(),
                  node.name(), source.publisher, source.lostUpTo);
    }
  }
};

UdpSubscriberNode::UdpSubscriberNode(Engine &engine, const NodeConfig &config)
    : NetSubscriberNode(engine, config, "udp subscriber", UdpKeys) {
  _address = params().at("address").asString();
  netio::resolveParam(params(), "address");
  _interface = params().has("interface") ? params()["interface"].asString() : std::string();
  _receiveBuffer = params().has("receiveBuffer") ? int(params()["receiveBuffer"].asUnsigned(INT32_MAX)) : 0;
  _recover = params().has("recover") && params()["recover"].asBool();
  if (_recover) {
    trackKeys();
  }
  _snapshot = readSnapshot();
  _reconnect = readInterval(params(), "reconnect", std::chrono::seconds(1));
  if (params().has("quic")) {
    const ConfigValue &quic = params()["quic"];
    if (!netio::Quic::available()) {
      throw ConfigError(quic.location(), "quic needs a build with -DNNATIVE_HTTP3=ON");
    }
    if (netio::isMulticast(netio::resolve(_address))) {
      throw ConfigError(params()["address"].location(), "quic: address is the publisher's, not a multicast group");
    }
    if (params().has("interface")) {
      throw ConfigError(params()["interface"].location(), "interface is for multicast, not quic");
    }
    // The certificate must be for the host of address, unless serverName says another name
    std::string_view host = std::string_view(_address).substr(0, _address.rfind(':'));
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
      host = host.substr(1, host.size() - 2);
    }
    _serverName = host;
    _quic = netio::readClientTls(quic, _serverName, "quic");
  }
}

UdpSubscriberNode::~UdpSubscriberNode() = default;

void UdpSubscriberNode::openSockets() {
  if (_quic) {
    try {
      // Any local address and port, of the family of the publisher's
      const bool v6 = netio::resolve(_address).ss_family == AF_INET6;
      _socket = std::make_unique<netio::Socket>(
          netio::udpReceiver(netio::resolve(v6 ? "[::]:0" : "0.0.0.0:0"), "", _receiveBuffer));
    } catch (const std::invalid_argument &e) {
      throw ConfigError(params()["address"].location(), e.what());
    }
    _port.store(netio::portOf(_socket->localAddress()), std::memory_order_relaxed);
    _receiver = std::make_unique<netio::DatagramReceiver>();
    _quicTimer = std::make_unique<netio::QuicTimer>(io(), [this] {
      const uint64_t now = netio::Quic::now();
      if (_link && _link->quic->expiry() <= now) {
        _lastQuicWrite = now;
        if (!_link->quic->expire(*_socket)) {
          disconnectQuic(_link->quic->error());
        }
      }
      if (_link) {
        armQuic();
      } else {
        _quicTimer->set(UINT64_MAX);
      }
    });
    io().watch(_socket->fd(), true, false);
    connectQuic(); // the first attempt, before the start
    return;
  }
  try {
    _socket = std::make_unique<netio::Socket>(netio::udpReceiver(netio::resolve(_address), _interface, _receiveBuffer));
  } catch (const std::invalid_argument &e) {
    throw ConfigError(params()["address"].location(), e.what());
  }
  _port.store(netio::portOf(_socket->localAddress()), std::memory_order_relaxed);
  _receiver = std::make_unique<netio::DatagramReceiver>();
  io().watch(_socket->fd(), true, false);
}

UdpSubscriberNode::Sender &UdpSubscriberNode::senderOf(const sockaddr_storage &from, socklen_t length) {
  // A few publishers: a search without allocation, the last one first
  if (_lastSource < _sources.size() && _sources[_lastSource].length == length &&
      std::memcmp(&_sources[_lastSource].address, &from, length) == 0) {
    return _sources[_lastSource];
  }
  for (size_t i = 0; i < _sources.size(); ++i) {
    if (_sources[i].length == length && std::memcmp(&_sources[i].address, &from, length) == 0) {
      _lastSource = i;
      return _sources[i];
    }
  }
  Sender sender{};
  sender.address = from;
  sender.length = length;
  sender.source = std::make_unique<Source>();
  _sources.push_back(std::move(sender));
  _lastSource = _sources.size() - 1;
  return _sources.back();
}

bool UdpSubscriberNode::recover(Sender &sender) {
  Source &source = *sender.source;
  if (!sender.recovery) {
    const bool gap = _recover && source.lostUpTo > source.recoveredUpTo;
    const bool snapshot = _snapshot && source.snapshotDue; // a new session: its Hello came
    if (!gap && !snapshot) {
      return false;
    }
    if (source.recoveryPort == 0) {
      if (snapshot) {
        NN_LOG_WARNING(logger(), "{} {}: publisher {} keeps no latest values (no recovery): no snapshot", kind(),
                       name(), source.publisher);
        source.snapshotDue = false;
      }
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < sender.nextAttempt) {
      return false;
    }
    const sockaddr_storage address = netio::withPort(sender.address, source.recoveryPort);
    try {
      sender.recovery = std::make_unique<netio::Socket>(netio::tcpConnect(address));
    } catch (const std::exception &e) {
      NN_LOG_WARNING(logger(), "{} {}: recovery from {}: {}", kind(), name(), netio::describe(address), e.what());
      sender.nextAttempt = now + RecoveryRetry;
      return false;
    }
    if (snapshot) {
      NN_LOG_INFO(logger(), "{} {}: gets the latest values of publisher {} from {}", kind(), name(), source.publisher,
                  netio::describe(address));
    } else {
      NN_LOG_INFO(logger(), "{} {}: messages of publisher {} lost up to {}: gets the latest values from {}", kind(),
                  name(), source.publisher, source.lostUpTo, netio::describe(address));
    }
    sender.snapshot = snapshot;
    sender.connecting = true;
    sender.started = now;
    source.recovered = false;
    io().watch(sender.recovery->fd(), false, true);
    return true;
  }
  if (sender.connecting) {
    const int result = netio::connectResult(*sender.recovery);
    if (result == EINPROGRESS) {
      return false;
    }
    if (result != 0) {
      endRecovery(sender, netio::errorText(result));
      return true;
    }
    sender.connecting = false;
    io().watch(sender.recovery->fd(), true, false);
    return true;
  }
  std::string error;
  switch (receiveFrames(*sender.recovery, nullptr, sender.buffer, source, error, Origin::Recovery)) {
  case Received::Nothing:
    return false;
  case Received::Frames:
    if (source.recovered) {
      if (sender.snapshot) {
        source.snapshotDue = false;
        endRecovery(sender, {});
        snapshotReceived(source);
      } else {
        NN_LOG_INFO(logger(), "{} {}: latest values of publisher {} received, up to message {}", kind(), name(),
                    source.publisher, source.recoveredUpTo);
        endRecovery(sender, {});
        _recoveries.fetch_add(1, std::memory_order_release);
      }
    }
    return true;
  case Received::Closed:
  case Received::Error:
    endRecovery(sender, error);
    return true;
  }
  return true;
}

void UdpSubscriberNode::endRecovery(Sender &sender, const std::string &why) {
  if (!why.empty()) {
    NN_LOG_WARNING(logger(), "{} {}: recovery from publisher {} failed: {}", kind(), name(), sender.source->publisher,
                   why);
    sender.nextAttempt = std::chrono::steady_clock::now() + RecoveryRetry;
  }
  if (sender.recovery) {
    io().unwatch(sender.recovery->fd());
    sender.recovery.reset();
  }
  sender.connecting = false;
  sender.buffer.filled = 0;
}

void UdpSubscriberNode::tick() {
  const auto now = std::chrono::steady_clock::now();
  if (_quic) {
    if (!_link && _socket && now >= _nextAttempt) {
      connectQuic();
    } else if (_link && _link->recoveryStream >= 0 && now - _link->recoveryStarted > RecoveryTimeout) {
      _link->end("no snapshot after " + util::formatDuration(RecoveryTimeout));
    }
    return;
  }
  for (Sender &sender : _sources) {
    if (sender.recovery && now - sender.started > RecoveryTimeout) {
      endRecovery(sender, "no snapshot after " + util::formatDuration(RecoveryTimeout));
    }
  }
}

void UdpSubscriberNode::connectQuic() {
  try {
    _link = std::make_unique<QuicLink>(*this);
    _link->quic = netio::Quic::connect(_quic, *_link, _socket->localAddress(), netio::resolve(_address), _serverName);
  } catch (const std::exception &e) {
    _link.reset();
    NN_LOG_WARNING(logger(), "{} {}: can't connect to {}: {}", kind(), name(), _address, e.what());
    _nextAttempt = std::chrono::steady_clock::now() + _reconnect;
    return;
  }
  if (!_link->quic->flush(*_socket)) {
    disconnectQuic(_link->quic->error());
    return;
  }
  armQuic();
}

void UdpSubscriberNode::armQuic() {
  netio::Quic &quic = *_link->quic;
  uint64_t expiry = quic.expiry();
  if (quic.established() && !quic.streaming() && expiry != UINT64_MAX) {
    expiry = std::max(expiry, _lastQuicWrite + QuicAckInterval);
  }
  _quicTimer->set(expiry);
  _packetsSentNow.store(quic.packetsSent(), std::memory_order_relaxed);
}

void UdpSubscriberNode::disconnectQuic(const std::string &why) {
  if (_connected.load(std::memory_order_relaxed)) {
    NN_LOG_WARNING(logger(), "{} {}: connection to {} lost: {}; again in {}", kind(), name(), _address, why,
                   util::formatDuration(_reconnect));
  } else {
    NN_LOG_WARNING(logger(), "{} {}: can't connect to {}: {}; again in {}", kind(), name(), _address, why,
                   util::formatDuration(_reconnect));
  }
  if (_link) {
    _link->quic->close(*_socket);
    _packetsSent.fetch_add(_link->quic->packetsSent(), std::memory_order_relaxed);
    _packetsSentNow.store(0, std::memory_order_relaxed);
    _link.reset();
  }
  _connected.store(false, std::memory_order_relaxed);
  _nextAttempt = std::chrono::steady_clock::now() + _reconnect;
  _quicTimer->set(UINT64_MAX);
}

bool UdpSubscriberNode::stepQuic() {
  netio::DatagramReceiver &receiver = *_receiver;
  bool worked = false;
  for (size_t read = 0; read < DatagramsPerStep;) {
    const size_t count = receiver.receive(*_socket);
    if (count == 0) {
      break;
    }
    readDone();
    worked = true;
    for (size_t i = 0; i < count && _link; ++i) {
      const auto data = receiver.data(i);
      if (!_link->quic->receive({reinterpret_cast<const uint8_t *>(data.data()), data.size()}, receiver.from(i))) {
        disconnectQuic(_link->quic->error());
      }
    }
    read += count;
    if (count < receiver.batch()) {
      break;
    }
  }
  if (!_link) {
    return worked;
  }
  if ((_recover || _snapshot) && _connected.load(std::memory_order_relaxed)) {
    _link->recover();
  }
  // An idle step costs nothing more. Connected, the acknowledgements wait for the timer: one write per interval.
  netio::Quic &quic = *_link->quic;
  const uint64_t now = netio::Quic::now();
  const bool urgent = !quic.established() || quic.streaming();
  bool ok = true;
  if (_quicTimer->due(now)) {
    ok = quic.expire(*_socket);
    _lastQuicWrite = now;
  } else if (urgent && (worked || quic.streaming())) {
    ok = quic.flush(*_socket);
    _lastQuicWrite = now;
  } else if (!worked) {
    return false;
  }
  if (!ok) {
    disconnectQuic(quic.error());
    return true;
  }
  armQuic();
  return worked;
}

bool UdpSubscriberNode::step() {
  if (!_socket) {
    return false;
  }
  if (_quic) {
    return stepQuic();
  }
  bool worked = false;
  netio::DatagramReceiver &receiver = *_receiver;
  for (size_t read = 0; read < DatagramsPerStep;) {
    const size_t count = receiver.receive(*_socket); // Linux: a batch in one call
    if (count == 0) {
      break;
    }
    readDone();
    worked = true;
    for (size_t i = 0; i < count; ++i) {
      const std::span<const std::byte> data = receiver.data(i);
      Source &source = *senderOf(receiver.from(i), receiver.fromLength(i)).source;
      size_t offset = 0;
      std::string error;
      if (!handle(source, data, offset, error) || offset != data.size()) {
        _invalid.fetch_add(1, std::memory_order_relaxed);
      }
    }
    read += count;
    if (count < receiver.batch()) {
      break; // nothing more now
    }
  }
  if (_recover || _snapshot) {
    for (Sender &sender : _sources) {
      worked = recover(sender) || worked;
    }
  }
  return worked;
}

void UdpSubscriberNode::closeSockets() {
  if (_quic) {
    if (_link) {
      _link->quic->close(*_socket); // the publisher knows at once
      _link.reset();
    }
    _connected.store(false, std::memory_order_relaxed);
    if (_quicTimer) {
      _quicTimer->close();
      _quicTimer.reset();
    }
    if (_socket) {
      io().unwatch(_socket->fd());
      _socket.reset();
    }
    return;
  }
  for (Sender &sender : _sources) {
    endRecovery(sender, {});
  }
  if (_socket) {
    io().unwatch(_socket->fd());
    _socket.reset();
  }
}

} // namespace native::engine
