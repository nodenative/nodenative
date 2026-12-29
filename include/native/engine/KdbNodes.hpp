#pragma once

#include "DisruptorNode.hpp"
#include "Node.hpp"

#include <native/util/NanoTime.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

/// Nodes between the engine and kdb+, over q's IPC, see doc/engine/kdb.md:
///
///   KdbPublisher  sends the messages of a ring node to a q process: a call of a function per table and buffer of
///                 rows, the .u.upd of a tickerplant by default
///   KdbSubscriber publishes the rows of the tables of a q process: it subscribes to them with a function, the .u.sub
///                 of a tickerplant by default, and reads what q sends in place
///
/// The columns are those of RecordSchema (doc/engine/tables.md), as PgPublisher's: sym, the name of the message's
/// symbol, then a column per value of the record ("price", "inner.x", "levels.0"), renamed by `columns`, then a column
/// per path that `columns` adds.

namespace native {
class Timer;
} // namespace native

namespace native::engine {

class SymbolStore;

namespace kdb {
class Link;
class Object;
} // namespace kdb

/// Sends messages to the tables of a q process, as a feed sends them to a tickerplant. It reads them from a ring node,
/// a Disruptor, ThrottleDisruptor or ConflatedDisruptor, which decides what a publisher does while q is slow: wait,
/// drop, or keep the latest message of each symbol. The publishers never serialize: the node's thread does.
///
/// Params: ring (the ring node), address (host:port), user and password (q's -u or -U: password: ${env:KDB_PASSWORD}),
/// messages (a map of message names to {table, symbol, columns, mode, function}: table is q's, the name of the message
/// in lower case by default; symbol the column of the names of the symbols, sym by default; mode append, every
/// message, or latest, see below; function the table's own), function (the function that q calls with the name of the
/// table and its columns, .u.upd by default), format (list: the columns, as tick.q's .u.upd takes them;
/// table: a table of them, for a function that takes one; list by default), buffer ({size, copies}: the rows of a
/// buffer, 4096, and the buffers of each table, 4), flushInterval (how long a buffer that isn't full waits for more
/// rows; 0, the default: it goes at the end of each batch that the ring gives), sendThread (a thread that sends the
/// buffers; without, the node's thread sends them), symbols (the type of the symbol table that names the symbols, main
/// by default), compress (true: a buffer of more than 2000 bytes goes compressed when that halves it, as q sends to
/// another host; false by default), reconnect (1s), timeout (of the connection, the login and the checks, 10s),
/// sendBuffer (SO_SNDBUF of the connection in bytes, the system's default).
///
/// At the start the node asks q for the columns of each table (meta) and sends its values in their order, of their
/// types: each column of q needs a value, and each value a column, but the first column, a timespan without a value,
/// which the function fills (tick.q's .u.upd: the time q got the message). A table that doesn't exist, a column that
/// can't take its value, or a q out of reach fails the start.
///
/// The node's thread writes each message as a row of q's bytes into the buffer of its table: a vector per column, of
/// the column's type, at its place in the message; the names of the symbols are written once per symbol, then copied.
/// A buffer is sent when it is full, or when flushInterval passed since its first row: its counts are set, and the
/// message (function; `table; columns) goes to the connection with one vectored write. While q is slow to read, the
/// next buffers wait; when all the buffers of a table wait, the node stops reading the ring until q took one. After a
/// lost connection, the node connects again, checks that the tables have the columns of the start, and sends again the
/// buffer that didn't go whole; one that went whole may be lost with the connection.
///
/// mode latest keeps a row per symbol in q: the node keeps a copy of the last message of each symbol, and writes those
/// that changed into a buffer at the end of a batch (or after flushInterval), a row per symbol, as a table for q's
/// upsert ("upsert"; `table; table), or the table's function. With upsert, the table must be keyed by the symbol's
/// column alone (keys, checked with meta). While q is slow, the copies take the next messages: the ring never stalls.
class KdbPublisherNode : public NodeBase {
public:
  KdbPublisherNode(Engine &engine, const NodeConfig &config);
  ~KdbPublisherNode() override;

  /// Rows sent, in messages that went whole to the connection
  uint64_t written() const { return _written.load(std::memory_order_relaxed); }
  /// Messages sent: calls of the function
  uint64_t messages() const { return _messages.load(std::memory_order_relaxed); }
  /// Rows not sent: q took them neither before the stop; with latest, the messages without a symbol too
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Values that the type of their column can't hold, sent as its null (0 for a boolean or a byte)
  uint64_t outOfRange() const { return _outOfRange.load(std::memory_order_relaxed); }
  /// Connections lost (or refused) since the start
  uint64_t disconnections() const { return _disconnections.load(std::memory_order_relaxed); }
  /// The times the node stopped reading the ring: the buffers of a table all waited for q
  uint64_t stalls() const { return _stalls.load(std::memory_order_relaxed); }
  /// "kdb publisher toTp: Trades -> trades, Quotes -> quotes; .u.upd at 127.0.0.1:5010; ring toKdb, 4 x 4096 rows;
  /// thread kdb, send thread kdbio"
  std::string describe() const;
  /// "kdb publisher toTp"
  std::string label() const { return "kdb publisher " + name(); }

protected:
  void onRegisterMsg(Dispatcher &dispatcher) override;
  void init() override;
  void preStartReceive() override;
  void startReceive() override;
  void stopReceive() override;

private:
  struct Table;
  struct Buffer;
  struct Names;
  struct Handoff;
  enum class Phase { Disconnected, Connecting, Checking, Ready };

  // On the node's thread
  void subscribe(Dispatcher &dispatcher);
  std::unique_ptr<Table> tableOf(const std::string &message, const MsgInfo &info);
  /// The columns that q has (the answer of meta, or of (keys; meta) for q's upsert), and the types of the values sent
  /// to them. Throws std::invalid_argument "why".
  void plan(Table &table, const kdb::Object &answer);
  void makeBuffers(Table &table);
  /// The poller: messages from the ring into the buffers
  bool pollRing();
  /// The rows that the tables take without waiting for q: 0 when one has no buffer free
  uint32_t room();
  static void onMessage(void *context, SymbolId symbol, const void *msg);
  /// latest: the message replaces the last one of its symbol, until a buffer takes it
  static void onLatest(void *context, SymbolId symbol, const void *msg);
  /// latest: the symbols changed into free buffers, a row each; true if it closed one
  bool writeLatest(Table &table);
  /// The next buffer of the table, free, as its current one
  Buffer &open(Table &table);
  void writeRow(Table &table, Buffer &buffer, SymbolId symbol, const void *msg);
  /// Sends the buffers that are full, or that waited flushInterval (all with force): true if it sent one
  bool flush(bool force);
  void close(Table &table);
  /// The bytes of the name of a symbol, with q's NUL: its text in the table, its ID without one
  std::string_view symbolName(SymbolId symbol);
  std::string_view symbolOf(const SymbolStore &store, SymbolId symbol);

  // On the thread that sends
  bool send();
  bool drive();
  void lose(const std::string &why);
  /// The timer of the connection: on, but while Ready
  void tick(bool on);
  void release(Buffer &buffer);
  void warnOnce(std::string &last, const std::string &why);

  std::vector<std::unique_ptr<Table>> _tables;
  std::vector<std::string> _configured; // message names of the config, in order
  std::vector<Dispatcher *> _registered;
  std::string _ringName, _ringLocation;
  DisruptorSubscriber _subscriber;
  std::string _function = ".u.upd";
  bool _asTable = false;
  uint32_t _bufferRows = 4096;
  uint32_t _copies = 4;
  util::NanoDuration _flushInterval{0};
  SymbolStore *_store = nullptr;
  uint32_t _symbolNameOffset = 0, _symbolNameSize = 0; // the field name of the store's records
  bool _compress = false;
  util::NanoDuration _reconnect;
  std::chrono::milliseconds _timeout{10'000};

  EngineThread *_io = nullptr;     // the node's
  EngineThread *_sender = nullptr; // the one that sends: sendThread, or the node's
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _flushTimer;
  std::unique_ptr<Names> _names; // of the message's symbols, then those of SymbolIdOf
  std::vector<std::unique_ptr<Names>> _others;
  std::string _lastWarning; // on the node's thread: logged once until another
  bool _stalled = false;    // the last poll found no buffer free
  std::unique_ptr<Handoff> _handoff;

  // The thread that sends
  std::unique_ptr<kdb::Link> _link;
  uint64_t _sendPoller = 0;
  std::shared_ptr<Timer> _ticker;
  Phase _phase = Phase::Disconnected;
  std::chrono::steady_clock::time_point _retryAt{}, _deadline{};
  size_t _checked = 0;    // Checking: the tables whose meta came
  uint64_t _done = 0;     // bytes of the first buffer of the handoff sent
  std::string _lastError; // logged once until another

  alignas(64) std::atomic<bool> _starved{false}; // the node's thread waits for a buffer
  std::atomic<uint64_t> _written{0}, _messages{0}, _dropped{0}, _outOfRange{0}, _disconnections{0}, _stalls{0};
};

/// Publishes the rows of the tables of a q process, as a subscriber of a tickerplant gets them. At each connection it
/// calls a function for each table, (function; `table; syms), .u.sub by default: its answer, (`table; rows) or the
/// rows alone, gives the columns, and its rows are published first (tick.q's .u.sub gives those of a keyed table, a
/// function of the config may give a snapshot). Then q sends the updates, (`upd; `table; rows): a table, or a list of
/// the columns of the answer in their order. Other messages are counted (ignored()).
///
/// Params: address (host:port), user and password (as KdbPublisher's), tables (a map of q's tables to {message, type,
/// symbol, columns, syms}: the message name it publishes, its record type, the column of the names of the symbols, sym
/// by default, the columns of the fields that have another name, {qty: size}, and the symbols to subscribe to, all by
/// default), function (.u.sub), symbols (the type of the symbol table where the symbols are found or added, main by
/// default), unknownSymbols (add, the default: a symbol that the table doesn't have is added; ignore: its row is
/// dropped and counted; fail: the first fails the engine), reconnect (1s), timeout (of the connection, the login and
/// the answers, 10s), receiveBuffer (SO_RCVBUF of the connection in bytes, the system's default).
///
/// The rows are read where they are, in the message that q sent: a column is a vector of q, and each one that fills a
/// field is decoded by a function chosen for its type and the field's, column by column, into the records of up to
/// 1024 rows, which are then published. A null of q (0N, 0n, `, "") leaves the field's default, UndefinedSymbol in a
/// SymbolIdOf; a value that the field can't hold (out of its range, a text too long, a symbol that its table doesn't
/// have) drops the row, counted in dropped(), or in unknownSymbols() for a symbol with unknownSymbols ignore or fail. A
/// table that the function refuses, a column that the config names and q doesn't have, or one that its field can't take
/// fails the start; after a lost connection the node connects again, and a table that changed so gets nothing, logged.
class KdbSubscriberNode : public NodeBase {
public:
  KdbSubscriberNode(Engine &engine, const NodeConfig &config);
  ~KdbSubscriberNode() override;

  /// Rows published: those of the answers, then the updates
  uint64_t received() const { return _received.load(std::memory_order_relaxed); }
  /// Rows not published: a value that its field can't hold, a symbol table full, rows whose columns the record can't
  /// take
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Rows that name a symbol our tables don't have, by their symbol (unknownSymbols: ignore or fail) or a SymbolIdOf
  /// (counted in dropped() with add): not published; with fail, the first fails the engine
  uint64_t unknownSymbols() const { return _unknown.load(std::memory_order_relaxed); }
  /// Messages of q that aren't updates of a table subscribed to: .u.end, another table, a sync call
  uint64_t ignored() const { return _ignored.load(std::memory_order_relaxed); }
  /// Answers of the function: one per table at each connection
  uint64_t answers() const { return _answers.load(std::memory_order_relaxed); }
  /// Connections lost (or refused) since the start
  uint64_t disconnections() const { return _disconnections.load(std::memory_order_relaxed); }
  /// All the tables are subscribed to, and the updates come
  bool streaming() const { return _streaming.load(std::memory_order_acquire); }

  void init() override;
  void preStartPublish() override;
  void startPublish() override;
  void preStopPublish() override;

private:
  struct Source;
  struct Column;
  struct Rows;
  enum class Phase { Disconnected, Connecting, Subscribing, Streaming };

  /// The sync message (function; `table; syms)
  std::string subscription(const Source &source) const;
  /// The columns of an answer, or of an update that is a table: false with why when the record can't take them
  bool bind(Source &source, const kdb::Object &rows, bool named, std::string &why);
  /// Publishes the rows of a table of q, or of a list of its columns (named false), for a source. False with why for
  /// rows whose columns the record can't take: then none is published (dropped()).
  bool publish(Source &source, const kdb::Object &rows, bool named, std::string &why);
  /// The rows of the last chunk not published: counted, logged, and with unknownSymbols fail, the engine fails
  void misfits(const Source &source);
  void answer(Source &source, const kdb::Object &answer);
  void update(const kdb::Object &message);
  bool step();
  void lose(const std::string &why);
  void warnOnce(const std::string &why);

  std::string _function = ".u.sub";
  std::vector<std::unique_ptr<Source>> _sources;
  SymbolStore *_store = nullptr;
  UnknownSymbols _unknownSymbols = UnknownSymbols::Add;
  util::NanoDuration _reconnect;
  std::chrono::milliseconds _timeout{10'000};

  EngineThread *_io = nullptr;
  std::unique_ptr<kdb::Link> _link;
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _ticker;
  Phase _phase = Phase::Disconnected;
  std::chrono::steady_clock::time_point _retryAt{}, _deadline{};
  size_t _answered = 0;         // Subscribing: the sources whose answer came
  std::unique_ptr<Rows> _rows;  // the records of a chunk of rows
  std::vector<Column> _columns; // of the rows being read
  std::string _lastError;       // logged once until another

  std::atomic<uint64_t> _received{0}, _dropped{0}, _ignored{0}, _answers{0}, _disconnections{0}, _unknown{0};
  std::atomic<bool> _streaming{false};
};

} // namespace native::engine
