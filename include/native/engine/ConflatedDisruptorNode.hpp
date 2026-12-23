#pragma once

#include "../util/LastValueCache.hpp"
#include "DisruptorNode.hpp"
#include "SharedMemory.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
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
///         shm: true                   # optional: the cells in shared memory (default false), doc/engine/shm.md
///
/// The latest message of each name and symbol is in a cell of a util::LastValueCache. Each subscriber has a queue of
/// keys (name, symbol) and a flag per key: a publisher replaces the message in its cell, then sets the flag of each
/// subscriber of the name, and queues the key only if the flag was not set. So a key is at most once in a queue, and a
/// queue holds every key without filling up. A subscriber's poll() takes a key out, clears its flag, and reads the
/// latest message of the cell, unless it already handled that version (a publisher that writes between the clear and
/// the read queues the key again, though the subscriber already read its message). Across keys, messages may come out
/// of the order they were published in: a key queued earlier gives the latest message of its cell. Subscribers are
/// those of a Disruptor node (Engine::addDisruptorSubscriber). Messages of symbols outside the table share one cell per
/// name.
///
/// With shm: true (and shm in the config), the cells are in a segment "disruptor.<node>" of the shared memory of the
/// instance, with a ring of the keys: a publisher writes the key there after the cell, and never waits for it. Other
/// processes read it with a ConflatedReader, which never writes; the node then needs no subscriber.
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
    std::vector<Target> targets;                      // the queues of the subscribers of the name
    util::Disruptor::Publisher *sharedKeys = nullptr; // shm: of the thread of the name, in the ring of keys
  };
  static void conflate(void *context, SymbolId symbol, const void *msg);
  /// shm: the segment with the cells and the ring of keys, which the publishers of the threads write
  void startShared(const std::vector<std::string> &threads, const std::vector<uint32_t> &threadOf);

  std::string _symbolType;
  uint64_t _symbols;
  uint32_t _copies;
  ShmSegment _segment; // with shm: the memory of the cells and the keys, unmapped after them
  std::unique_ptr<util::Disruptor> _sharedKeys;
  std::vector<util::Disruptor::Publisher> _sharedPublishers; // by thread
  std::deque<Name> _names;                                   // stable: the dispatchers keep pointers to them
  std::deque<ConflatedQueue> _queues;
};

/** Reads a ConflatedDisruptor node of another instance in its shared memory (shm: true), without writing to it: the
 * latest message of each name and symbol that changed. It follows the ring of keys, and reads the cell of each key
 * unless it already read that version. When the publishers lapped it in that ring, it reads every cell again and
 * delivers the ones that changed (scans()): a reader misses older messages, never the latest of a key.
 */
class ConflatedReader {
public:
  static constexpr uint32_t ReadAttempts = 100000; // then the publisher is taken for dead in the middle of a write
  enum class From {
    Snapshot, ///< every cell that has a message first, then the changes
    Latest,   ///< the changes from now
  };

  /// segment: a ShmKind::ConflatedDisruptor segment, which the caller keeps mapped while the reader lives. Throws
  /// std::runtime_error when it is not one.
  ConflatedReader(const ShmSegment &segment, From from);

  uint32_t names() const { return uint32_t(_cells.size()); }
  const ShmMessage &message(uint32_t name) const { return _catalog[name]; }

  /// Calls handler(const util::Frame &) for the cells that changed, up to batch of them (0: one ring): the type is the
  /// index of the message name, the data the SymbolId, then the record in the version of the name. Returns how many
  /// keys and cells it read: 0 when there was nothing to read.
  template <typename F> uint32_t poll(F &&handler, uint32_t batch = 0) {
    const uint32_t limit = batch != 0 ? batch : _slots;
    uint32_t count = 0;
    // A scan: the name and the cell move on together, without a division
    for (; _scanName < _cells.size() && count < limit;) {
      if (changed(_scanName, _scanCell, handler)) {
        ++count;
      }
      if (++_scanCell == _cellsPerName) {
        _scanCell = 0;
        ++_scanName;
      }
    }
    if (count == limit) {
      return count;
    }
    count += _keys->poll(
        [&](const util::Frame &frame) {
          uint64_t key;
          std::memcpy(&key, frame.data, sizeof(key));
          const uint64_t name = key >> 32, cell = key & 0xFFFFFFFF;
          if (frame.size == sizeof(key) && name < _cells.size() && cell < _cellsPerName) {
            changed(uint32_t(name), uint32_t(cell), handler);
          }
        },
        limit - count);
    if (_keys->lost() != _lost) [[unlikely]] {
      _lost = _keys->lost();
      _scanName = 0; // the keys it lost: every cell
      _scanCell = 0;
      ++_scans;
      ++count;
    }
    return count;
  }

  /// Times it read every cell again because the publishers lapped it
  uint64_t scans() const { return _scans; }
  /// Keys the publishers wrote so far
  uint64_t published() const { return _keys->claimed(); }

private:
  template <typename F> bool changed(uint32_t name, uint32_t cell, F &handler) {
    const util::LastValueCache::Subscriber &cells = _readers[name];
    uint64_t &delivered = _delivered[uint64_t(name) * _cellsPerName + cell];
    if (cells.version(cell) == delivered) {
      return false;
    }
    const util::LastValueCache::Value value =
        cells.tryRead(cell, _buffer.data(), uint32_t(_buffer.size() * 8), ReadAttempts);
    if (value.version == 0 || value.version == delivered) {
      return false; // never published, or its publisher died while it wrote
    }
    delivered = value.version;
    handler(util::Frame{name, std::min<uint32_t>(value.size, _catalog[name].valueSize), _buffer.data()});
    return true;
  }

  const ShmMessage *_catalog;
  std::vector<std::unique_ptr<util::LastValueCache>> _cells;
  std::vector<util::LastValueCache::Subscriber> _readers;
  std::optional<util::DisruptorReader> _keys;
  uint32_t _slots;
  uint64_t _cellsPerName, _total;
  uint32_t _scanName = 0, _scanCell = 0; // the next cell of a scan; _scanName == names() when none
  std::vector<uint64_t> _delivered; // by name and cell: the version read last
  std::vector<uint64_t> _buffer;
  uint64_t _lost = 0, _scans = 0;
};

bool conflatedEmpty(const ConflatedQueue &queue);
/// Publishers stop queuing for the subscriber
void conflatedRemove(ConflatedQueue &queue);

} // namespace native::engine
