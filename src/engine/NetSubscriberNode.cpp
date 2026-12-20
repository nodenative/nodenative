#include "native/engine/NetNodes.hpp"

#include "NetIo.hpp"

#include <cerrno>
#include <cstring>

namespace native::engine {

namespace {

constexpr auto Tick = std::chrono::milliseconds(100);
/// Datagrams read in one step, before the other work of the thread
constexpr int DatagramsPerStep = 64;
constexpr uint64_t MaxRemoteSymbols = uint64_t(1) << 24; // the publisher's indexes: a vector maps them to ours
constexpr size_t DatagramBuffer = 65536;

const std::initializer_list<std::string_view> TcpKeys = {"connect", "messages",  "symbols", "io",
                                                         "cpu",     "reconnect", "timeout"};
const std::initializer_list<std::string_view> UdpKeys = {"address", "interface", "receiveBuffer", "messages",
                                                         "symbols", "io",        "cpu",           "recover"};
constexpr auto RecoveryTimeout = std::chrono::seconds(5);
constexpr auto RecoveryRetry = std::chrono::seconds(1);

} // namespace

// NetSubscriberNode

NetSubscriberNode::NetSubscriberNode(Engine &engine,
                                     const NodeConfig &config,
                                     const char *kind,
                                     std::initializer_list<std::string_view> keys)
    : NodeBase(engine, config), _kind(kind) {
  const ConfigValue &params = netio::readParams(config, config.type, keys);
  if (config.thread.empty()) {
    throw ConfigError(config.config.location(),
                      "a " + config.type + " publishes from a thread of its own: give the node a thread");
  }
  _store = netio::readSymbols(engine, params);
  if (_store != nullptr) {
    const RecordInfo &info = _store->info();
    const uint32_t none[MaxDims] = {};
    _symbolKey = std::make_unique<RecordBuffer>(info, none);
  }
  _io = std::make_unique<netio::IoThread>(config.thread, netio::readIoMode(params), netio::readCpu(params), Tick,
                                          logger());
}

NetSubscriberNode::~NetSubscriberNode() = default;

void NetSubscriberNode::init() {
  const ConfigValue &messages = params().at("messages");
  if (messages.kind() != ConfigValue::Kind::Map || messages.size() == 0) {
    throw ConfigError(messages.location(), "messages: a map of message names to their types, e.g. Quotes: md.Quote, "
                                           "or Book: {type: md.Book, capacities: [64, 256]}");
  }
  for (const std::string &name : messages.keys()) {
    const ConfigValue &entry = messages[name];
    const ConfigValue &type = entry.kind() == ConfigValue::Kind::Map ? entry.at("type") : entry;
    const MsgInfo *info = engine().registry().message(type.asString());
    if (info == nullptr) {
      throw ConfigError(type.location(), "unknown message type " + type.asString());
    }
    std::vector<uint32_t> capacities;
    if (entry.kind() == ConfigValue::Kind::Map && entry.has("capacities")) {
      const ConfigValue &list = entry["capacities"];
      for (size_t i = 0; i < list.size(); ++i) {
        capacities.push_back(uint32_t(list[i].asUnsigned(UINT32_MAX)));
      }
    }
    if (capacities.size() != info->dims) {
      throw ConfigError(entry.location(), "message " + name + " of type " + type.asString() + " has " +
                                              std::to_string(info->dims) + " arrays: give " +
                                              std::to_string(info->dims) +
                                              " capacities, e.g. {type: " + type.asString() + ", capacities: [64]}");
    }
    LocalName local{name, info, capacities, engine().registerMsg(*this, name, *info, capacities), nullptr};
    local.converted = std::make_unique<RecordBuffer>(*info, local.capacities.data());
    _names.push_back(std::move(local));
  }
}

void NetSubscriberNode::preStartPublish() { openSockets(); }

void NetSubscriberNode::startPublish() {
  _io->start({[this] { return step(); }, [this] { tick(); }, [this] { closeSockets(); }});
}

void NetSubscriberNode::preStopPublish() { _io->stop(); }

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
        NN_LOG_INFO(logger(), "{} {}: publisher {}, session {:016x}", _kind, name(), source.publisher, hello.session);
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
      remote = {-1, view.name.fixedSize, true};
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
        if (source.symbols.size() <= view.symbol.index) {
          source.symbols.resize(view.symbol.index + 1, UndefinedSymbol);
        }
        source.symbols[view.symbol.index] = internSymbol(view);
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
        if (heartbeat.lastSequence >= source.nextSequence) {
          source.nextSequence = heartbeat.lastSequence + 1; // TCP: the messages go on from there
        }
        break;
      }
      if (origin == Origin::Live && source.nextSequence != 0 && heartbeat.lastSequence >= source.nextSequence) {
        _gaps.fetch_add(heartbeat.lastSequence - source.nextSequence + 1, std::memory_order_relaxed);
        source.lostUpTo = heartbeat.lastSequence;
        source.nextSequence = heartbeat.lastSequence + 1;
      }
      break;
    }
    }
  }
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
      if (view.message.symbol >= source.symbols.size() ||
          (symbol = source.symbols[view.message.symbol]) == UndefinedSymbol) {
        drop(); // its Symbol frame didn't come yet, or our table is full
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
  bool asIs = remote.fixedSize >= info.size;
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
    convertRecord(remote.fixedSize, info, view.record, local.converted->data());
    msg = local.converted->data();
  }
  local.publisher.publish(symbol, msg);
  _received.store(_received.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  if (conflated) {
    _conflated.store(_conflated.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  }
}

NetSubscriberNode::Received NetSubscriberNode::receiveFrames(
    netio::Socket &socket, StreamBuffer &buffer, Source &source, std::string &error, Origin origin) {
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
  const ssize_t count = netio::receiveSome(socket, bytes + buffer.filled, buffer.size - buffer.filled);
  if (count == 0) {
    error = "closed by the publisher";
    return Received::Closed;
  }
  if (count < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return Received::Nothing;
    }
    error = std::strerror(errno);
    return Received::Error;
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

SymbolId NetSubscriberNode::internSymbol(const wire::SymbolView &view) {
  const RecordInfo &info = _store->info();
  if (view.symbol.type != info.id ||
      !validRecord(info.dims, info.dimsOffset, view.symbol.fixedSize, view.record, view.symbol.size)) {
    return UndefinedSymbol;
  }
  // The fields in the version of our table, then the same symbol in it (found, or added)
  auto *key = static_cast<std::byte *>(_symbolKey->data());
  std::memset(key, 0, info.size);
  std::memcpy(key, view.record, std::min(view.symbol.fixedSize, info.size));
  const uint64_t known = _store->size();
  const SymbolId id = _store->intern(key, info.size, info.symbolHash(key), info.symbolEqual);
  if (id == UndefinedSymbol || id < known || info.dims == 0) {
    return id; // the arrays of a symbol we had are ours: other threads may read them
  }
  // The arrays of a new symbol, up to the capacities of our table
  auto *slot = static_cast<std::byte *>(_store->slot(id));
  for (uint32_t k = 0; k < info.dims; ++k) {
    Dim &to = dimsOf(info, slot)[k];
    const Dim &from = dimsOf(info, view.record)[k];
    const uint32_t count = std::min(from.count, to.capacity);
    const uint32_t copied = std::min(from.elemSize, to.elemSize);
    for (uint32_t i = 0; i < count; ++i) {
      std::byte *elem = slot + to.offset + uint64_t(i) * to.elemSize;
      std::memset(elem, 0, to.elemSize);
      std::memcpy(elem, view.record + from.offset + uint64_t(i) * from.elemSize, copied);
    }
    to.count = count;
  }
  return id;
}

// TcpSubscriberNode

TcpSubscriberNode::TcpSubscriberNode(Engine &engine, const NodeConfig &config)
    : NetSubscriberNode(engine, config, "tcp subscriber", TcpKeys) {
  _address = params().at("connect").asString();
  netio::resolveParam(params(), "connect");
  _reconnect = netio::readInterval(params(), "reconnect", std::chrono::seconds(1));
  _timeout = netio::readInterval(params(), "timeout", std::chrono::seconds(5));
  _buffer.size = 1u << 20;
  _buffer.data = std::make_unique<uint64_t[]>(_buffer.size / 8);
}

TcpSubscriberNode::~TcpSubscriberNode() { io().stop(); }

void TcpSubscriberNode::disconnect(const std::string &why) {
  if (_socket) {
    NN_LOG_WARNING(logger(), "{} {}: disconnected from {}: {}", kind(), name(), _address, why);
    io().unwatch(_socket->fd());
    _socket.reset();
  }
  _connecting = false;
  _connected.store(false, std::memory_order_relaxed);
  _buffer.filled = 0;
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
      disconnect(std::strerror(result));
      return true;
    }
    _connecting = false;
    _connected.store(true, std::memory_order_relaxed);
    _connections.fetch_add(1, std::memory_order_relaxed);
    _lastReceive = std::chrono::steady_clock::now();
    io().watch(_socket->fd(), true, false);
    NN_LOG_INFO(logger(), "{} {}: connected to {}", kind(), name(), _address);
    return true;
  }
  std::string error;
  switch (receiveFrames(*_socket, _buffer, _source, error, Origin::Live)) {
  case Received::Nothing:
    return false;
  case Received::Frames:
    _lastReceive = std::chrono::steady_clock::now();
    return true;
  case Received::Closed:
  case Received::Error:
    disconnect(error);
    return true;
  }
  return true;
}

void TcpSubscriberNode::tick() {
  const auto now = std::chrono::steady_clock::now();
  if (_socket && !_connecting && now - _lastReceive > _timeout) {
    disconnect("nothing received for " + util::formatDuration(_timeout));
  }
  if (!_socket && now >= _nextAttempt) {
    connect();
  }
}

void TcpSubscriberNode::connect() {
  try {
    _socket = std::make_unique<netio::Socket>(netio::tcpConnect(netio::resolve(_address)));
    _connecting = true;
    io().watch(_socket->fd(), false, true); // wakes up when connected
  } catch (const std::exception &e) {
    disconnect(e.what());
  }
}

void TcpSubscriberNode::closeSockets() {
  if (_socket) {
    io().unwatch(_socket->fd());
    _socket.reset();
  }
  _connected.store(false, std::memory_order_relaxed);
}

// UdpSubscriberNode

UdpSubscriberNode::UdpSubscriberNode(Engine &engine, const NodeConfig &config)
    : NetSubscriberNode(engine, config, "udp subscriber", UdpKeys) {
  _address = params().at("address").asString();
  netio::resolveParam(params(), "address");
  _interface = params().has("interface") ? params()["interface"].asString() : std::string();
  _receiveBuffer = params().has("receiveBuffer") ? int(params()["receiveBuffer"].asUnsigned(INT32_MAX)) : 0;
  _buffer = std::make_unique<uint64_t[]>(DatagramBuffer / 8);
  _recover = params().has("recover") && params()["recover"].asBool();
  if (_recover) {
    trackKeys();
  }
}

UdpSubscriberNode::~UdpSubscriberNode() { io().stop(); }

void UdpSubscriberNode::openSockets() {
  try {
    _socket = std::make_unique<netio::Socket>(netio::udpReceiver(netio::resolve(_address), _interface, _receiveBuffer));
  } catch (const std::invalid_argument &e) {
    throw ConfigError(params()["address"].location(), e.what());
  }
  _port.store(netio::portOf(_socket->localAddress()), std::memory_order_relaxed);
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
    if (source.recoveryPort == 0 || source.lostUpTo <= source.recoveredUpTo) {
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
    NN_LOG_INFO(logger(), "{} {}: messages of publisher {} lost up to {}: gets the latest values from {}", kind(),
                name(), source.publisher, source.lostUpTo, netio::describe(address));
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
      endRecovery(sender, std::strerror(result));
      return true;
    }
    sender.connecting = false;
    io().watch(sender.recovery->fd(), true, false);
    return true;
  }
  std::string error;
  switch (receiveFrames(*sender.recovery, sender.buffer, source, error, Origin::Recovery)) {
  case Received::Nothing:
    return false;
  case Received::Frames:
    if (source.recovered) {
      NN_LOG_INFO(logger(), "{} {}: latest values of publisher {} received, up to message {}", kind(), name(),
                  source.publisher, source.recoveredUpTo);
      endRecovery(sender, {});
      _recoveries.fetch_add(1, std::memory_order_release);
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
  for (Sender &sender : _sources) {
    if (sender.recovery && now - sender.started > RecoveryTimeout) {
      endRecovery(sender, "no snapshot after " + util::formatDuration(RecoveryTimeout));
    }
  }
}

bool UdpSubscriberNode::step() {
  if (!_socket) {
    return false;
  }
  auto *bytes = reinterpret_cast<std::byte *>(_buffer.get());
  bool worked = false;
  for (int i = 0; i < DatagramsPerStep; ++i) {
    sockaddr_storage from{};
    socklen_t length = sizeof(from);
    const ssize_t count =
        recvfrom(_socket->fd(), bytes, DatagramBuffer, 0, reinterpret_cast<sockaddr *>(&from), &length);
    if (count <= 0) {
      break;
    }
    worked = true;
    Source &source = *senderOf(from, length).source;
    size_t offset = 0;
    std::string error;
    if (!handle(source, {bytes, size_t(count)}, offset, error) || offset != size_t(count)) {
      _invalid.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (_recover) {
    for (Sender &sender : _sources) {
      worked = recover(sender) || worked;
    }
  }
  return worked;
}

void UdpSubscriberNode::closeSockets() {
  for (Sender &sender : _sources) {
    endRecovery(sender, {});
  }
  if (_socket) {
    io().unwatch(_socket->fd());
    _socket.reset();
  }
}

} // namespace native::engine
