#pragma once

#include "../util/Disruptor.hpp"
#include "MessageFilter.hpp"
#include "Node.hpp"
#include "RecordText.hpp"
#include "SharedMemory.hpp"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace native::engine {

/// Publishes in this engine the messages of a Disruptor or ConflatedDisruptor node of another instance on the same
/// host, which it reads in the shared memory of that instance (the node has shm: true, see doc/engine/shm.md):
///
///   nodes:
///     - type: ShmSubscriber
///       name: fromMd
///       thread: md-in                   # its own: it reads the ring and publishes on it
///       params:
///         instance: md                  # the other instance (-i md)
///         disruptor: events             # its Disruptor or ConflatedDisruptor node
///         messages: [Quotes, "/Book.*/"]  # optional: some of its message names (default: all)
///         symbols: main                 # optional: the local table where its symbols get local IDs
///         remoteSymbols: main           # optional: its table, of the same type (default: the type of symbols)
///         unknownSymbols: ignore        # optional: a symbol the local table doesn't have: add (default), ignore or
///                                       # fail, see below
///         from: latest                  # optional: or oldest, the messages still in its ring first
///         wait: 10s                     # optional: how long init() waits for the instance (default 0)
///         dir: /dev/shm                 # optional: where its shared memory is (default: this engine's)
///         latency: true                 # optional: from the read of a message to the end of its handlers, see
///                                       # doc/engine/latency.md (default false)
///
/// Its thread reads the ring: with `io: busy` (threads section) without sleeping, on a core of its own; with libuv,
/// every `interval` of the thread when it found nothing.
///
/// In init(), it maps the ring of the instance and registers its message names, which keep their names here, with
/// the types of the registry of this process (any version: messages are converted as from the network). The
/// publishers of the other instance never wait for it: when they lap it, it counts the messages it lost. A
/// ConflatedDisruptor loses none: it publishes the latest message of each name and symbol (a ConflatedReader), all of
/// them first with from: oldest.
///
/// The symbols of the messages are the IDs of the instance. With symbols, a remote ID gets the local ID of the same
/// symbol: the first time it comes, the node adds the new symbols of the remote table to the local one, with their
/// arrays, and keeps the IDs in a vector. Without, messages are published with UndefinedSymbol. With unknownSymbols:
/// ignore, it adds none: a message that names a symbol the local table doesn't have is dropped, and counted
/// (unknownSymbols()); with fail, the first fails the engine (Engine::fail()). Those symbols are looked up once: one
/// added here later is found at the next attach.
///
/// With symbols, the symbol ID fields of the messages, and of the symbols that name other symbols, get local IDs too:
/// each names a table of the instance, of the field's type or the only one of a type derived from it, which the node
/// reads into the local table of that type (or the only one of a type derived from it) as it reads the remote table
/// of the messages' symbols. The symbols of a table are added in their order there, and those that a symbol's
/// identity and arrays name before it; its other fields, which a fill may have set to a later symbol, are filled
/// after it. A message that names a symbol it can't add is dropped, and a symbol's field that names one is
/// UndefinedSymbol (a table the instance doesn't have). Without symbols, the fields keep the IDs of the instance.
///
/// When the instance stops or its process ends, the node waits for it to start again (checks every second), then
/// reads its new ring from the start, and maps its symbols again: their IDs changed.
class ShmSubscriberNode : public NodeBase {
public:
  ShmSubscriberNode(Engine &engine, const NodeConfig &config);
  ~ShmSubscriberNode() override;

  void init() override;
  void startPublish() override;
  void preStopPublish() override;

  /// The message names it publishes
  std::vector<std::string> messages() const;
  /// Messages published
  uint64_t received() const { return _received.load(std::memory_order_relaxed); }
  /// Messages the publishers overwrote before it read them
  uint64_t lost() const { return _lost.load(std::memory_order_relaxed); }
  /// Messages not published: a symbol the local table has no room for, a record that is not valid, arrays above the
  /// capacities
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Messages copied to give their symbol ID fields the local IDs. Those whose fields name only symbols that have the
  /// same ID here as in the instance, and of the local version, are published as they came: a table that only this
  /// node fills gets the instance's IDs.
  uint64_t translated() const { return _translated.load(std::memory_order_relaxed); }
  /// Messages that name a symbol of the instance that the local tables don't have, by their symbol or a symbol ID
  /// field: dropped (unknownSymbols: ignore; fail fails the engine at the first)
  uint64_t unknownSymbols() const { return _unknown.load(std::memory_order_relaxed); }
  /// Times it mapped the instance: 1, and 1 more after each restart of the instance
  uint64_t attaches() const { return _attaches.load(std::memory_order_relaxed); }
  bool attached() const { return _attached.load(std::memory_order_acquire); }

protected:
  /// Reads the messages of the ring, at most a batch: whether there were any (the poller of the node's thread)
  bool step();

private:
  struct Name;
  struct Table;
  struct Map;
  struct Remote;
  /// With symbols, our tables: the one of the messages' symbols, then those that symbol ID fields name
  struct OurTable {
    SymbolStore *store;
    std::unique_ptr<RecordBuffer> key;          // for internRecord()
    std::vector<detail::SymbolIdPlace> places;  // the symbol ID fields of its symbols
    std::vector<uint32_t> tables;               // by field: our table of its symbols, in _tables
    uint32_t identity;                          // the size of the struct of its identity
  };
  /// Our table of a symbol ID field, in _tables. Throws ConfigError if the engine has none.
  uint32_t ourTable(const detail::SymbolIdPlace &place, const std::string &of);
  /// Maps the instance, or says why it can't now (it doesn't run). Throws for what waiting doesn't fix.
  std::string attach(bool first);
  /// The maps of the instance's tables into ours, for the symbol ID fields of our names and of our tables' symbols
  void mapTables(Remote &remote, const std::string &folder);
  void tick();
  void handle(const util::Frame &frame);
  SymbolId localSymbol(SymbolId remote);
  /// Our ID of a symbol of a table of the instance, read into one of ours: the first time, adds the symbols before it
  /// that aren't yet (extend()). fill: fills our copy if the instance filled more of it since (fillMore()).
  SymbolId localOf(Map &map, SymbolId remote, bool fill);
  /// Adds the symbols of a table of the instance up to remote, in its order: UndefinedSymbol if it isn't there, or
  /// while the map adds a symbol before it (a cycle, from shared memory that isn't a SymbolStore's)
  SymbolId extend(Map &map, SymbolId remote);
  /// Adds a symbol of the instance to our table of the map, with our IDs in its symbol ID fields. filled: what it
  /// filled; less after the call if a field names a symbol not added yet, which fillMore() fills later.
  SymbolId add(Map &map, SymbolId remote, uint32_t &filled);
  /// Fills our copy of a symbol of the instance, if it filled more since
  void fillMore(Map &map, SymbolId remote);
  /// The fills that add() left, once no symbol is added
  void fillDeferred();
  /// The slot of a symbol of the instance in map.copy, with our IDs in its symbol ID fields from the byte from on (0
  /// for a new symbol: its arrays too), its struct up to filled. ours: our symbol, the bytes before from.
  const void *translated(Map &map, const std::byte *slot, SymbolId ours, uint32_t from, uint32_t filled);
  static Map &mapAt(Remote &remote, uint32_t map);
  /// What the instance filled of a symbol (SymbolStore::filled()), at most its struct
  uint32_t filledOf(const Table &table, SymbolId remote) const;
  /// A message of an older version, or with symbol ID fields: of our version, with our IDs. The record itself if it is,
  /// else its copy in its converted buffer. nullptr if a field names a symbol we have no ID for.
  const void *converted(Name &local, uint32_t name, const void *record);
  /// converted() for an instance of an older version: the fields that its version has get local IDs, then upgrade()
  const void *convertedOlder(Name &local, uint32_t name, const void *record);
  /// Whether a record is of our layout (or a newer one), and its symbol ID fields name only symbols with the same ID
  /// here (Map::same)
  bool sameIds(const Name &local, uint32_t name, const void *record);
  /// Map::same after its symbols were added or filled more
  static void advanceSame(Map &map);
  /// In Map::Mapped, a symbol of the instance that our table doesn't have (unknownSymbols: ignore or fail)
  static constexpr SymbolId Unknown = UndefinedSymbol - 1;
  /// Our ID of a symbol ID field's value, of the map of the instance's table (NoMap: none): UndefinedSymbol for none or
  /// an Unknown one, which _unknownAt keeps
  SymbolId ourField(Remote &from, uint32_t map, SymbolId remote);
  /// A message that names an Unknown symbol of a map: counted, and with fail, fails the engine
  void unknown(const Map &map, SymbolId remote, const Name &local);

  std::string _instance, _disruptor, _dir, _remoteSymbols;
  std::optional<MessageFilter> _filter; // none: every name
  bool _latest;
  util::NanoDuration _wait;
  SymbolStore *_store = nullptr;
  std::vector<OurTable> _tables; // with symbols: [0] is _store
  std::vector<Name> _names;
  std::unique_ptr<Remote> _remote; // the thread of the node, after the start
  EngineThread *_io = nullptr;
  /// With latency: from the read of a message in the ring to the end of its handlers ("publish")
  util::LatencyReporter *_latency = nullptr;
  uint64_t _poller = 0;
  std::shared_ptr<Timer> _ticker;
  int64_t _nextCheck = 0;   // steady clock, ns
  uint64_t _lostBefore = 0; // by the readers of the instance before the last restart
  uint64_t _lostLogged = 0;
  bool _fullLogged = false;
  UnknownSymbols _unknownSymbols = UnknownSymbols::Add;
  struct UnknownAt {
    const Map *map = nullptr; // nullptr: none
    SymbolId remote = 0;
  };
  UnknownAt _unknownAt; // the Unknown symbol of the instance that converted() found last
  std::atomic<uint64_t> _received{0}, _lost{0}, _dropped{0}, _attaches{0}, _translated{0}, _unknown{0};
  std::atomic<bool> _attached{false};
};

} // namespace native::engine
