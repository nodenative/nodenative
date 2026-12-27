#pragma once

#include "Dispatcher.hpp"
#include "Node.hpp"
#include "Symbol.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace native::engine {

class EngineThread;

/// Publishes the symbols of a table as messages, for the nodes that keep them elsewhere: a PgPublisher with `mode:
/// latest` keeps a database table of them, an HttpServer's MsgSubscriber shows them in a browser, a TcpPublisher sends
/// them to another process.
///
///   nodes:
///     - type: SymbolPublisher
///       name: stockChanges
///       thread: symbols                 # its own: it reads the changes of the table and publishes on it
///       params:
///         symbols: equity.Stock         # the table, by its type or the type of a level
///         message: Stocks               # the message name
///
/// The message has the type of the table (its version), and is about the symbol itself: its SymbolId is the symbol's.
/// Each symbol comes when it is added, then again each time more of its levels are filled, the symbols already in the
/// table first (SymbolChanges): the latest message of a symbol has all that is filled. The fields not filled yet are 0,
/// and the arrays are empty: the thread that adds a symbol fills them after the symbol has its ID, so another thread
/// can't read them. Nothing wakes the thread of the node: on a libuv thread a change comes within its `interval` (1 ms
/// by default), on a busy thread at its next round.
class SymbolPublisherNode : public NodeBase {
public:
  SymbolPublisherNode(Engine &engine, const NodeConfig &config);
  ~SymbolPublisherNode() override;

  void init() override;
  void startPublish() override;
  void preStopPublish() override;

  const SymbolStore &store() const { return *_store; }
  const std::string &message() const { return _message; }
  /// Messages published
  uint64_t published() const { return _published.load(std::memory_order_relaxed); }
  /// Times the node fell behind the changes of the table, and read the whole table again
  uint64_t rescans() const { return _rescans.load(std::memory_order_relaxed); }

private:
  bool step();

  SymbolStore *_store = nullptr;
  std::string _message;
  Publisher _publisher;
  EngineThread *_io = nullptr;
  uint64_t _poller = 0;
  bool _polling = false;
  std::unique_ptr<SymbolChanges> _changes;
  std::vector<uint64_t> _record; // the message: the fields of a symbol, its arrays empty
  std::vector<Dim> _dims;        // the descriptors of these empty arrays
  std::atomic<uint64_t> _published{0};
  std::atomic<uint64_t> _rescans{0};
};

/// Adds the symbols of a message name to a table, the reverse of the SymbolPublisher: the symbols of an outside source,
/// e.g. the rows of a database table that a PgSubscriber publishes, or the SymbolPublisher of another table.
///
///   nodes:
///     - type: SymbolSubscriber
///       name: flows
///       params:
///         symbols: risk.Flow            # the table it fills, by its type or the type of a level
///         message: Flows                # the message name, whose type is a level or version of the table's type
///
/// Each message is a symbol: like getIndex() of its struct, it adds the symbol, with its arrays, or fills the levels
/// the symbol didn't fill. A level whose fields are all 0 is not filled, after the identity: the SymbolPublisher writes
/// 0 in the levels a symbol didn't fill, and a level not filled reads as 0. The fields of a symbol are filled once: a
/// message with other values for fields the symbol filled changes nothing, and is counted (dropped()) and logged once
/// per symbol and level. Values that change belong in messages, kept by an LVC node. The SymbolId of the message is
/// not read. A message comes on the thread that publishes it, which adds the symbol: the node needs no thread. The
/// start fails if the message has no publisher, or a type that is not a symbol type of the table's hierarchy.
class SymbolSubscriberNode : public NodeBase {
public:
  SymbolSubscriberNode(Engine &engine, const NodeConfig &config);

  void onRegisterMsg(Dispatcher &dispatcher) override;
  void preStartReceive() override;

  const SymbolStore &store() const { return *_store; }
  const std::string &message() const { return _message; }
  /// Messages received
  uint64_t received() const { return _received.load(std::memory_order_relaxed); }
  /// Messages with other values for fields their symbol filled: they changed nothing
  uint64_t dropped() const { return _dropped.load(std::memory_order_relaxed); }
  /// Messages of a new symbol when the table was full
  uint64_t refused() const { return _refused.load(std::memory_order_relaxed); }

private:
  static void onSymbol(void *context, SymbolId symbol, const void *msg);
  /// The bytes of a message up to its last level with a field that is not 0, at least the identity
  uint32_t filledOf(const void *msg) const;

  SymbolStore *_store = nullptr;
  std::string _message;
  uint32_t _prefix = 0;             // the bytes of a message that the table reads (commonPrefix())
  std::vector<uint32_t> _levelEnds; // the ends of its levels up to the prefix, the identity first
  uint32_t _dimsBegin = UINT32_MAX; // the descriptors of its arrays, not fields
  uint32_t _dimsEnd = UINT32_MAX;
  bool _subscribed = false;
  std::atomic<uint64_t> _received{0};
  std::atomic<uint64_t> _dropped{0};
  std::atomic<uint64_t> _refused{0};
};

} // namespace native::engine
