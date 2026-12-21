#pragma once

#include "../util/LastValueCache.hpp"
#include "DisruptorNode.hpp"

#include <atomic>
#include <deque>
#include <memory>
#include <optional>
#include <vector>

namespace native::engine {

class ConflatedDisruptorNode;

/// The queue of one subscriber of a ConflatedDisruptor node: the keys (message name, symbol) that have a new message
/// for it, each at most once. Owned by the node.
struct ConflatedQueue {
  ConflatedDisruptorNode *node;
  DisruptorSubscriber *subscriber;
  std::unique_ptr<util::Disruptor> keys;
  std::optional<util::Disruptor::Subscriber> reader;
  std::vector<util::Disruptor::Publisher> publishers;  // by thread of the node
  std::unique_ptr<std::atomic<uint8_t>[]> queued;      // by key: its key is in the queue
  std::unique_ptr<uint64_t[]> delivered;               // by key: version of the message last handled
  std::vector<util::LastValueCache::Subscriber> cells; // by message name
  std::vector<uint64_t> buffer;                        // the message being handled
  uint64_t keysPerName = 0;
  std::atomic<bool> removed{false};
};

/// A Disruptor node that conflates: a subscriber gets the latest message of each message name and symbol, and misses
/// the messages that a newer one replaced before it read them. Publishers never wait, however slow a subscriber is.
///
///   nodes:
///     - type: ConflatedDisruptor
///       name: prices
///       params:
///         symbols: main               # the symbol type: the capacity of its table is the number of symbols
///         messages: [Quotes, "/Book.*/"]
///         copies: 2                   # of each message, 1 to 4 (default 2), see util::LastValueCache
///
/// The latest message of each name and symbol is in a cell of a util::LastValueCache. Each subscriber has a queue of
/// keys (name, symbol) and a flag per key: a publisher replaces the message in its cell, then sets the flag of each
/// subscriber of the name, and queues the key only if the flag was not set. So a key is at most once in a queue, and a
/// queue holds every key without filling up. A subscriber's poll() takes a key, clears its flag, and reads the latest
/// message of the cell, unless it already handled that version (a publisher that writes between the clear and the read
/// queues the key again, though the subscriber already read its message). Subscribers are those of a Disruptor node
/// (Engine::addDisruptorSubscriber). Messages of symbols outside the table share one cell per name.
class ConflatedDisruptorNode : public DisruptorNode {
public:
  ConflatedDisruptorNode(Engine &engine, const NodeConfig &config);
  ~ConflatedDisruptorNode() override;
  bool waitsWhenFull() const override { return false; } // it replaces the older message of the symbol
  const char *kindName() const override { return "conflated disruptor"; }

  uint64_t symbols() const { return _symbols; }
  uint32_t copies() const { return _copies; }
  /// "conflated disruptor prices (main, 10000 symbols, 2 copies): messages Quotes; subscribers strategy, risk"
  std::string describe() const override;

protected:
  void subscribeCarried(Dispatcher &dispatcher, Carried &carried) override;
  void startChannels(const std::vector<std::string> &threads, const std::vector<uint32_t> &threadOf) override;

private:
  struct Target {
    ConflatedQueue *queue;
    util::Disruptor::Publisher *publisher; // of the thread of the name, in the queue
  };
  struct Name {
    Carried *carried;
    uint64_t index;
    std::unique_ptr<util::LastValueCache> cells; // symbol and message, by symbol
    std::optional<util::LastValueCache::Publisher> publisher;
    std::vector<Target> targets; // the queues of the subscribers of the name
  };
  static void conflate(void *context, SymbolId symbol, const void *msg);

  std::string _symbolType;
  uint64_t _symbols;
  uint32_t _copies;
  std::deque<Name> _names; // stable: the dispatchers keep pointers to them
  std::deque<ConflatedQueue> _queues;
};

bool conflatedEmpty(const ConflatedQueue &queue);
/// Publishers stop queuing for the subscriber
void conflatedRemove(ConflatedQueue &queue);

} // namespace native::engine
