#pragma once

#include "DisruptorNode.hpp"
#include "RecordText.hpp"
#include "Wire.hpp"

#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <winsock2.h> // sockaddr_storage
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#endif

namespace native {
class Timer;
namespace tls {
class Context;
} // namespace tls
} // namespace native

/// Nodes that send messages to other processes and receive them, in the frames of Wire.hpp:
///
///   TcpPublisher    listens; each subscriber that connects gets every message from then on
///   TcpSubscriber   connects to a TcpPublisher, again after a loss, and publishes what it receives
///   UdpPublisher    sends to a multicast group (or one address): no connection, no wait for slow subscribers
///   UdpSubscriber   joins the group (or binds the address) and publishes what it receives; counts the gaps
///
/// A publisher node carries the message names that match `messages`, like a Disruptor node: messages go into a ring
/// on the thread of their publisher, and the node's thread (its I/O thread, not one that publishes them) sends them. A
/// subscriber node publishes the names of its `messages` from its thread. Symbols go by their records: the subscriber
/// finds or adds them in its own table of the type `symbols`, so the indexes of the two processes don't need to match.
///
/// The node's thread (EngineThread) with `io: libuv` (default) waits for its sockets and wakes up for a message (a
/// publisher thread then pays a wakeup when it sleeps); with `io: busy` it never waits, for the lowest latency, on a
/// core of its own (`cpu`). Several network nodes can share a thread.

namespace native::engine {

namespace netio {
class Socket;
class Tls;
class DatagramSender;
class DatagramReceiver;
class Quic;
class QuicTimer;
} // namespace netio

/// The common part of TcpPublisher and UdpPublisher
class NetPublisherNode : public DisruptorNode {
public:
  ~NetPublisherNode() override;

  /// Messages taken from the ring and sent (to every subscriber)
  uint64_t sent() const { return _sent.load(std::memory_order_relaxed); }
  /// "tcp publisher quotesOut on 0.0.0.0:9000: messages Quotes, BookUS; symbols main; io libuv"
  std::string describe() const override;
  const char *kindName() const override { return _kind.c_str(); }

protected:
  NetPublisherNode(Engine &engine,
                   const NodeConfig &config,
                   const char *kind,
                   std::initializer_list<std::string_view> keys);

  bool needsSubscribers() const override { return false; }
  void subscribeCarried(Dispatcher &dispatcher, Carried &carried) override;
  void preStartReceive() override;
  void startReceive() override;
  void stopReceive() override;
  std::string ownReaderThread() const override { return thread(); }

  /// What a destination got already: a TCP subscriber, or the UDP group
  static constexpr size_t NotAnnouncing = SIZE_MAX;
  /// Sending: its frame goes after those of the symbols that its symbol ID fields name, a SymbolIdOf back to it doesn't
  /// wait for it
  enum SymbolState : uint8_t { NotSent = 0, Sent = 1, SentPartly = 2, Sending = 3 };
  /// What a destination got of one table
  struct TableSent {
    std::vector<uint8_t> state; // by symbol index: NotSent, Sent, SentPartly (filled() was less than its struct)
    std::unordered_map<uint64_t, uint32_t> partly; // the symbols SentPartly: filled() when sent
  };
  /// A table: 0 the one of the messages' symbols (symbols), else 1 + its index in _refTables
  struct SentSymbol {
    uint32_t table;
    uint64_t symbol;
  };
  struct Stream {
    std::string out;                  // frames to send
    size_t sentBytes = 0;             // of out, already sent
    std::vector<uint8_t> names;       // by index of the name: its Name frame was sent
    TableSent symbols;                // of the table of the messages' symbols
    std::vector<TableSent> refTables; // of the other tables that symbol ID fields name, by index in _refTables
    std::vector<SentSymbol> symbolList; // the symbols sent, to announce them again (UDP)
    size_t announcing = NotAnnouncing;  // UDP: the next of symbolList to announce again, during an announcement
  };
  /// Appends the Name and Symbol frames the stream lacks, then the Message
  void encode(Stream &stream,
              uint32_t name,
              SymbolId symbol,
              const void *record,
              uint32_t size,
              uint64_t sequence,
              uint16_t flags = 0);
  /// An announcement goes in slices of about this size: the I/O thread sends live messages between them
  static constexpr size_t AnnounceSliceBytes = 64 * 1024;
  /// Starts an announcement of the stream: announceSlice() appends its slices
  static void startAnnounce(Stream &stream) { stream.announcing = 0; }
  /// Appends the Hello, the Names, then the next Symbols of the announcement, at least one, until the stream grew by
  /// limit bytes: true when the last symbol went (the announcement ended, or none was running)
  bool announceSlice(Stream &stream, uint16_t recoveryPort, size_t limit = AnnounceSliceBytes);
  /// Appends the whole announcement at once: the Hello, the Names and the Symbols of the stream again
  void announce(Stream &stream, uint16_t recoveryPort = 0);
  /// Appends the Symbol frame of a symbol if the stream lacks it, or has less of it filled (again: in any case), after
  /// those of the symbols its symbol ID fields name that the stream lacks
  void sendSymbol(Stream &stream, uint32_t table, SymbolId symbol, bool again = false);
  /// Appends the Hello, with the levels of the symbol table
  void appendHello(std::string &out, uint16_t recoveryPort = 0) const {
    wire::appendHello(out, _session, name(), recoveryPort, _levels, _identityLevel);
  }
  uint64_t session() const { return _session; }
  uint64_t lastSequence() const { return _sequence; }

  /// The latest message of each name and symbol, kept by the I/O thread when keepLatest() was called before the
  /// start: for conflation (TCP) and recovery (UDP). A key is the name and the slot: 0 without symbol, else symbol + 1.
  struct Key {
    uint32_t name;
    uint32_t slot;
  };
  static constexpr uint64_t MaxLatestSlots = uint64_t(1) << 24; // symbols from 2^24 - 1 on aren't kept: sent as usual
  void keepLatest() { _keepLatest = true; }
  bool keepsLatest() const { return _keepLatest; }
  /// The key of a message, false if it isn't kept
  static bool keyOf(uint32_t name, SymbolId symbol, Key &key);
  /// Appends the latest messages of these keys, with the flag Conflated, then a Heartbeat with it
  void encodeLatest(Stream &stream, std::span<const Key> keys);
  /// The latest messages of every key, encoded in parts, so that the live messages of the other subscribers never wait
  /// for a whole snapshot: from the first key, up to the sequence of now
  struct LatestCursor {
    uint32_t name = 0, slot = 0; // the next key
    uint64_t upTo = 0;           // the sequence when it started: the values are at least that recent
    uint64_t bytes = 0;          // appended so far
  };
  LatestCursor startLatest() const { return {0, 0, _sequence, 0}; }
  /// Bytes of a part: about 40 us of the I/O thread with 64-byte messages and their symbols (snapshot_benchmark)
  static constexpr size_t LatestPartBytes = 64 * 1024;
  /// Appends the next part, with the flag Conflated; after the last one, a Heartbeat with it and the sequence of the
  /// start (a message lost after the start is a gap beyond it: recovered again). True when it ended.
  bool encodeLatestPart(Stream &stream, LatestCursor &cursor);
  /// Every part at once
  void encodeAllLatest(Stream &stream);

  /// On the I/O thread
  virtual void openSockets() = 0; // before the start: an error fails it
  virtual void beginMessages() {} // before a batch from the ring
  virtual void onMessage(uint32_t name, SymbolId symbol, const void *record, uint32_t size) = 0;
  virtual bool flush() = 0; // after a batch, and in each step: true if it sent something
  virtual void tick() = 0;  // heartbeats, announcements, closed connections
  virtual void closeSockets() = 0;

  EngineThread &io() { return *_io; }
  const std::string &kind() const { return _kind; }
  std::string _address; // as configured
  util::NanoDuration _heartbeat;
  /// TCP: the last send of anything, the heartbeat goes `_heartbeat` after it
  std::chrono::steady_clock::time_point _lastSend{};
  /// UDP: when the subscribers were last given the number of the last message, by a message or a heartbeat. The
  /// heartbeat goes `_heartbeat` after it: the announcements don't count, they don't show the last messages lost
  std::chrono::steady_clock::time_point _lastSequenceSent{};

private:
  template <bool Report, bool Ticks> static void forwardAndWake(void *context, SymbolId symbol, const void *msg);
  bool step();
  void storeLatest(uint32_t name, SymbolId symbol, const void *record, uint32_t size);
  void encodeOneLatest(Stream &stream, Key key);
  /// The Name frame of a carried name, with the tables of symbol ID fields
  void appendName(std::string &out, uint32_t name) const;
  /// With symbols: the table of a symbol ID field, as SentSymbol::table, and the fields of its symbols. Throws
  /// ConfigError if the engine has none.
  uint32_t refTable(const detail::SymbolIdPlace &place, const std::string &of);
  void addTableRefs(uint32_t table);
  /// With symbols: the symbol ID fields of a carried name, the tables they name, and what its Name frame says
  void addNameRefs(const Dispatcher &dispatcher, uint32_t name);
  /// Appends the Symbol frames of the symbols that the symbol ID fields of a message name, that the stream lacks
  void encodeRefs(Stream &stream, uint32_t name, const void *record);
  /// Appends the Symbol frame, filled up to there; added: a symbol new to the stream. Main: of table 0, the table of
  /// the messages' symbols, without the branches of the other tables (announcements).
  template <bool Main = false>
  void encodeSymbol(Stream &stream, uint32_t table, uint64_t symbol, uint32_t filled, bool added);
  SymbolStore &tableOf(uint32_t table) const { return table == 0 ? *_store : *_refTables[table - 1]; }
  static TableSent &sentOf(Stream &stream, uint32_t table) {
    return table == 0 ? stream.symbols : stream.refTables[table - 1];
  }

  struct Latest {
    std::vector<uint64_t> record; // aligned to 8
    uint32_t size = 0;
    uint64_t sequence = 0; // 0: none yet
  };
  bool _keepLatest = false;
  std::vector<std::vector<Latest>> _latest; // by name, then slot

  std::string _kind;
  std::string _symbolType;
  SymbolStore *_store = nullptr;
  std::vector<SymbolLevel> _levels; // of the table's type, for the Hello
  uint32_t _identityLevel = 0;
  std::vector<uint64_t> _symbolBuffer; // a symbol record, its arrays compacted
  /// With symbols: the symbol ID fields of a message or of the symbols of a table
  struct Refs {
    std::vector<detail::SymbolIdPlace> places;
    std::vector<uint32_t> tables; // by place: as SentSymbol::table
  };
  std::vector<Refs> _tableRefs; // by table, as SentSymbol::table
  struct NameRefs : Refs {
    wire::NameRefsOut out; // in its Name frame: none if neither the message nor the symbols have symbol ID fields
  };
  std::vector<NameRefs> _nameRefs;       // by index of the name
  std::vector<SymbolStore *> _refTables; // that symbol ID fields name, other than _store
  /// sendSymbol(): the symbols to send, after those they name
  struct Pending {
    uint32_t table;
    SymbolId symbol;
    uint32_t filled;
    bool added;  // new to the stream
    bool walked; // the symbols it names are pending
  };
  std::vector<Pending> _pending;
  EngineThread *_io = nullptr;
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _ticker;
  std::optional<util::Disruptor::Subscriber> _reader;
  uint64_t _session = 0;
  uint64_t _sequence = 0;
  std::atomic<uint64_t> _sent{0};
  /// With latency: from the publish to the end of the flush() that sent the message ("send")
  util::LatencyReporter *_latency = nullptr;
  std::vector<uint64_t> _starts; // the ticks of the publishes of a batch, reserved for one
};

/// Listens for TcpSubscribers. Params: listen (host:port, :0 for any free port), messages, symbols (optional),
/// capacity (ring slots, 4096), heartbeat (1s), maxClientBuffer (bytes waiting for a slow subscriber before
/// it is disconnected, 64 MiB), conflate (false), conflateAfter (bytes waiting before a subscriber gets the latest
/// values instead of every message, 1 MiB), snapshot (false: true keeps the latest value of each name and symbol, for
/// the TcpSubscribers with snapshot, which get them when they connect; conflate keeps them too), sendBuffer (SO_SNDBUF
/// bytes of each connection, the system's default if not given), tls ({cert, key, clientCa}: TLS, and with clientCa the
/// subscribers must present a certificate signed by it), handshakeTimeout (a subscriber that hasn't ended its TLS
/// handshake by then is disconnected, 5s), fullDisruptorReport, fullDisruptorInterval.
class TcpPublisherNode : public NetPublisherNode {
public:
  TcpPublisherNode(Engine &engine, const NodeConfig &config);
  ~TcpPublisherNode() override;

  /// After the start: the port it listens on, e.g. for listen: 127.0.0.1:0
  uint16_t port() const { return _port; }
  /// Subscribers connected now
  uint64_t clients() const { return _clientCount.load(std::memory_order_relaxed); }
  /// Subscribers disconnected because maxClientBuffer was reached
  uint64_t slowClients() const { return _slowClients.load(std::memory_order_acquire); }
  /// Times a subscriber fell conflateAfter bytes behind and got the latest values instead of every message
  uint64_t conflations() const { return _conflations.load(std::memory_order_acquire); }
  /// Handshakes that failed or didn't end in handshakeTimeout: a subscriber without a valid certificate, or that
  /// doesn't speak TLS
  uint64_t refusedClients() const { return _refusedClients.load(std::memory_order_acquire); }
  /// Latest values sent to subscribers that asked for them when they connected (snapshot), all their parts
  uint64_t snapshots() const { return _snapshots.load(std::memory_order_acquire); }
  std::string describe() const override;

protected:
  void openSockets() override;
  void onMessage(uint32_t name, SymbolId symbol, const void *record, uint32_t size) override;
  bool flush() override;
  void tick() override;
  void closeSockets() override;

private:
  struct Client;
  void accept();
  void onReadable(int fd);
  /// Reads what the subscriber sent: false if it was dropped
  bool receiveFrom(size_t index);
  void sendSnapshot(Client &client);
  void drop(size_t index, const std::string &why);
  void refuse(size_t index); // a failed handshake
  void watchWrites(Client &client, bool writing);

  void conflate(Client &client, uint32_t name, SymbolId symbol, const void *record, uint32_t size);

  std::unique_ptr<netio::Socket> _listener;
  std::shared_ptr<tls::Context> _tls; // null without TLS
  bool _clientCertificates = false;
  util::NanoDuration _handshakeTimeout;
  int _sendBuffer;
  std::vector<std::unique_ptr<Client>> _clients;
  uint64_t _maxClientBuffer;
  bool _conflate;
  uint64_t _conflateAfter;
  std::atomic<uint16_t> _port{0};
  std::atomic<uint64_t> _clientCount{0}, _slowClients{0}, _conflations{0}, _refusedClients{0}, _snapshots{0};
};

/// Sends to a multicast group or one address. Params: address (host:port), interface (IPv4 address of the interface
/// for multicast), ttl (1), maxDatagram (bytes, 1400), sendBuffer (SO_SNDBUF bytes; on macOS also the largest
/// datagram, 9216 bytes by default), announce (interval of the Hello, Names and Symbols, 1s),
/// recovery (host:port where UdpSubscribers with recover: true get the latest values after a gap, none by default),
/// messages, symbols, capacity, heartbeat (1s), fullDisruptorReport, fullDisruptorInterval.
///
/// quic ({cert, key, clientCa}): QUIC instead, encrypted. The publisher listens on address (host:port, :0 for any free
/// port) and UdpSubscribers with quic connect to it; each gets the messages in DATAGRAM frames, which are lost rather
/// than sent again, like UDP. recovery: true sends the latest values on a stream of the connection. With clientCa the
/// subscribers must present a certificate signed by it. Not with interface, ttl or maxDatagram: the connection sets
/// the size of its datagrams.
class UdpPublisherNode : public NetPublisherNode {
public:
  UdpPublisherNode(Engine &engine, const NodeConfig &config);
  ~UdpPublisherNode() override;

  /// Datagrams the system refused (a full send buffer, a datagram too large): lost. QUIC: also the frames larger than
  /// a datagram, and those that waited for a subscriber more than 1 MiB behind.
  uint64_t lostDatagrams() const { return _lost.load(std::memory_order_acquire); }
  /// The errno of the last datagram the system refused for another reason than a full buffer (EMSGSIZE: too large),
  /// 0 if none; logged once as a warning
  int sendError() const { return _sendError.load(std::memory_order_relaxed); }
  /// After the start: the TCP port of recovery, 0 for none. QUIC: the port it listens on.
  uint16_t recoveryPort() const { return _recoveryPort.load(std::memory_order_relaxed); }
  /// Snapshots sent to UdpSubscribers that lost messages
  uint64_t recoveries() const { return _recoveries.load(std::memory_order_relaxed); }
  /// QUIC: subscribers connected now
  uint64_t clients() const { return _clientCount.load(std::memory_order_relaxed); }
  /// QUIC: handshakes that failed: a certificate refused, another protocol, a timeout
  uint64_t refusedClients() const { return _refusedClients.load(std::memory_order_acquire); }
  /// After the start, QUIC: the port it listens on
  uint16_t port() const { return _port.load(std::memory_order_relaxed); }
  std::string describe() const override;

protected:
  void openSockets() override;
  void onMessage(uint32_t name, SymbolId symbol, const void *record, uint32_t size) override;
  bool flush() override;
  void tick() override;
  void closeSockets() override;

private:
  struct Recovery;
  struct QuicClient;
  void acceptRecovery();
  bool flushRecoveries();
  void closeRecovery(size_t index, const char *why);
  bool flushQuic();
  bool receiveQuic();
  bool sendQuic(QuicClient &client);
  void expireQuic();
  void dropQuic(size_t index);
  void reportSendError(int error);
  /// Plain UDP: the next slice of the announcement, sent
  void sendSlice();

  std::unique_ptr<netio::Socket> _socket;
  std::unique_ptr<netio::DatagramSender> _sender;
  std::atomic<int> _sendError{0}; // the last one, logged
  Stream _stream;
  std::string _part; // QUIC: the datagram of a Part
  // Plain UDP: the datagrams of a flush, in out or in _parts (the Parts of the frames larger than maxDatagram)
  struct Datagram {
    bool inParts;
    size_t offset, size;
  };
  std::vector<Datagram> _datagrams;
  std::string _parts;
  uint64_t _partId = 0;
  // A loss the publisher knows about (a failed send, QUIC's backlog overflow): the next tick sends the heartbeat,
  // so the subscribers count the gap and recover without waiting out the interval
  bool _heartbeatDue = false;
  std::string _interface;
  int _ttl;
  int _sendBuffer;
  uint32_t _maxDatagram;
  util::NanoDuration _announce;
  std::chrono::steady_clock::time_point _lastAnnounce{};
  std::shared_ptr<Timer> _sliceTimer; // plain UDP: the next slice of an announcement, while one runs
  std::string _recoveryAddress; // empty: none
  std::unique_ptr<netio::Socket> _recoveryListener;
  std::vector<std::unique_ptr<Recovery>> _recoveryClients;
  std::shared_ptr<tls::Context> _quic; // null without QUIC
  bool _clientCertificates = false;
  bool _quicRecovery = false;
  std::unique_ptr<netio::DatagramReceiver> _receiver;
  std::unique_ptr<netio::QuicTimer> _quicTimer;
  std::vector<std::unique_ptr<QuicClient>> _quicClients;
  std::atomic<uint16_t> _recoveryPort{0}, _port{0};
  std::atomic<uint64_t> _lost{0}, _recoveries{0}, _clientCount{0}, _refusedClients{0};
};

/// The common part of TcpSubscriber and UdpSubscriber
class NetSubscriberNode : public NodeBase {
public:
  ~NetSubscriberNode() override;

  /// Messages published
  uint64_t received() const { return _received.load(std::memory_order_relaxed); }
  /// Messages of a configured name not published: its Name or Symbol not received yet, a record that is not valid,
  /// arrays above the capacities, a full symbol table
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Messages lost on the way: the holes in the sequence of the publisher (UDP)
  uint64_t gaps() const { return _gaps.load(std::memory_order_relaxed); }
  /// Heartbeats received: the publisher had nothing to send for its heartbeat interval
  uint64_t heartbeats() const { return _heartbeats.load(std::memory_order_relaxed); }
  /// Latest values published instead of the messages before them: TCP conflation, UDP recovery, snapshots
  uint64_t conflated() const { return _conflated.load(std::memory_order_relaxed); }
  /// With snapshot: the latest values received when it connected (TCP, QUIC) or found a publisher (UDP)
  uint64_t snapshots() const { return _snapshots.load(std::memory_order_acquire); }
  /// Messages copied to give their symbol ID fields our IDs. Those whose fields name only symbols that have the same ID
  /// here as at the publisher, and of our version, are published as they came: a table that only this subscriber fills
  /// gets the publisher's IDs.
  uint64_t translated() const { return _translated.load(std::memory_order_relaxed); }
  /// Messages that name a symbol of the publisher that our tables don't have, by their symbol or a symbol ID field:
  /// dropped (unknownSymbols: ignore; fail fails the engine at the first)
  uint64_t unknownSymbols() const { return _unknown.load(std::memory_order_relaxed); }

  void init() override;
  void preStartPublish() override;
  void startPublish() override;
  void preStopPublish() override;

protected:
  NetSubscriberNode(Engine &engine,
                    const NodeConfig &config,
                    const char *kind,
                    std::initializer_list<std::string_view> keys);

  /// What a subscriber knows of one publisher
  struct Source {
    uint64_t session = 0;
    uint64_t nextSequence = 0; // 0: none yet
    struct Name {
      int32_t local = -1; // index in _names, -1: not configured or not valid
      uint32_t fixedSize = 0;
      uint32_t version = 0; // of the publisher's struct
      bool known = false;
      bool convert = false; // its messages go through converted(): an older struct, or symbol ID fields
    };
    static constexpr int32_t MainMap = -2, NoMap = -1;
    /// The IDs of a table of the publisher, to ours
    struct IdMap {
      std::vector<SymbolId> ours; // by the publisher's index: ours, UndefinedSymbol if none, Unknown
      uint64_t same = 0;          // its indexes below it are our IDs too
      std::unordered_map<uint64_t, std::string> unknown; // unknownSymbols: fail: the Unknown ones, for the error
      SymbolId at(uint64_t index) const { return index < ours.size() ? ours[index] : UndefinedSymbol; }
    };
    std::vector<Name> names; // by the publisher's number; 16 bytes, read by each message
    /// By the publisher's number of a name, then by symbol ID field of our name (LocalName::refs): the index in refMaps
    /// of the publisher's table it names, MainMap for the table of the messages' symbols, NoMap for none (its messages
    /// that name a symbol are dropped)
    std::vector<std::vector<int32_t>> nameMaps;
    IdMap symbols;
    std::unordered_map<uint64_t, uint32_t> partly; // the publisher's indexes received partly filled: what was filled
    /// By symbol ID field of the symbols of our table (OurTable::places): the map of the table it names, as
    /// nameMaps; empty until a Name frame describes the publisher's table
    std::vector<int32_t> mainRefs;
    bool mainDescribed = false;
    /// The other tables of the publisher that symbol ID fields name, each mapped into one of ours, as symbols is
    struct RefMap {
      uint64_t type = 0;   // of the Symbol frames of the publisher's table (wire::NameTable::frames)
      int32_t table = -1;  // ours, in _tables; -1: none of ours reads its symbols
      uint32_t prefix = 0; // the bytes of its symbols that our table reads (commonPrefix())
      IdMap symbols;
      std::unordered_map<uint64_t, uint32_t> partly;
      std::vector<int32_t> refs; // as mainRefs
      bool described = false;
    };
    std::vector<RefMap> refMaps;
    TypeId levelsType = 0;                         // of the publisher's table, from the Hello; 0: not sent (older)
    uint32_t levelsPrefix = 0; // the bytes of its symbols that our table reads (commonPrefix()), 0 for none
    std::string publisher;
    uint16_t recoveryPort = 0;                  // UDP: from the Hello
    uint64_t lostUpTo = 0;                      // UDP: the last message lost
    uint64_t recoveredUpTo = 0;                 // UDP: the latest values are known up to this message
    bool recovered = false;                     // a recovery stream ended (its conflated Heartbeat)
    bool snapshotDue = false;                   // a new session: a subscriber with snapshot asks for the latest values
    uint64_t latestRuns = 0;                    // TCP: runs of latest values received (their conflated Heartbeats)
    std::vector<std::vector<uint64_t>> keyLast; // with trackKeys(): by name, then slot, the last message published
    struct Assembly {                           // a frame that comes in Parts
      uint64_t id = 0;
      uint32_t total = 0, filled = 0; // bytes of the frame, and those received, in order
      bool done = true;               // handled, or given up: its other Parts are ignored
      std::unique_ptr<uint64_t[]> data;
      size_t capacity = 0;
    } part;
  };
  /// Where frames come from: a stream of messages (TCP, UDP), or the snapshot of a UDP recovery
  enum class Origin { Live, Recovery };
  /// Reads the frames of data (whole frames for UDP). False on a frame that is not valid: error says why.
  bool handle(Source &source,
              std::span<const std::byte> data,
              size_t &offset,
              std::string &error,
              Origin origin = Origin::Live);
  /// A Part of a frame: the frame is handled when all its Parts came, in order
  bool handlePart(Source &source, const wire::Frame &frame, std::string &error, Origin origin);
  /// The frames of a TCP stream, in an aligned buffer that grows for a large frame
  struct StreamBuffer {
    std::unique_ptr<uint64_t[]> data;
    size_t size = 0, filled = 0;
    std::byte *bytes() { return reinterpret_cast<std::byte *>(data.get()); }
  };
  enum class Received { Nothing, Frames, Closed, Error };
  /// Receives from a TCP socket (through tls if not null) into buffer and handles the whole frames: Closed and Error
  /// set error
  Received receiveFrames(
      netio::Socket &socket, netio::Tls *tls, StreamBuffer &buffer, Source &source, std::string &error, Origin origin);
  /// UDP recovery: each message is published only if it is newer than the last one of its name and symbol
  void trackKeys() { _trackKeys = true; }
  /// The latest values asked for when connecting came: counted, logged
  void snapshotReceived(const Source &source);
  /// The snapshot param: false by default
  bool readSnapshot();

  virtual void openSockets() = 0;
  virtual bool step() = 0;
  virtual void tick() = 0;
  virtual void closeSockets() = 0;

  EngineThread &io() { return *_io; }
  const std::string &kind() const { return _kind; }
  /// After a read from the socket of live messages: the start of their latency
  void readDone() {
    if (_latency != nullptr) {
      _readTicks = util::cpuTicks();
    }
  }
  std::string _address;

private:
  /// What converted() reads: away from the messages that need none (LocalName stays 128 bytes with libc++, an index
  /// into _names costs no multiplication)
  struct Conversion {
    RecordBuffer record;           // for older versions of the publisher, and to translate symbol ID fields
    detail::SymbolIdFields fields; // with symbols: the values of its symbol ID fields
  };
  struct LocalName {
    std::string name;
    const MsgInfo *info;
    std::vector<uint32_t> capacities;
    Publisher publisher;
    std::unique_ptr<Conversion> converted;
    std::vector<detail::SymbolIdPlace> refs; // with symbols: its symbol ID fields
    std::vector<uint32_t> refTables;         // by field: our table of its symbols, in _tables
  };
  /// With symbols, our tables: the one of the messages' symbols, then those that symbol ID fields name
  struct OurTable {
    SymbolStore *store;
    std::unique_ptr<RecordBuffer> key;          // for internRecord()
    std::vector<detail::SymbolIdPlace> places;  // the symbol ID fields of its symbols
    std::vector<uint32_t> tables;               // by field: our table of its symbols, in _tables
  };
  /// Our table of a symbol ID field, in _tables. Throws ConfigError if the engine has none.
  uint32_t ourTable(const detail::SymbolIdPlace &place, const std::string &of);
  void handleMessage(Source &source, const wire::Frame &frame, std::string &error, bool &ok, Origin origin);
  /// A Name frame with symbol ID fields: maps each table it names into the one of ours that reads its symbols, when
  /// one does, and each field of our name (into fieldMaps, of Source::nameMaps), and of the symbols of our tables, to
  /// the map of its table
  void mapRefs(Source &source,
               const Source::Name &remote,
               std::vector<int32_t> &fieldMaps,
               const wire::NameView &view,
               bool first);
  /// The maps of fields of ours (places, our tables of each), from the publisher's fields at the same place in the
  /// Name frame (its message's, or those of a table from firstRef): as Source::nameMaps
  std::vector<int32_t> mapFields(Source &source,
                                 const wire::NameView &view,
                                 std::span<const detail::SymbolIdPlace> places,
                                 std::span<const uint32_t> tables,
                                 bool ofTable,
                                 uint32_t firstRef,
                                 uint32_t refCount,
                                 bool log,
                                 const std::string &of);
  /// In Source::IdMap::ours, a symbol of the publisher that our table doesn't have (unknownSymbols: ignore or fail)
  static constexpr SymbolId Unknown = UndefinedSymbol - 1;
  /// A message that names an Unknown symbol of a map: counted, and with fail, fails the engine
  void unknown(const Source &source, const Source::IdMap &map, uint64_t index, const LocalName &local);
  /// A map of Source::nameMaps, nullptr for NoMap
  static const Source::IdMap *idMap(const Source &source, int32_t map) {
    return map == Source::MainMap ? &source.symbols : map >= 0 ? &source.refMaps[size_t(map)].symbols : nullptr;
  }
  /// Our ID of the publisher's index in a map (of Source::nameMaps), UndefinedSymbol if none, or Unknown
  static SymbolId ourSymbol(const Source &source, int32_t map, uint64_t index);
  /// A message of the publisher's version, or with symbol ID fields: of our version, with our IDs. The record itself if
  /// it is, else its copy in local.converted->record. nullptr if a field names a symbol we have no ID for; when it is
  /// Unknown, _unknownAt says which.
  const void *
  converted(const Source &source, const Source::Name &remote, LocalName &local, const void *record, uint32_t name);
  /// converted() for a publisher of an older version: the fields that its version has get our IDs, then upgrade() runs
  const void *
  convertedOlder(const Source &source, const Source::Name &remote, LocalName &local, const void *record, uint32_t name);
  /// Whether a record is of our layout (or a newer one), and its symbol ID fields name only symbols with the same ID
  /// here (Source::IdMap::same)
  static bool
  sameIds(const Source &source, const Source::Name &remote, const LocalName &local, const void *record, uint32_t name);
  /// The IDs of the symbol ID fields of a converted record, from the publisher's to ours: false if one has none
  bool translateIds(const Source &source, const std::vector<int32_t> &maps, LocalName &local);
  /// Our ID of a symbol ID field's value: UndefinedSymbol for none or an Unknown one, which _unknownAt keeps
  SymbolId ourField(const Source &source, int32_t map, uint64_t index);
  /// A Symbol frame of a table mapped into our table: symbols, partly and refs as those of Source
  void receiveSymbol(const Source &source,
                     Source::IdMap &symbols,
                     std::unordered_map<uint64_t, uint32_t> &partly,
                     uint32_t table,
                     const std::vector<int32_t> &refs,
                     uint32_t prefix,
                     const wire::SymbolView &view);
  /// prefix: the bytes of the publisher's struct that our table reads (prefixOf()). The IDs of its symbol ID fields go
  /// to ours, none if we have none.
  SymbolId internSymbol(const Source &source,
                        uint32_t table,
                        const std::vector<int32_t> &refs,
                        const wire::SymbolView &symbol,
                        uint32_t prefix);
  /// The bytes of the publisher's struct that it filled
  static uint32_t filledOf(const wire::SymbolView &symbol);
  /// The bytes of the publisher's struct that our table reads: those of the most detailed type both have, 0 for none
  uint32_t prefixOf(const Source &source, const wire::SymbolView &symbol) const;

  std::string _kind;
  std::vector<LocalName> _names;
  SymbolStore *_store = nullptr;
  std::vector<OurTable> _tables;
  std::vector<uint64_t> _symbolCopy; // a symbol whose symbol ID fields go to our IDs
  EngineThread *_io = nullptr;
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _ticker;
  bool _trackKeys = false;
  /// With latency: from the read of a live message to the end of its handlers ("publish")
  util::LatencyReporter *_latency = nullptr;
  uint64_t _readTicks = 0;
  std::atomic<uint64_t> _received{0}, _dropped{0}, _gaps{0}, _conflated{0}, _snapshots{0}, _heartbeats{0};
  std::atomic<uint64_t> _translated{0}, _unknown{0};
  UnknownSymbols _unknownSymbols = UnknownSymbols::Add;
  struct UnknownAt {
    const Source::IdMap *map = nullptr; // nullptr: none
    uint64_t index = 0;
  };
  UnknownAt _unknownAt; // the Unknown symbol of the publisher that converted() found last
};

/// Connects to a TcpPublisher. Params: connect (host:port), messages (name: type, or name: {type, capacities}), symbols
/// (optional), reconnect (1s), timeout (no frame for that long ends the connection, 5s), receiveBuffer (SO_RCVBUF
/// bytes, the system's default if not given), snapshot (false: true asks the publisher for the latest value of each
/// name and symbol at each connection, before the messages; the TcpPublisher needs snapshot or conflate), tls (true:
/// TLS, the publisher's certificate verified with the system's authorities; or {ca, cert, key, serverName}: its
/// authorities, the subscriber's own certificate, the name to check instead of the host of connect). Needs a thread.
class TcpSubscriberNode : public NetSubscriberNode {
public:
  TcpSubscriberNode(Engine &engine, const NodeConfig &config);
  ~TcpSubscriberNode() override;

  bool connected() const { return _connected.load(std::memory_order_relaxed); }
  /// Connections made, the first included
  uint64_t connections() const { return _connections.load(std::memory_order_relaxed); }

protected:
  void openSockets() override { connect(); } // the first attempt, before the start
  bool step() override;
  void tick() override;
  void closeSockets() override;

private:
  void connect();
  void disconnect(const std::string &why);
  void markConnected(const std::string &how); // how: ", TLSv1.3 ..." or empty
  /// Sends what is left of the request of the latest values: false if the connection failed
  bool sendSnapshotRequest();

  std::unique_ptr<netio::Socket> _socket;
  bool _connecting = false;
  std::shared_ptr<tls::Context> _tls; // null without TLS
  std::string _serverName;            // that the publisher's certificate must have
  std::unique_ptr<netio::Tls> _session;
  bool _accepted = false; // TLS: frames came through the session
  StreamBuffer _buffer; // aligned to 8: the records are read in place
  Source _source;
  util::NanoDuration _reconnect, _timeout;
  int _receiveBuffer;
  bool _snapshot = false;
  enum class Request { None, ToSend, Sent } _request = Request::None; // of the latest values, on this connection
  std::string _requestOut;                                            // what is left to send of it
  uint64_t _runsAtRequest = 0;
  std::chrono::steady_clock::time_point _nextAttempt{}, _lastReceive{}, _requested{};
  std::atomic<bool> _connected{false};
  std::atomic<uint64_t> _connections{0};
};

/// Joins a multicast group, or binds an address, and reads the UdpPublishers that send to it. Params: address
/// (host:port, :0 for any free port), interface (IPv4 address for multicast), receiveBuffer (SO_RCVBUF bytes),
/// messages, symbols, recover (false: true gets the latest values from the publisher's recovery port after a
/// gap), snapshot (false: true gets them when it finds a publisher, or the publisher starts again, so it doesn't wait
/// for each symbol's next message; the publisher needs recovery). Needs a thread.
///
/// quic (true: the publisher's certificate verified with the system's authorities; or {ca, cert, key, serverName}, as
/// tls of a TcpSubscriber): connects with QUIC to the UdpPublisher with quic at address, again reconnect (1s) after a
/// loss; recover and snapshot (at each connection) get the latest values on a stream of the connection.
class UdpSubscriberNode : public NetSubscriberNode {
public:
  UdpSubscriberNode(Engine &engine, const NodeConfig &config);
  ~UdpSubscriberNode() override;

  /// After the start: the port it receives on
  uint16_t port() const { return _port; }
  /// Datagrams that held frames that are not valid
  uint64_t invalidDatagrams() const { return _invalid.load(std::memory_order_relaxed); }
  /// Recoveries that ended: the latest values received after a gap (snapshots() counts those at the start)
  uint64_t recoveries() const { return _recoveries.load(std::memory_order_acquire); }
  /// QUIC: connected to the publisher (it sent the first frames)
  bool connected() const { return _connected.load(std::memory_order_relaxed); }
  /// QUIC: connections made, the first included
  uint64_t connections() const { return _connections.load(std::memory_order_relaxed); }
  /// QUIC: packets sent to the publisher, on all connections: the handshakes, the acknowledgements (at most one a
  /// millisecond once connected), the requests of recovery
  uint64_t packetsSent() const {
    return _packetsSent.load(std::memory_order_relaxed) + _packetsSentNow.load(std::memory_order_relaxed);
  }

protected:
  void openSockets() override;
  bool step() override;
  void tick() override;
  void closeSockets() override;

private:
  std::unique_ptr<netio::Socket> _socket;
  std::unique_ptr<netio::DatagramReceiver> _receiver;
  struct Sender {
    sockaddr_storage address;
    socklen_t length;
    std::unique_ptr<Source> source;
    // A recovery: a TCP connection to the publisher's recovery port
    std::unique_ptr<netio::Socket> recovery;
    bool connecting = false;
    bool snapshot = false; // the recovery is the snapshot of a new session, not of a gap
    StreamBuffer buffer;
    std::chrono::steady_clock::time_point started{}, nextAttempt{};
  };
  Sender &senderOf(const sockaddr_storage &from, socklen_t length);
  bool recover(Sender &sender); // true if it did something
  void endRecovery(Sender &sender, const std::string &why);
  struct QuicLink;
  void connectQuic();
  bool stepQuic();
  void disconnectQuic(const std::string &why);
  void armQuic(); // the timer at the connection's expiry, or the next write of acknowledgements
  uint64_t _lastQuicWrite = 0;
  std::shared_ptr<tls::Context> _quic; // null without QUIC
  std::string _serverName;
  std::unique_ptr<QuicLink> _link;
  Source _quicSource; // the publisher, across the connections
  std::unique_ptr<netio::QuicTimer> _quicTimer;
  util::NanoDuration _reconnect;
  std::chrono::steady_clock::time_point _nextAttempt{};
  std::atomic<bool> _connected{false};
  std::atomic<uint64_t> _connections{0};
  std::atomic<uint64_t> _packetsSent{0};    // QUIC: of the connections before the current one
  std::atomic<uint64_t> _packetsSentNow{0}; // QUIC: of the current one
  std::vector<Sender> _sources; // by the address of the publisher
  size_t _lastSource = 0;
  std::string _interface;
  int _receiveBuffer;
  std::atomic<uint16_t> _port{0};
  bool _recover = false;
  bool _snapshot = false;
  std::atomic<uint64_t> _invalid{0}, _recoveries{0};
};

} // namespace native::engine
