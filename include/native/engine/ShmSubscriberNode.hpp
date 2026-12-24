#pragma once

#include "../util/Disruptor.hpp"
#include "MessageFilter.hpp"
#include "Node.hpp"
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
/// arrays, and keeps the IDs in a vector. Without, messages are published with UndefinedSymbol.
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
  /// Times it mapped the instance: 1, and 1 more after each restart of the instance
  uint64_t attaches() const { return _attaches.load(std::memory_order_relaxed); }
  bool attached() const { return _attached.load(std::memory_order_acquire); }

private:
  struct Name;
  struct Remote;
  /// Maps the instance, or says why it can't now (it doesn't run). Throws for what waiting doesn't fix.
  std::string attach(bool first);
  bool step();
  void tick();
  void handle(const util::Frame &frame);
  SymbolId localSymbol(SymbolId remote);
  /// What the instance filled of a symbol (SymbolStore::filled()), at most its struct
  uint32_t filledOf(SymbolId remote) const;
  /// Fills our copy of a symbol the instance mapped partly filled, if it filled more since
  void fillMore(SymbolId remote);

  std::string _instance, _disruptor, _dir, _remoteSymbols;
  std::optional<MessageFilter> _filter; // none: every name
  bool _latest;
  util::NanoDuration _wait;
  SymbolStore *_store = nullptr;
  std::unique_ptr<RecordBuffer> _symbolKey;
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
  std::atomic<uint64_t> _received{0}, _lost{0}, _dropped{0}, _attaches{0};
  std::atomic<bool> _attached{false};
};

} // namespace native::engine
