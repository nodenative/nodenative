#include "native/engine/NetNodes.hpp"

#include "NetIo.hpp"
#include "NetQuic.hpp"
#include "NetTls.hpp"
#include "NodeParams.hpp"
#include "native/Timer.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <optional>
#include <random>

namespace native::engine {

namespace {

constexpr auto Tick = std::chrono::milliseconds(100);

// clang-format off
const std::initializer_list<std::string_view> TcpKeys = {
    "listen", "messages", "symbols", "capacity", "heartbeat", "maxClientBuffer", "conflate",
    "conflateAfter", "snapshot", "sendBuffer", "tls", "handshakeTimeout", "fullDisruptorReport",
    "fullDisruptorInterval", "latency"};
const std::initializer_list<std::string_view> UdpKeys = {
    "address", "interface", "ttl", "maxDatagram", "sendBuffer", "announce", "recovery", "quic", "messages", "symbols",
    "capacity", "heartbeat", "fullDisruptorReport", "fullDisruptorInterval", "latency"};
/// QUIC: frames waiting for a subscriber beyond that are dropped (it sees a gap), as a full buffer drops UDP datagrams
constexpr size_t MaxQuicBacklog = 1u << 20;
/// QUIC: connections at most, the handshakes included
constexpr size_t MaxQuicClients = 1024;
// clang-format on

uint32_t readCapacity(const ConfigValue &params) {
  if (!params.has("capacity")) {
    return 4096;
  }
  const uint64_t slots = params["capacity"].asUnsigned(uint64_t(1) << 31);
  if (slots < 2) {
    throw ConfigError(params["capacity"].location(), "capacity: at least 2 slots");
  }
  return uint32_t(slots);
}

/// SO_SNDBUF or SO_RCVBUF: 0 for the system's default
int readBufferSize(const ConfigValue &params, std::string_view key) {
  return params.has(key) ? int(params[key].asUnsigned(INT32_MAX)) : 0;
}

uint64_t randomSession() {
  std::random_device device;
  const uint64_t value =
      (uint64_t(device()) << 32 | device()) ^ uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
  return value == 0 ? 1 : value;
}

} // namespace

// NetPublisherNode

NetPublisherNode::NetPublisherNode(Engine &engine,
                                   const NodeConfig &config,
                                   const char *kind,
                                   std::initializer_list<std::string_view> keys)
    : DisruptorNode(engine,
                    config,
                    MessageFilter::fromConfig(readParams(config, config.type, keys).at("messages")),
                    readCapacity(config.config["params"]),
                    readFullReport(config.config["params"])),
      _kind(kind) {
  const ConfigValue &params = this->params();
  _heartbeat = readInterval(params, "heartbeat", std::chrono::seconds(1));
  _store = readSymbols(engine, params);
  if (_store != nullptr) {
    _symbolType = std::string(_store->info().type);
    _levels = symbolLevels(_store->info());
    _identityLevel = identityLevel(_store->info());
    addTableRefs(0);
  }
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(), "a " + config.type +
                                                    " sends from a thread of its own, not one that publishes its "
                                                    "messages: give the node a thread");
  }
  _io = engineThread();
  _latency = readLatency(engine, *this, "send");
  if (_latency != nullptr) {
    timeFrames();
  }
}

NetPublisherNode::~NetPublisherNode() = default;

std::string NetPublisherNode::describe() const {
  std::string names;
  for (const std::string &message : messages()) {
    names += (names.empty() ? "" : ", ") + message;
  }
  std::string refTables;
  for (const SymbolStore *table : _refTables) {
    refTables += (refTables.empty() ? " (SymbolRef fields: " : ", ") + std::string(table->info().type);
  }
  return _kind + " " + name() + " (" + _address + "): messages " + (names.empty() ? "none" : names) + "; symbols " +
         (_store == nullptr ? std::string("as they are") : _symbolType + (refTables.empty() ? "" : refTables + ")")) +
         "; thread " + thread() + " (" + (_io->options().mode == ThreadMode::Busy ? "busy" : "libuv") + ")";
}

void NetPublisherNode::subscribeCarried(Dispatcher &dispatcher, Carried &carried) {
  Dispatcher::Handler handler;
  if (timedFrames()) {
    handler = fullReport().enabled ? &forwardAndWake<true, true> : &forwardAndWake<false, true>;
  } else {
    handler = fullReport().enabled ? &forwardAndWake<true, false> : &forwardAndWake<false, false>;
  }
  if (_store != nullptr) {
    addNameRefs(dispatcher, carried.index);
  }
  dispatcher.subscribe(dispatcher.info(), _store != nullptr ? MsgSymbols::ofOrNone(*_store) : MsgSymbols::any(),
                       handler, &carried, this);
}

uint32_t NetPublisherNode::refTable(const detail::SymbolRefPlace &place, const std::string &of) {
  SymbolStore *store = nullptr;
  try {
    store = &engine().symbolStoreOf(place.symbols->id, place.symbols->type);
  } catch (const std::logic_error &e) {
    throw ConfigError(params()["symbols"].location(), _kind + " " + name() + ": the SymbolRef fields of " + of +
                                                          " go to other processes by the symbols they name, and " +
                                                          e.what());
  }
  if (store == _store) {
    return 0;
  }
  const auto at = std::ranges::find(_refTables, store);
  if (at != _refTables.end()) {
    return uint32_t(at - _refTables.begin()) + 1;
  }
  _refTables.push_back(store);
  const uint32_t table = uint32_t(_refTables.size());
  addTableRefs(table);
  return table;
}

void NetPublisherNode::addTableRefs(uint32_t table) {
  const RecordInfo &info = tableOf(table).info();
  Refs refs;
  refs.places = detail::symbolRefPlaces(info);
  for (const detail::SymbolRefPlace &place : refs.places) {
    refs.tables.push_back(refTable(place, "symbol type " + std::string(info.type)));
  }
  if (_tableRefs.size() <= table) {
    _tableRefs.resize(table + 1);
  }
  _tableRefs[table] = std::move(refs);
}

void NetPublisherNode::addNameRefs(const Dispatcher &dispatcher, uint32_t name) {
  std::vector<detail::SymbolRefPlace> places = detail::symbolRefPlaces(dispatcher.info());
  if (places.empty() && _tableRefs[0].places.empty()) {
    return;
  }
  if (_nameRefs.size() <= name) {
    _nameRefs.resize(name + 1);
  }
  NameRefs &refs = _nameRefs[name];
  for (const detail::SymbolRefPlace &place : places) {
    refs.tables.push_back(refTable(place, "message " + std::string(dispatcher.name())));
  }
  refs.places = std::move(places);
  // The tables of its Name frame: those its fields name, the one of the messages' symbols if they have fields, then
  // those that the fields of their symbols name
  std::vector<uint32_t> named; // as SentSymbol::table
  const auto indexOf = [&named](uint32_t table) {
    const auto at = std::ranges::find(named, table);
    if (at != named.end()) {
      return uint32_t(at - named.begin());
    }
    named.push_back(table);
    return uint32_t(named.size() - 1);
  };
  for (size_t p = 0; p < refs.places.size(); ++p) {
    const detail::SymbolRefPlace &place = refs.places[p];
    refs.out.refs.push_back({place.offset, place.count, place.dim, indexOf(refs.tables[p])});
  }
  if (!_tableRefs[0].places.empty()) {
    indexOf(0);
  }
  for (size_t i = 0; i < named.size(); ++i) { // named grows
    const RecordInfo &info = tableOf(named[i]).info();
    const Refs &fields = _tableRefs[named[i]];
    const std::vector<SymbolLevel> levels = symbolLevels(info);
    refs.out.tables.push_back({named[i] == 0 ? info.id : wire::refFramesType(info.id), uint32_t(refs.out.levels.size()),
                               uint16_t(levels.size()), uint16_t(identityLevel(info)),
                               uint32_t(refs.out.tableRefs.size()), uint32_t(fields.places.size())});
    refs.out.levels.insert(refs.out.levels.end(), levels.begin(), levels.end());
    for (size_t p = 0; p < fields.places.size(); ++p) {
      const detail::SymbolRefPlace &place = fields.places[p];
      refs.out.tableRefs.push_back({place.offset, place.count, place.dim, indexOf(fields.tables[p])});
    }
  }
}

void NetPublisherNode::appendName(std::string &out, uint32_t name) const {
  const Dispatcher &dispatcher = *carried()[name].dispatcher;
  wire::appendName(out, name, dispatcher.name(), dispatcher.info(),
                   name < _nameRefs.size() ? &_nameRefs[name].out : nullptr);
}

template <bool Report, bool Ticks>
void NetPublisherNode::forwardAndWake(void *context, SymbolId symbol, const void *msg) {
  forward<Report, Ticks>(context, symbol, msg);
  static_cast<NetPublisherNode *>(static_cast<Carried *>(context)->node)->_io->wake();
}

void NetPublisherNode::preStartReceive() {
  _reader.emplace(ownRing().addSubscriber("io"));
  DisruptorNode::preStartReceive(); // checks, then starts the ring
  if (_latency != nullptr) {
    _starts.reserve(ownRing().slots());
  }
  _session = randomSession();
  openSockets();
  NN_LOG_INFO(logger(), "{}", describe());
}

void NetPublisherNode::startReceive() {
  _poller = _io->addPoller([this] { return step(); });
  _ticker = _io->startTimer(Tick, [this] { tick(); });
}

void NetPublisherNode::stopReceive() {
  if (_ticker) {
    _io->removePoller(_poller);
    _ticker->close();
    _ticker.reset();
    step(); // what the publishers put in before they stopped
  }
  closeSockets();
}

bool NetPublisherNode::step() {
  beginMessages();
  uint64_t count = 0;
  _reader->poll(
      [&](const util::Frame &frame) {
        const auto *data = static_cast<const std::byte *>(frame.data);
        uint32_t size = frame.size;
        if (_latency != nullptr) {
          uint64_t start;
          std::memcpy(&start, data, sizeof(start));
          _starts.push_back(start); // reserved for the batch
          data += sizeof(start);
          size -= uint32_t(sizeof(start));
        }
        SymbolId symbol;
        std::memcpy(&symbol, data, sizeof(symbol));
        ++_sequence;
        if (_keepLatest) {
          storeLatest(frame.type, symbol, data + sizeof(SymbolId), size - uint32_t(sizeof(SymbolId)));
        }
        onMessage(frame.type, symbol, data + sizeof(SymbolId), size - uint32_t(sizeof(SymbolId)));
        ++count;
      },
      uint32_t(_starts.capacity())); // 0 without latency: one ring of frames
  if (count != 0) {
    _sent.store(_sent.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
  }
  const bool sent = flush();
  if (!_starts.empty()) {
    const uint64_t now = util::cpuTicks();
    for (const uint64_t start : _starts) {
      _latency->record(now > start ? now - start : 0);
    }
    _starts.clear();
  }
  if (count != 0 || sent) {
    const auto now = std::chrono::steady_clock::now();
    if (sent) {
      _lastSend = now;
    }
    if (count != 0) {
      _lastSequenceSent = now;
    }
  }
  return count != 0 || sent;
}

void NetPublisherNode::encode(Stream &stream,
                              uint32_t name,
                              SymbolId symbol,
                              const void *record,
                              uint32_t size,
                              uint64_t sequence,
                              uint16_t flags) {
  if (stream.names.size() <= name) {
    stream.names.resize(name + 1, 0);
  }
  if (stream.names[name] == 0) {
    appendName(stream.out, name);
    stream.names[name] = 1;
  }
  uint64_t wireSymbol = symbol == UndefinedSymbol ? wire::NoSymbol : symbol;
  if (_store != nullptr && symbol != UndefinedSymbol) {
    if (symbol >= _store->capacity()) {
      wireSymbol = wire::NoSymbol;
    } else {
      std::vector<uint8_t> &state = stream.symbols.state;
      if (state.size() <= symbol) {
        state.resize(symbol + 1, NotSent);
      }
      if (state[symbol] != Sent) [[unlikely]] {
        sendSymbol(stream, 0, symbol);
      }
    }
  }
  if (name < _nameRefs.size() && !_nameRefs[name].places.empty()) { // with symbols only
    encodeRefs(stream, name, record);
  }
  wire::appendMessage(stream.out, sequence, name, wireSymbol, record, size, flags);
}

void NetPublisherNode::sendSymbol(Stream &stream, uint32_t table, SymbolId symbol, bool again) {
  if (stream.refTables.size() < _refTables.size()) {
    stream.refTables.resize(_refTables.size());
  }
  // A symbol was added to its table before the message that names it went into the ring: its slot is complete. One
  // sent partly filled goes again once more of it is filled: a fill before the message went into the ring is seen
  // here. What is filled is read once: the fields up to there don't change anymore, the rest may be written meanwhile.
  if (_tableRefs[table].places.empty()) {
    // Without SymbolRef fields: nothing goes before it
    const SymbolStore &store = tableOf(table);
    TableSent &sent = sentOf(stream, table);
    if (sent.state.size() <= symbol) {
      sent.state.resize(symbol + 1, NotSent);
    }
    const uint8_t state = sent.state[symbol];
    if (state == NotSent) {
      if (symbol < store.size()) { // else a SymbolRef to a symbol that the table doesn't have
        encodeSymbol(stream, table, symbol, store.filled(symbol), true);
      }
    } else if (const uint32_t filled = store.filled(symbol);
               again || (state == SentPartly && filled > sent.partly[symbol])) {
      encodeSymbol(stream, table, symbol, filled, false);
    }
    return;
  }
  const auto push = [&](uint32_t t, SymbolId id, bool force) {
    const SymbolStore &store = tableOf(t);
    TableSent &sent = sentOf(stream, t);
    if (sent.state.size() <= id) {
      sent.state.resize(id + 1, NotSent);
    }
    uint8_t &state = sent.state[id];
    if (state == Sending) {
      return; // pending already, or a SymbolRef back to a symbol whose frame waits for this one
    }
    if (state == NotSent) {
      if (id >= store.size()) {
        return; // a SymbolRef to a symbol that the table doesn't have: the subscriber has none for it
      }
      _pending.push_back({t, id, store.filled(id), true, false});
    } else {
      const uint32_t filled = store.filled(id);
      if (!force && (state == Sent || filled <= sent.partly[id])) {
        return;
      }
      _pending.push_back({t, id, filled, false, false});
    }
    state = Sending;
  };
  // Depth first, without recursion: a chain of SymbolRefs may be long
  _pending.clear();
  push(table, symbol, again);
  while (!_pending.empty()) {
    Pending &top = _pending.back();
    if (!top.walked) {
      top.walked = true;
      const Pending item = top; // push() may move it
      const Refs &refs = _tableRefs[item.table];
      if (!refs.places.empty()) {
        const SymbolStore &store = tableOf(item.table);
        detail::forEachSymbolRef(store.info(), refs.places, store.slot(item.symbol), item.filled,
                                 [&](size_t place, const uint64_t &value) {
                                   const uint32_t t = refs.tables[place];
                                   if (value != 0 && value - 1 < tableOf(t).capacity()) {
                                     push(t, value - 1, false);
                                   }
                                 });
        continue;
      }
    }
    const Pending item = _pending.back();
    _pending.pop_back();
    encodeSymbol(stream, item.table, item.symbol, item.filled, item.added);
  }
}

void NetPublisherNode::encodeRefs(Stream &stream, uint32_t name, const void *record) {
  const NameRefs &refs = _nameRefs[name];
  if (stream.refTables.size() < _refTables.size()) {
    stream.refTables.resize(_refTables.size());
  }
  const MsgInfo &info = carried()[name].dispatcher->info();
  detail::forEachSymbolRef(info, refs.places, record, info.size, [&](size_t place, const uint64_t &value) {
    if (value == 0) {
      return; // none
    }
    const uint32_t table = refs.tables[place];
    const SymbolId symbol = value - 1;
    if (symbol >= tableOf(table).capacity()) {
      return; // the subscriber drops the message
    }
    std::vector<uint8_t> &state = sentOf(stream, table).state;
    if (state.size() <= symbol || state[symbol] != Sent) {
      sendSymbol(stream, table, symbol);
    }
  });
}

bool NetPublisherNode::keyOf(uint32_t name, SymbolId symbol, Key &key) {
  if (symbol == UndefinedSymbol) {
    key = {name, 0};
    return true;
  }
  if (symbol >= MaxLatestSlots - 1) {
    return false;
  }
  key = {name, uint32_t(symbol + 1)};
  return true;
}

void NetPublisherNode::storeLatest(uint32_t name, SymbolId symbol, const void *record, uint32_t size) {
  Key key;
  if (!keyOf(name, symbol, key)) {
    return;
  }
  if (_latest.size() <= name) {
    _latest.resize(name + 1);
  }
  std::vector<Latest> &slots = _latest[name];
  if (slots.size() <= key.slot) {
    slots.resize(std::max<size_t>(key.slot + 1, slots.size() * 2));
  }
  Latest &latest = slots[key.slot];
  if (latest.record.size() * 8 < size) {
    latest.record.resize((size + 7) / 8); // once per key, or when it grows
  }
  std::memcpy(latest.record.data(), record, size);
  latest.size = size;
  latest.sequence = _sequence;
}

void NetPublisherNode::encodeOneLatest(Stream &stream, Key key) {
  if (key.name >= _latest.size() || key.slot >= _latest[key.name].size()) {
    return;
  }
  const Latest &latest = _latest[key.name][key.slot];
  if (latest.sequence != 0) {
    encode(stream, key.name, key.slot == 0 ? UndefinedSymbol : SymbolId(key.slot - 1), latest.record.data(),
           latest.size, latest.sequence, wire::Conflated);
  }
}

void NetPublisherNode::encodeLatest(Stream &stream, std::span<const Key> keys) {
  for (const Key key : keys) {
    encodeOneLatest(stream, key);
  }
  wire::appendHeartbeat(stream.out, _sequence, wire::Conflated);
}

bool NetPublisherNode::encodeLatestPart(Stream &stream, LatestCursor &cursor) {
  const size_t start = stream.out.size();
  const size_t limit = start + LatestPartBytes;
  for (; cursor.name < _latest.size(); ++cursor.name, cursor.slot = 0) {
    const std::vector<Latest> &slots = _latest[cursor.name];
    for (; cursor.slot < slots.size(); ++cursor.slot) {
      if (stream.out.size() >= limit) {
        cursor.bytes += stream.out.size() - start;
        return false;
      }
      encodeOneLatest(stream, {cursor.name, cursor.slot});
    }
  }
  wire::appendHeartbeat(stream.out, cursor.upTo, wire::Conflated);
  cursor.bytes += stream.out.size() - start;
  return true;
}

void NetPublisherNode::encodeAllLatest(Stream &stream) {
  LatestCursor cursor = startLatest();
  while (!encodeLatestPart(stream, cursor)) {
  }
}

bool NetPublisherNode::announceSlice(Stream &stream, uint16_t recoveryPort, size_t limit) {
  if (stream.announcing == NotAnnouncing) {
    return true;
  }
  // The Hello and the Names in each slice: a subscriber that starts during an announcement has its symbols at its end
  const size_t start = stream.out.size();
  appendHello(stream.out, recoveryPort);
  for (uint32_t name = 0; name < stream.names.size(); ++name) {
    if (stream.names[name] != 0) {
      appendName(stream.out, name);
    }
  }
  // symbolList may grow meanwhile: encode() appends the new symbols, with their frame
  size_t &next = stream.announcing;
  do {
    if (next >= stream.symbolList.size()) {
      next = NotAnnouncing;
      return true;
    }
    const SentSymbol sent = stream.symbolList[next++];
    if (!_tableRefs[sent.table].places.empty()) {
      sendSymbol(stream, sent.table, sent.symbol, true);
    } else if (sent.table == 0) {
      encodeSymbol<true>(stream, 0, sent.symbol, _store->filled(sent.symbol), false);
    } else {
      encodeSymbol(stream, sent.table, sent.symbol, tableOf(sent.table).filled(sent.symbol), false);
    }
  } while (stream.out.size() - start < limit);
  if (next >= stream.symbolList.size()) {
    next = NotAnnouncing;
    return true;
  }
  return false;
}

void NetPublisherNode::announce(Stream &stream, uint16_t recoveryPort) {
  startAnnounce(stream);
  announceSlice(stream, recoveryPort, SIZE_MAX);
}

template <bool Main>
void NetPublisherNode::encodeSymbol(Stream &stream, uint32_t table, uint64_t symbol, uint32_t filled, bool added) {
  const SymbolStore &store = Main ? *_store : tableOf(table);
  const RecordInfo &info = store.info();
  const void *slot = store.slot(symbol);
  uint32_t counts[MaxDims];
  for (uint32_t k = 0; k < info.dims; ++k) {
    counts[k] = dimsOf(info, slot)[k].count;
  }
  const uint64_t bytes = requiredSize(info, counts);
  _symbolBuffer.resize((bytes + 7) / 8); // aligned to 8, as convertRecord needs
  // Only what is filled: a fill may write the rest meanwhile
  convertRecord(filled, info, slot, _symbolBuffer.data());
  // A table that only SymbolRef fields name: older subscribers skip its frames
  wire::appendSymbol(stream.out, symbol, info, _symbolBuffer.data(), uint32_t(bytes), filled,
                     Main || table == 0 ? 0 : wire::refFramesType(info.id));
  if (added) {
    stream.symbolList.push_back({table, symbol});
  }
  TableSent &sent = Main ? stream.symbols : sentOf(stream, table);
  if (filled >= info.size) {
    sent.state[symbol] = Sent;
    sent.partly.erase(symbol);
  } else {
    sent.state[symbol] = SentPartly;
    sent.partly[symbol] = filled;
  }
}

// TcpPublisherNode

struct TcpPublisherNode::Client {
  netio::Socket socket;
  std::unique_ptr<netio::Tls> tls; // null without TLS; nothing is sent before its handshake
  std::chrono::steady_clock::time_point accepted;
  std::string peer;
  Stream stream;
  bool writing = false;    // watched for writable
  bool conflating = false; // too far behind: gets the latest values of the keys that changed when it catches up
  std::string received;    // the start of a frame from the subscriber
  std::optional<LatestCursor> snapshot; // the latest values it asked for, the parts not sent yet
  std::vector<Key> changed;
  std::vector<std::vector<uint8_t>> marked; // by name, then slot: in changed
};

TcpPublisherNode::TcpPublisherNode(Engine &engine, const NodeConfig &config)
    : NetPublisherNode(engine, config, "tcp publisher", TcpKeys) {
  _address = params().at("listen").asString();
  netio::resolveParam(params(), "listen");
  _maxClientBuffer = params().has("maxClientBuffer") ? params()["maxClientBuffer"].asUnsigned(UINT64_MAX) : 64u << 20;
  _conflate = params().has("conflate") && params()["conflate"].asBool();
  _conflateAfter = params().has("conflateAfter") ? params()["conflateAfter"].asUnsigned(UINT64_MAX) : 1u << 20;
  if (_conflate || (params().has("snapshot") && params()["snapshot"].asBool())) {
    keepLatest();
  }
  if (params().has("tls")) {
    _tls = netio::readServerTls(params()["tls"]);
    _clientCertificates = params()["tls"].has("clientCa");
  }
  _handshakeTimeout = readInterval(params(), "handshakeTimeout", std::chrono::seconds(5));
  _sendBuffer = readBufferSize(params(), "sendBuffer");
}

TcpPublisherNode::~TcpPublisherNode() = default;

std::string TcpPublisherNode::describe() const {
  if (!_tls) {
    return NetPublisherNode::describe();
  }
  return NetPublisherNode::describe() + (_clientCertificates ? "; TLS, subscribers with a certificate" : "; TLS");
}

void TcpPublisherNode::openSockets() {
  try {
    _listener = std::make_unique<netio::Socket>(netio::tcpListen(netio::resolve(_address), {_sendBuffer, 0}));
  } catch (const std::invalid_argument &e) {
    throw ConfigError(params()["listen"].location(), e.what());
  }
  _port.store(netio::portOf(_listener->localAddress()), std::memory_order_relaxed);
  io().onReadable(_listener->fd(), [this] { accept(); });
}

void TcpPublisherNode::onMessage(uint32_t name, SymbolId symbol, const void *record, uint32_t size) {
  for (const std::unique_ptr<Client> &client : _clients) {
    if (client->conflating) {
      conflate(*client, name, symbol, record, size);
    } else {
      encode(client->stream, name, symbol, record, size, lastSequence());
    }
  }
}

void TcpPublisherNode::conflate(Client &client, uint32_t name, SymbolId symbol, const void *record, uint32_t size) {
  Key key;
  if (!keyOf(name, symbol, key)) {
    encode(client.stream, name, symbol, record, size, lastSequence()); // not kept: sent as usual
    return;
  }
  if (client.marked.size() <= name) {
    client.marked.resize(name + 1);
  }
  std::vector<uint8_t> &marked = client.marked[name];
  if (marked.size() <= key.slot) {
    marked.resize(std::max<size_t>(key.slot + 1, marked.size() * 2), 0);
  }
  if (marked[key.slot] == 0) {
    marked[key.slot] = 1;
    client.changed.push_back(key);
  }
}

bool TcpPublisherNode::flush() {
  bool sent = false;
  for (size_t i = _clients.size(); i-- > 0;) {
    Client &client = *_clients[i];
    Stream &stream = client.stream;
    size_t pending = stream.out.size() - stream.sentBytes;
    bool ready = true; // the frames wait for the handshake, the limits on them don't
    if (client.tls && !client.tls->established()) {
      const int done = client.tls->handshake();
      if (done < 0) {
        refuse(i);
        continue;
      }
      ready = done == 1;
      if (ready) {
        NN_LOG_INFO(logger(), "subscriber {}: {}", client.peer, client.tls->describe());
      }
    }
    if (ready && client.snapshot && pending < LatestPartBytes && !client.conflating) {
      // The next part once it took the last: no stall of the other subscribers, no snapshot in memory at once
      if (encodeLatestPart(stream, *client.snapshot)) {
        NN_LOG_INFO(logger(), "subscriber {}: {} bytes of latest values sent, up to message {}", client.peer,
                    client.snapshot->bytes, client.snapshot->upTo);
        client.snapshot.reset();
        _snapshots.fetch_add(1, std::memory_order_release);
      }
      sent = true; // step() runs again
      pending = stream.out.size() - stream.sentBytes;
    }
    if (ready && pending != 0) {
      const char *data = stream.out.data() + stream.sentBytes;
      const ssize_t count =
          client.tls ? client.tls->send(data, pending) : netio::sendSome(client.socket, data, pending);
      if (count < 0) {
        drop(i, client.tls ? client.tls->error() : netio::errorText(errno));
        continue;
      }
      sent = sent || count > 0;
      stream.sentBytes += size_t(count);
      if (stream.sentBytes == stream.out.size()) {
        stream.out.clear();
        stream.sentBytes = 0;
      } else if (stream.sentBytes > (1u << 20)) {
        stream.out.erase(0, stream.sentBytes);
        stream.sentBytes = 0;
      }
      pending = stream.out.size() - stream.sentBytes;
    }
    if (client.conflating) {
      if (pending <= _conflateAfter / 4) {
        // Caught up: the latest value of each key that changed, then every message again
        NN_LOG_INFO(logger(), "subscriber {} caught up: {} latest values, then from message {}", client.peer,
                    client.changed.size(), lastSequence() + 1);
        encodeLatest(stream, client.changed);
        for (const Key key : client.changed) {
          client.marked[key.name][key.slot] = 0;
        }
        client.changed.clear();
        client.conflating = false;
        sent = true; // step() runs again: it sends them
        pending = stream.out.size() - stream.sentBytes;
      }
    } else if (_conflate && pending > _conflateAfter) {
      client.conflating = true;
      _conflations.fetch_add(1, std::memory_order_release);
      NN_LOG_INFO(logger(), "subscriber {} is {} bytes behind: it gets the latest values when it catches up",
                  client.peer, pending);
    }
    if (pending > _maxClientBuffer) {
      drop(i, "too slow, " + std::to_string(pending) + " bytes waiting");
      _slowClients.fetch_add(1, std::memory_order_release); // after clients() changed
      continue;
    }
    // Wake up when the subscriber can take more. TLS: when OpenSSL waits for it, not for a read of the handshake
    watchWrites(client, client.tls ? client.tls->wantsWrite() : pending != 0);
  }
  return sent;
}

void TcpPublisherNode::watchWrites(Client &client, bool writing) {
  if (writing != client.writing) {
    io().watch(client.socket.fd(), false, writing);
    client.writing = writing;
  }
}

void TcpPublisherNode::refuse(size_t index) {
  _refusedClients.fetch_add(1, std::memory_order_release);
  drop(index, "TLS handshake failed: " + _clients[index]->tls->error());
}

void TcpPublisherNode::accept() {
  for (;;) {
    netio::Socket socket = netio::tcpAccept(*_listener);
    if (!socket) {
      return;
    }
    const sockaddr_storage peer = socket.peerAddress();
    auto client = std::make_unique<Client>();
    if (_tls) {
      try {
        client->tls = netio::Tls::server(_tls, socket.fd());
      } catch (const std::exception &e) {
        NN_LOG_WARNING(logger(), "subscriber {} refused: {}", netio::describe(peer), e.what());
        continue;
      }
    }
    client->socket = std::move(socket);
    client->peer = netio::describe(peer);
    client->accepted = std::chrono::steady_clock::now();
    appendHello(client->stream.out);
    NN_LOG_INFO(logger(), "subscriber {} connected, from message {}", client->peer, lastSequence() + 1);
    // Subscribers send a Snapshot frame, or nothing; readable may also mean closed
    io().onReadable(client->socket.fd(), [this, fd = client->socket.fd()] { onReadable(fd); });
    _clients.push_back(std::move(client));
    _clientCount.store(_clients.size(), std::memory_order_relaxed);
  }
}

void TcpPublisherNode::drop(size_t index, const std::string &why) {
  Client &client = *_clients[index];
  NN_LOG_WARNING(logger(), "subscriber {} disconnected: {}", client.peer, why);
  if (client.tls) {
    client.tls->shutdown();
  }
  io().unwatch(client.socket.fd());
  _clients.erase(_clients.begin() + ptrdiff_t(index));
  _clientCount.store(_clients.size(), std::memory_order_relaxed);
}

void TcpPublisherNode::onReadable(int fd) {
  for (size_t i = 0; i < _clients.size(); ++i) {
    if (_clients[i]->socket.fd() != fd) {
      continue;
    }
    Client &client = *_clients[i];
    if (client.tls && !client.tls->established()) {
      // The subscriber's part of the handshake: flush() goes on with it, and then sends. OpenSSL reads one record at a
      // time (no read-ahead): a request after the handshake stays in the socket, which stays readable.
      if (client.tls->handshake() < 0) {
        refuse(i);
      }
      return;
    }
    if (receiveFrom(i) && client.snapshot) {
      flush(); // its first part
    }
    return;
  }
}

bool TcpPublisherNode::receiveFrom(size_t index) {
  Client &client = *_clients[index];
  for (;;) {
    char data[256];
    const ssize_t count =
        client.tls ? client.tls->receive(data, sizeof(data)) : netio::receiveSome(client.socket, data, sizeof(data));
    if (count == 0) {
      drop(index, "closed by the subscriber");
      return false;
    }
    if (count < 0) {
      if (client.tls && !client.tls->error().empty()) {
        drop(index, client.tls->error());
        return false;
      }
      if (!client.tls && errno != EAGAIN && errno != EWOULDBLOCK) {
        drop(index, netio::errorText(errno));
        return false;
      }
      return true; // nothing more now
    }
    client.received.append(data, size_t(count));
    size_t offset = 0;
    for (;;) {
      wire::Frame frame;
      std::string error;
      const wire::ReadResult result = wire::readFrame(
          {reinterpret_cast<const std::byte *>(client.received.data()), client.received.size()}, offset, frame, error);
      if (result == wire::ReadResult::Incomplete) {
        break;
      }
      if (result == wire::ReadResult::Invalid || frame.header.kind != wire::Kind::Snapshot) {
        drop(index, "wrong data from the subscriber: " +
                        (error.empty() ? "a frame of kind " + std::to_string(uint16_t(frame.header.kind)) : error));
        return false;
      }
      sendSnapshot(client);
    }
    client.received.erase(0, offset);
  }
}

void TcpPublisherNode::sendSnapshot(Client &client) {
  if (!keepsLatest()) {
    NN_LOG_WARNING(logger(), "subscriber {} asks for the latest values: none kept (snapshot: true or conflate: true)",
                   client.peer);
    return;
  }
  if (!client.snapshot) { // a second request while one is sent: the same
    client.snapshot = startLatest();
  }
}

void TcpPublisherNode::tick() {
  if (_tls) {
    // A subscriber that doesn't end its handshake in time: not one, or stuck
    const auto now = std::chrono::steady_clock::now();
    for (size_t i = _clients.size(); i-- > 0;) {
      Client &client = *_clients[i];
      if (!client.tls->established() && now - client.accepted > _handshakeTimeout) {
        _refusedClients.fetch_add(1, std::memory_order_release);
        drop(i, "no TLS handshake in " + util::formatDuration(_handshakeTimeout));
      }
    }
  }
  if (std::chrono::steady_clock::now() - _lastSend >= _heartbeat) {
    for (const std::unique_ptr<Client> &client : _clients) {
      // Not to one that conflates: it would count the messages it skips as lost. It is behind by conflateAfter bytes,
      // which keep its connection busy; the catch-up ends with a Conflated heartbeat.
      if (!client->conflating) {
        wire::appendHeartbeat(client->stream.out, lastSequence());
      }
    }
    flush();
    _lastSend = std::chrono::steady_clock::now();
  }
}

void TcpPublisherNode::closeSockets() {
  for (const std::unique_ptr<Client> &client : _clients) {
    if (client->tls) {
      client->tls->shutdown();
    }
    io().unwatch(client->socket.fd());
  }
  _clients.clear();
  _clientCount.store(0, std::memory_order_relaxed);
  if (_listener != nullptr) {
    io().unwatch(_listener->fd());
    _listener.reset();
  }
}

// UdpPublisherNode

struct UdpPublisherNode::Recovery {
  netio::Socket socket;
  std::string peer;
  Stream stream;
  LatestCursor cursor;
  bool encoded = false; // all its parts are in stream
  bool writing = false;
};

/// A subscriber connected with QUIC: its stream of frames (sent in datagrams), its recoveries
struct UdpPublisherNode::QuicClient final : netio::Quic::Events {
  explicit QuicClient(UdpPublisherNode &node) : node(node) {}
  UdpPublisherNode &node;
  std::unique_ptr<netio::Quic> quic;
  std::string peer;
  Stream stream;
  bool ready = false; // the handshake ended: it gets the messages
  // A frame larger than a datagram goes in Parts: the id of the last one, and the bytes of the frame at sentBytes
  // already sent in Parts
  uint64_t partId = 0;
  uint32_t partSent = 0;
  struct Recovery { // the latest values asked for on a stream, sent in parts
    int64_t id;
    Stream frames;
    LatestCursor cursor;
  };
  std::vector<Recovery> recoveries;

  void onHandshake(netio::Quic &) override {
    ready = true;
    node.appendHello(stream.out, node.recoveryPort());
    node._clientCount.fetch_add(1, std::memory_order_relaxed);
    NN_LOG_INFO(node.logger(), "subscriber {}: {}", peer, quic->describe());
  }
  void onDatagram(netio::Quic &, std::span<const std::byte>) override {} // a subscriber sends none
  void onStreamData(netio::Quic &, int64_t id, std::span<const std::byte>, bool fin) override {
    if (!fin) {
      return; // the request of a recovery ends with its stream
    }
    if (!node._quicRecovery) {
      quic->writeStream(id, {}, true); // nothing to send: the subscriber sees the stream end without the snapshot
      return;
    }
    // The snapshot: the latest value of every name and symbol, with the names and symbols they need, in parts that
    // flushQuic() writes as the stream takes them
    Recovery recovery{id, {}, node.startLatest()};
    node.appendHello(recovery.frames.out, node.recoveryPort());
    recoveries.push_back(std::move(recovery));
  }
  /// Writes the next part of each recovery whose stream sent the last: true if it wrote
  bool writeRecoveries() {
    bool wrote = false;
    for (size_t i = recoveries.size(); i-- > 0;) {
      Recovery &recovery = recoveries[i];
      if (quic->unsent(recovery.id) >= LatestPartBytes) {
        continue;
      }
      const bool done = node.encodeLatestPart(recovery.frames, recovery.cursor);
      quic->writeStream(recovery.id, std::move(recovery.frames.out), done);
      recovery.frames.out.clear();
      wrote = true;
      if (done) {
        NN_LOG_INFO(node.logger(), "subscriber {} recovered: {} bytes of latest values, up to message {}", peer,
                    recovery.cursor.bytes, recovery.cursor.upTo);
        node._recoveries.fetch_add(1, std::memory_order_relaxed);
        recoveries.erase(recoveries.begin() + ptrdiff_t(i));
      }
    }
    return wrote;
  }
};

UdpPublisherNode::UdpPublisherNode(Engine &engine, const NodeConfig &config)
    : NetPublisherNode(engine, config, "udp publisher", UdpKeys) {
  const ConfigValue &p = params();
  _address = p.at("address").asString();
  netio::resolveParam(p, "address");
  _interface = p.has("interface") ? p["interface"].asString() : std::string();
  _ttl = p.has("ttl") ? int(p["ttl"].asUnsigned(255)) : 1;
  _maxDatagram = p.has("maxDatagram") ? uint32_t(p["maxDatagram"].asUnsigned(65507)) : 1400;
  if (_maxDatagram < 64) {
    throw ConfigError(p["maxDatagram"].location(), "maxDatagram of " + std::to_string(_maxDatagram) +
                                                       " bytes: at least 64, for the Parts of the larger frames");
  }
  _sendBuffer = readBufferSize(p, "sendBuffer");
  _announce = readInterval(p, "announce", std::chrono::seconds(1));
  if (p.has("quic")) {
    if (!netio::Quic::available()) {
      throw ConfigError(p["quic"].location(), "quic needs a build with -DNNATIVE_HTTP3=ON");
    }
    if (netio::isMulticast(netio::resolve(_address))) {
      throw ConfigError(p["address"].location(), "quic: address is where the publisher listens, not a multicast group");
    }
    _quic = netio::readServerTls(p["quic"], "quic");
    _clientCertificates = p["quic"].has("clientCa");
    if (p.has("recovery")) {
      _quicRecovery = p["recovery"].asBool(); // on a stream of the connection: no address
    }
    for (const char *key : {"interface", "ttl"}) {
      if (p.has(key)) {
        throw ConfigError(p[key].location(), std::string(key) + " is for multicast, not quic");
      }
    }
    if (p.has("maxDatagram")) {
      throw ConfigError(p["maxDatagram"].location(),
                        "maxDatagram is not for quic: the connection sets the size of its datagrams (about 1.3 KB)");
    }
    if (_quicRecovery) {
      keepLatest();
    }
  } else if (p.has("recovery")) {
    _recoveryAddress = p["recovery"].asString();
    netio::resolveParam(p, "recovery");
    keepLatest();
  }
}

std::string UdpPublisherNode::describe() const {
  if (!_quic) {
    return NetPublisherNode::describe();
  }
  return NetPublisherNode::describe() + (_clientCertificates ? "; QUIC, subscribers with a certificate" : "; QUIC");
}

UdpPublisherNode::~UdpPublisherNode() = default;

void UdpPublisherNode::openSockets() {
  if (_quic) {
    try {
      _socket = std::make_unique<netio::Socket>(netio::udpReceiver(netio::resolve(_address), "", 0));
    } catch (const std::invalid_argument &e) {
      throw ConfigError(params()["address"].location(), e.what());
    }
    netio::setBuffers(*_socket, {_sendBuffer, 0});
    const uint16_t port = netio::portOf(_socket->localAddress());
    _port.store(port, std::memory_order_relaxed);
    _recoveryPort.store(_quicRecovery ? port : 0, std::memory_order_relaxed);
    _receiver = std::make_unique<netio::DatagramReceiver>();
    _quicTimer = std::make_unique<netio::QuicTimer>(io(), [this] { expireQuic(); });
    io().watch(_socket->fd(), true, false); // the pollers run when packets come
    return;
  }
  try {
    _socket =
        std::make_unique<netio::Socket>(netio::udpSender(netio::resolve(_address), _interface, _ttl, _sendBuffer));
    _sender = std::make_unique<netio::DatagramSender>();
  } catch (const std::invalid_argument &e) {
    throw ConfigError(params()["address"].location(), e.what());
  }
  if (!_recoveryAddress.empty()) {
    try {
      _recoveryListener = std::make_unique<netio::Socket>(netio::tcpListen(netio::resolve(_recoveryAddress)));
    } catch (const std::invalid_argument &e) {
      throw ConfigError(params()["recovery"].location(), e.what());
    }
    _recoveryPort.store(netio::portOf(_recoveryListener->localAddress()), std::memory_order_relaxed);
    io().onReadable(_recoveryListener->fd(), [this] { acceptRecovery(); });
  }
  appendHello(_stream.out, recoveryPort());
}

void UdpPublisherNode::acceptRecovery() {
  for (;;) {
    netio::Socket socket = netio::tcpAccept(*_recoveryListener);
    if (!socket) {
      return;
    }
    auto recovery = std::make_unique<Recovery>();
    const sockaddr_storage peer = socket.peerAddress();
    recovery->socket = std::move(socket);
    recovery->peer = netio::describe(peer);
    // The snapshot: the latest value of every name and symbol, with the names and symbols they need, in parts
    appendHello(recovery->stream.out, recoveryPort());
    recovery->cursor = startLatest();
    _recoveryClients.push_back(std::move(recovery));
  }
}

bool UdpPublisherNode::flushRecoveries() {
  bool sent = false;
  for (size_t i = _recoveryClients.size(); i-- > 0;) {
    Recovery &recovery = *_recoveryClients[i];
    Stream &stream = recovery.stream;
    if (!recovery.encoded && stream.out.size() - stream.sentBytes < LatestPartBytes) {
      recovery.encoded = encodeLatestPart(stream, recovery.cursor);
      sent = true; // step() runs again
    }
    const ssize_t count =
        netio::sendSome(recovery.socket, stream.out.data() + stream.sentBytes, stream.out.size() - stream.sentBytes);
    if (count < 0) {
      closeRecovery(i, netio::errorText(errno).c_str());
      continue;
    }
    sent = sent || count > 0;
    stream.sentBytes += size_t(count);
    if (stream.sentBytes == stream.out.size()) {
      if (!recovery.encoded) {
        continue; // the next part, at the next step
      }
      NN_LOG_INFO(logger(), "subscriber {} recovered: {} bytes of latest values, up to message {}", recovery.peer,
                  recovery.cursor.bytes, recovery.cursor.upTo);
      _recoveries.fetch_add(1, std::memory_order_relaxed);
      closeRecovery(i, nullptr); // all sent: the subscriber reads up to the end
      continue;
    } else if (stream.sentBytes > LatestPartBytes) {
      stream.out.erase(0, stream.sentBytes);
      stream.sentBytes = 0;
    }
    if (!recovery.writing) {
      io().watch(recovery.socket.fd(), false, true);
      recovery.writing = true;
    }
  }
  return sent;
}

void UdpPublisherNode::closeRecovery(size_t index, const char *why) {
  Recovery &recovery = *_recoveryClients[index];
  if (why != nullptr) {
    NN_LOG_WARNING(logger(), "recovery of subscriber {} failed: {}", recovery.peer, why);
  }
  io().unwatch(recovery.socket.fd());
  _recoveryClients.erase(_recoveryClients.begin() + ptrdiff_t(index));
}

void UdpPublisherNode::onMessage(uint32_t name, SymbolId symbol, const void *record, uint32_t size) {
  if (!_quic) {
    encode(_stream, name, symbol, record, size, lastSequence());
    return;
  }
  for (const std::unique_ptr<QuicClient> &client : _quicClients) {
    if (client->ready) {
      encode(client->stream, name, symbol, record, size, lastSequence());
    }
  }
}

void UdpPublisherNode::reportSendError(int error) {
  if (error != 0 && error != _sendError.load(std::memory_order_relaxed)) {
    // Not a full buffer: say why once, the next datagrams likely fail the same way
    NN_LOG_WARNING(logger(), "{} {}: datagrams not sent: {}{}", kind(), name(), netio::errorText(error),
                   error == EMSGSIZE ? (_quic ? " (a message larger than a QUIC datagram: use TCP for it)"
                                              : " (lower maxDatagram, or raise sendBuffer: on macOS it limits "
                                                "datagrams to 9216 bytes by default)")
                                     : "");
  }
  if (error != 0) {
    _sendError.store(error, std::memory_order_relaxed);
  }
}

bool UdpPublisherNode::flush() {
  if (_quic) {
    return flushQuic();
  }
  const bool recovered = !_recoveryClients.empty() && flushRecoveries();
  std::string &out = _stream.out;
  if (out.empty()) {
    return recovered;
  }
  // Whole frames in each datagram, up to maxDatagram bytes; a larger frame goes in Parts, each in a datagram. The
  // datagrams are added once the Parts are written: _parts may move while it grows.
  _datagrams.clear();
  _parts.clear();
  size_t start = 0;
  while (start < out.size()) {
    size_t end = start;
    while (end < out.size()) {
      wire::Header header;
      std::memcpy(&header, out.data() + end, sizeof(header));
      if (end > start && end + header.size - start > _maxDatagram) {
        break;
      }
      end += header.size;
    }
    if (end - start <= _maxDatagram) {
      _datagrams.push_back({false, start, end - start});
    } else {
      const std::span<const std::byte> whole(reinterpret_cast<const std::byte *>(out.data()) + start, end - start);
      ++_partId;
      for (uint32_t sent = 0; sent < whole.size();) {
        const size_t at = _parts.size();
        sent += wire::appendPart(_parts, _partId, whole, sent, _maxDatagram);
        _datagrams.push_back({true, at, _parts.size() - at});
      }
    }
    start = end;
  }
  for (const Datagram &datagram : _datagrams) {
    _sender->add((datagram.inParts ? _parts.data() : out.data()) + datagram.offset, datagram.size);
  }
  int error = 0;
  const size_t lost = _sender->send(*_socket, error); // UDP doesn't wait: a full buffer loses the datagram
  reportSendError(error);
  if (lost != 0) {
    _lost.fetch_add(lost, std::memory_order_release); // after the error: who sees the loss sees why
    _heartbeatDue = true;
  }
  out.clear();
  return true;
}

bool UdpPublisherNode::receiveQuic() {
  netio::DatagramReceiver &receiver = *_receiver;
  bool worked = false;
  for (int batch = 0; batch < 4; ++batch) {
    const size_t count = receiver.receive(*_socket);
    for (size_t i = 0; i < count; ++i) {
      const auto data = receiver.data(i);
      const std::span<const uint8_t> packet(reinterpret_cast<const uint8_t *>(data.data()), data.size());
      const std::string_view cid = netio::Quic::destinationOf(packet);
      if (cid.empty()) {
        continue;
      }
      size_t index = 0;
      while (index < _quicClients.size() && !_quicClients[index]->quic->owns(cid)) {
        ++index;
      }
      if (index == _quicClients.size()) {
        if (_quicClients.size() >= MaxQuicClients) {
          continue;
        }
        auto client = std::make_unique<QuicClient>(*this);
        client->quic = netio::Quic::accept(_quic, *client, _socket->localAddress(), receiver.from(i), packet);
        if (client->quic == nullptr) {
          continue; // not the first packet of a connection
        }
        client->peer = netio::describe(receiver.from(i));
        _quicClients.push_back(std::move(client));
      }
      if (!_quicClients[index]->quic->receive(packet, receiver.from(i))) {
        dropQuic(index);
      }
    }
    worked = worked || count != 0;
    if (count < receiver.batch()) {
      break;
    }
  }
  return worked;
}

bool UdpPublisherNode::sendQuic(QuicClient &client) {
  Stream &stream = client.stream;
  const std::string &out = stream.out;
  const size_t limit = client.quic->maxDatagram();
  size_t start = stream.sentBytes;
  bool sent = false;
  // Whole frames in each datagram; a frame larger than a datagram goes in Parts, each alone in a datagram
  bool full = false;
  while (start < out.size() && !full) {
    size_t end = start;
    while (end < out.size()) {
      wire::Header header;
      std::memcpy(&header, out.data() + end, sizeof(header));
      if (end > start && end + header.size - start > limit) {
        break;
      }
      end += header.size;
    }
    if (end - start > limit) {
      const std::span<const std::byte> whole(reinterpret_cast<const std::byte *>(out.data()) + start, end - start);
      if (client.partSent == 0) {
        ++client.partId;
      }
      while (client.partSent < whole.size()) {
        _part.clear();
        const uint32_t count = wire::appendPart(_part, client.partId, whole, client.partSent, limit);
        if (client.quic->sendDatagram(*_socket, {reinterpret_cast<const std::byte *>(_part.data()), _part.size()}) <=
            0) {
          full = true; // the rest of the frame goes from partSent
          break;
        }
        sent = true;
        client.partSent += count;
      }
      if (!full) {
        client.partSent = 0;
        start = end;
      }
      continue;
    }
    const int result =
        client.quic->sendDatagram(*_socket, {reinterpret_cast<const std::byte *>(out.data()) + start, end - start});
    if (result <= 0) {
      break; // 0: the congestion window is full, the rest waits; -1: the connection failed
    }
    sent = true;
    start = end;
  }
  stream.sentBytes = start;
  if (stream.sentBytes == stream.out.size()) {
    stream.out.clear();
    stream.sentBytes = 0;
  } else if (stream.out.size() - stream.sentBytes > MaxQuicBacklog) {
    // Too far behind: what waits is lost (the subscriber counts the gap), and its names and symbols go again
    size_t lost = 0;
    for (size_t offset = stream.sentBytes; offset < stream.out.size(); offset += limit) {
      ++lost;
    }
    _lost.fetch_add(lost, std::memory_order_release);
    _heartbeatDue = true;
    stream.out.clear();
    stream.sentBytes = 0;
    client.partSent = 0;   // a frame in parts is lost with the rest
    startAnnounce(stream); // in slices, as the window lets them go
  } else if (stream.sentBytes > MaxQuicBacklog / 4) {
    stream.out.erase(0, stream.sentBytes);
    stream.sentBytes = 0;
  }
  return sent;
}

bool UdpPublisherNode::flushQuic() {
  // First the datagrams that the publishing threads wait for, then the acknowledgements and new connections
  bool sent = false;
  for (const std::unique_ptr<QuicClient> &client : _quicClients) {
    Stream &stream = client->stream;
    // The next slice of an announcement once the connection took the last one: the congestion window paces them
    if (client->ready && stream.announcing != NotAnnouncing &&
        stream.out.size() - stream.sentBytes < AnnounceSliceBytes) {
      announceSlice(stream, recoveryPort());
    }
    if (client->ready && !stream.out.empty()) {
      sent = sendQuic(*client) || sent;
    }
  }
  bool recovering = false; // a part written: the connections flush it
  for (const std::unique_ptr<QuicClient> &client : _quicClients) {
    if (!client->recoveries.empty()) {
      recovering = client->writeRecoveries() || recovering;
    }
  }
  const bool received = receiveQuic();
  const uint64_t now = netio::Quic::now();
  const bool due = _quicTimer->due(now);
  if (!sent && !received && !due && !recovering && _quicClients.empty()) {
    return false;
  }
  uint64_t expiry = UINT64_MAX;
  for (size_t i = _quicClients.size(); i-- > 0;) {
    netio::Quic &quic = *_quicClients[i]->quic;
    // An idle step costs nothing more: a connection writes only when something happened
    bool ok = !quic.closed();
    if (ok && due && quic.expiry() <= now) {
      ok = quic.expire(*_socket);
    } else if (ok && (sent || received || quic.streaming())) {
      ok = quic.flush(*_socket);
    }
    if (!ok) {
      dropQuic(i);
      continue;
    }
    expiry = std::min(expiry, quic.expiry());
  }
  _quicTimer->set(expiry);
  return sent || received || recovering;
}

void UdpPublisherNode::expireQuic() {
  const uint64_t now = netio::Quic::now();
  uint64_t expiry = UINT64_MAX;
  for (size_t i = _quicClients.size(); i-- > 0;) {
    netio::Quic &quic = *_quicClients[i]->quic;
    if (quic.expiry() <= now && !quic.expire(*_socket)) {
      dropQuic(i);
      continue;
    }
    expiry = std::min(expiry, quic.expiry());
  }
  _quicTimer->set(expiry);
}

void UdpPublisherNode::dropQuic(size_t index) {
  QuicClient &client = *_quicClients[index];
  client.quic->close(*_socket);
  if (client.ready) {
    _clientCount.fetch_sub(1, std::memory_order_relaxed);
    NN_LOG_INFO(logger(), "subscriber {} left: {}; {}", client.peer, client.quic->error(), client.quic->stats());
  } else if (client.quic->refused()) {
    NN_LOG_WARNING(logger(), "subscriber {} refused: {}", client.peer, client.quic->error());
    _refusedClients.fetch_add(1, std::memory_order_release);
  }
  _quicClients.erase(_quicClients.begin() + ptrdiff_t(index));
}

void UdpPublisherNode::sendSlice() {
  if (announceSlice(_stream, recoveryPort())) {
    _sliceTimer->stop(); // the last one: started again at the next announcement
  }
  flush(); // not a heartbeat: _lastSequenceSent stays
}

void UdpPublisherNode::tick() {
  const auto now = std::chrono::steady_clock::now();
  if (_quic) {
    const bool announcing = now - _lastAnnounce >= _announce;
    const bool idle = _heartbeatDue || now - _lastSequenceSent >= _heartbeat;
    for (const std::unique_ptr<QuicClient> &client : _quicClients) {
      if (!client->ready) {
        continue;
      }
      if (announcing && client->stream.announcing == NotAnnouncing) {
        startAnnounce(client->stream); // its datagrams of Names and Symbols may have been lost: flushQuic() sends it
      }
      if (idle) {
        wire::appendHeartbeat(client->stream.out, lastSequence()); // also keeps the connection open
      }
    }
    if (announcing) {
      _lastAnnounce = now;
    }
    if (idle) {
      _lastSequenceSent = now;
      _heartbeatDue = false;
    }
    flush();
    return;
  }
  if (now - _lastAnnounce >= _announce && _stream.announcing == NotAnnouncing) {
    // For the subscribers that started later: the first slice now, the others over half the interval
    _lastAnnounce = now;
    startAnnounce(_stream);
    if (!announceSlice(_stream, recoveryPort())) {
      const size_t perSlice = _stream.announcing; // the symbols of the first slice
      const size_t slices = (_stream.symbolList.size() - perSlice + perSlice - 1) / perSlice;
      const auto period = std::max<int64_t>(
          1, std::chrono::duration_cast<std::chrono::milliseconds>(_announce / 2).count() / int64_t(slices));
      if (_sliceTimer == nullptr) {
        _sliceTimer = io().startTimer(std::chrono::milliseconds(period), [this] { sendSlice(); });
      } else {
        _sliceTimer->start(uint64_t(period), uint64_t(period));
      }
    }
  }
  if (_heartbeatDue || now - _lastSequenceSent >= _heartbeat) {
    wire::appendHeartbeat(_stream.out, lastSequence());
    _lastSequenceSent = now;
    _heartbeatDue = false;
  }
  flush();
}

void UdpPublisherNode::closeSockets() {
  if (_quic) {
    for (const std::unique_ptr<QuicClient> &client : _quicClients) {
      client->quic->close(*_socket); // the subscribers know at once, not after their idle timeout
      NN_LOG_INFO(logger(), "subscriber {}: {}", client->peer, client->quic->stats());
    }
    _quicClients.clear();
    _clientCount.store(0, std::memory_order_relaxed);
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
  if (_sliceTimer != nullptr) {
    _sliceTimer->close();
    _sliceTimer.reset();
  }
  while (!_recoveryClients.empty()) {
    closeRecovery(_recoveryClients.size() - 1, nullptr);
  }
  if (_recoveryListener != nullptr) {
    io().unwatch(_recoveryListener->fd());
    _recoveryListener.reset();
  }
  _socket.reset();
  _sender.reset();
}

} // namespace native::engine
