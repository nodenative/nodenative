#pragma once

#include "../util/Disruptor.hpp"
#include "MessageFilter.hpp"
#include "Node.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

class DisruptorNode;
struct ConflatedQueue;

/// A node's subscriber to a Disruptor node (Engine::addDisruptorSubscriber): it subscribes to some of the message names
/// the Disruptor carries, like a Dispatcher, and poll() calls their handlers on the thread of the node. The others are
/// skipped. Move only: the destructor removes it from the Disruptor, which then doesn't wait for it anymore.
class DisruptorSubscriber {
public:
  DisruptorSubscriber() = default;
  DisruptorSubscriber(DisruptorSubscriber &&other) noexcept;
  DisruptorSubscriber &operator=(DisruptorSubscriber &&other) noexcept;
  ~DisruptorSubscriber() { reset(); }

  /// Calls a method of the node for each message of a name: subscribeMsg<QuoteMsg, StockSym, &Strategy::onQuote>(
  /// "Quotes"), S the symbol type of the messages or NoSymbol (see Engine::registerMsg). T may be an older version than
  /// the message name's. The method may take S::Id instead of the SymbolId. Before the engine starts; the Disruptor
  /// checks the names and the types when it starts, the engine the symbols.
  template <IsMessage T, IsMsgSymbol S, auto Method> void subscribeMsg(std::string_view name) {
    using Node = typename detail::MethodClass<decltype(Method)>::type;
    static_assert(std::derived_from<Node, NodeBase>, "Method must be a method of the node");
    subscribe(
        name, msgInfo<T>(), msgSymbols<S>(),
        [](void *context, SymbolId symbol, const void *msg) {
          (static_cast<Node *>(context)->*Method)(detail::symbolArg<S, T, decltype(Method), Node &>(symbol),
                                                  *static_cast<const T *>(msg));
        },
        static_cast<Node *>(_node));
  }
  /// Calls f(SymbolId, const T &), or f(S::Id, const T &), for each message. f is not copied and must live as long as
  /// the subscriber.
  template <IsMessage T, IsMsgSymbol S, typename F> void subscribeMsg(std::string_view name, F &f) {
    subscribe(
        name, msgInfo<T>(), msgSymbols<S>(),
        [](void *context, SymbolId symbol, const void *msg) {
          (*static_cast<F *>(context))(detail::symbolArg<S, T, F &>(symbol), *static_cast<const T *>(msg));
        },
        &f);
  }
  /// Throws std::logic_error once the Disruptor started, or for a subscriber that was removed
  void
  subscribe(std::string_view name, const MsgInfo &info, MsgSymbols symbols, Dispatcher::Handler handler, void *context);

  /// Takes a batch of up to `batch` messages and calls the handlers of the ones subscribed; returns how many it took.
  /// 0 takes all the pending messages, up to one ring of them so that fast publishers can't keep the caller. After
  /// the engine started, on one thread.
  uint32_t poll(uint32_t batch = 0) {
    if (_conflated != nullptr) {
      return pollConflated(batch);
    }
    return _ring->poll(
        [this](const util::Frame &frame) {
          const Range range = _byMessage[frame.type];
          if (range.count == 0) {
            return;
          }
          SymbolId symbol;
          std::memcpy(&symbol, frame.data, sizeof(symbol));
          const void *msg = static_cast<const std::byte *>(frame.data) + sizeof(SymbolId);
          for (uint32_t i = range.first; i < range.first + range.count; ++i) {
            _targets[i].handler(_targets[i].context, symbol, msg);
          }
        },
        batch);
  }
  bool empty() const;

  /// nullptr once removed, or when the Disruptor node is gone
  DisruptorNode *disruptor() const { return _disruptor; }
  const NodeBase *node() const { return _node; }
  /// Removes the subscriber now
  void reset();

private:
  friend class DisruptorNode;
  friend class ConflatedDisruptorNode;
  DisruptorSubscriber(DisruptorNode *disruptor, NodeBase *node, util::Disruptor::Subscriber ring);
  uint32_t pollConflated(uint32_t batch);

  struct Subscription {
    std::string name;
    const MsgInfo *info;
    Dispatcher::Handler handler;
    void *context;
  };
  struct Target {
    Dispatcher::Handler handler;
    void *context;
  };
  struct Range {
    uint32_t first;
    uint32_t count;
  };

  DisruptorNode *_disruptor = nullptr;
  NodeBase *_node = nullptr;
  std::optional<util::Disruptor::Subscriber> _ring;
  std::vector<Subscription> _subscriptions; // until the start
  std::vector<Range> _byMessage;            // by index of the message in the Disruptor
  std::vector<Target> _targets;
  ConflatedQueue *_conflated = nullptr; // of a ConflatedDisruptor node, owned by it
};

/// What a publisher of a Disruptor node does when it finds the ring full, besides waiting: fullDisruptorReport and
/// fullDisruptorInterval in the params
struct DisruptorFullReport {
  bool enabled = false;
  NanoDuration interval = std::chrono::minutes(10);
};

/// Carries messages between threads in a util::Disruptor: many publishing threads, many subscribing nodes, no lock.
///
///   nodes:
///     - type: Disruptor
///       name: toStrategy
///       params:
///         capacity: 1024                   # slots
///         messages: [Quotes, "/Book.*/"]   # names, or regular expressions between slashes
///         fullDisruptorReport: true        # optional: log when a publisher finds the ring full (default false)
///         fullDisruptorInterval: 10m       # optional: at most one such log per interval (default 10m)
///         shm: true                        # optional: the ring in shared memory (default false), doc/engine/shm.md
///
/// When a message name that matches gets its first publisher (onRegisterMsg), the node subscribes to it: each message
/// published goes into the ring, with its symbol, in the version of the message name and with its arrays compacted.
/// Nodes on other threads get a subscriber with Engine::addDisruptorSubscriber() and subscribe to the names they want.
///
/// When the engine starts (preStartReceive), it fails if no message name matched or no node subscribed. The slot size
/// is that of the largest message, with the capacities of its arrays. Each publishing thread gets a publisher of the
/// ring: with one publishing thread there is no CAS, and with one subscriber too the ring is an SpscRing. A message
/// name must be published from one thread. A publisher waits (spins) while the ring is full. With fullDisruptorReport,
/// it counts the times it found the ring full and, at most once per fullDisruptorInterval, logs a warning with the
/// slowest subscriber, before it waits. Without, the publishers run code that has no report in it: the node subscribes
/// with another function.
///
/// With shm: true (and shm in the config), the ring is in a segment "disruptor.<node>" of the shared memory of the
/// instance, which other processes read without slowing the publishers (util::DisruptorReader): then the node needs
/// no subscriber, and the ring is never an SpscRing.
class DisruptorNode : public NodeBase {
public:
  using FullReport = DisruptorFullReport;
  /// The keys fullDisruptorReport and fullDisruptorInterval of params
  static FullReport readFullReport(const ConfigValue &params);

  DisruptorNode(Engine &engine, const NodeConfig &config);
  ~DisruptorNode() override;

  void onRegisterMsg(Dispatcher &dispatcher) override;
  void preStartReceive() override;

  /// See Engine::addDisruptorSubscriber()
  DisruptorSubscriber addSubscriber(NodeBase &node);

  const MessageFilter &filter() const { return _filter; }
  /// The message names it carries, in the order they were registered
  std::vector<std::string> messages() const;
  const util::Disruptor &ring() const { return _ring; }
  /// The ring (or the cells of a ConflatedDisruptor) is in shared memory
  bool shared() const { return _shm; }
  /// "disruptor toStrategy: messages Quotes, BookUS; publishers feed; subscribers strategy, risk"
  virtual std::string describe() const;
  const FullReport &fullReport() const { return _fullReport; }
  /// With fullDisruptorReport: the times a publisher found the ring full, and the warnings logged
  uint64_t fullCount() const { return _fullCount.load(std::memory_order_relaxed); }
  uint64_t fullReports() const { return _fullReports.load(std::memory_order_relaxed); }
  /// In messages: "disruptor", "throttle disruptor", "conflated disruptor"
  virtual const char *kindName() const { return "disruptor"; }
  /// "conflated disruptor prices"
  std::string label() const { return std::string(kindName()) + " " + name(); }

protected:
  /// For a node that extends the Disruptor (ThrottleDisruptorNode): its own params. shm: its channels are in shared
  /// memory (shared()), which it sets up itself in startChannels()
  DisruptorNode(Engine &engine,
                const NodeConfig &config,
                MessageFilter filter,
                uint32_t capacity,
                FullReport fullReport = {},
                bool shm = false);

  /// A message name it carries
  struct Carried {
    DisruptorNode *node;
    uint32_t index;
    Dispatcher *dispatcher;
    util::Disruptor::Publisher *publisher = nullptr; // of the thread that publishes it, from the start
  };
  /// Whether to carry a name that got its first publisher: by default the names the filter matches. May throw to
  /// refuse a name, which fails the registerMsg() of its publisher.
  virtual bool carries(const Dispatcher &dispatcher) { return _filter.matches(dispatcher.name()); }
  /// Subscribes to a name it carries: by default, each message goes into the ring (forward() with the Carried)
  virtual void subscribeCarried(Dispatcher &dispatcher, Carried &carried) {
    dispatcher.subscribe(dispatcher.info(), MsgSymbols::any(), _fullReport.enabled ? &forward<true> : &forward<false>,
                         &carried, this);
  }
  /// Puts a message into the ring, on the thread of its publisher, and waits while the ring is full; Report: reports
  /// it first (fullDisruptorReport). Ticks: the frame starts with the util::cpuTicks() of the call, before the symbol
  /// (see timeFrames()). context is the Carried. Instantiated for each in DisruptorNode.cpp.
  template <bool Report, bool Ticks = false> static void forward(void *context, SymbolId symbol, const void *msg);
  /// The frames start with 8 bytes of util::cpuTicks(), when the message was published: for a node that reads its ring
  /// itself and measures the latency from the publish (a network publisher), with forward<Report, true>. Before the
  /// start: the slots are 8 bytes larger.
  void timeFrames() { _frameTicks = true; }
  bool timedFrames() const { return _frameTicks; }
  /// At the start, after the checks and with the subscriptions resolved: sets up the ring, its publisher for each of
  /// the threads (threadOf: the thread of each Carried, by index) and starts it
  virtual void startChannels(const std::vector<std::string> &threads, const std::vector<uint32_t> &threadOf);
  /// Whether the start fails without a subscriber (Engine::addDisruptorSubscriber): a node that reads the ring itself
  /// (a network publisher) adds its own util::Disruptor subscriber to ownRing() before the start instead
  virtual bool needsSubscribers() const { return true; }
  /// Whether a publisher waits while the ring is full: then no node may read it on a thread that publishes into it
  virtual bool waitsWhenFull() const { return true; }
  /// The thread of a reader the node has itself (a network publisher), empty if none
  virtual std::string ownReaderThread() const { return {}; }
  util::Disruptor &ownRing() { return _ring; }
  /// 8 bytes of symbol (and 8 of ticks with timeFrames()) and the largest message, with the capacities of its arrays
  uint64_t largestMessage() const;
  const std::deque<Carried> &carried() const { return _carried; }
  const std::vector<DisruptorSubscriber *> &subscribers() const { return _subscribers; }
  /// After a message: the threads of the subscribers that sleep poll soon (a fence and a load while they are awake)
  void wakeReaders() const {
    for (EngineThread *thread : _wake) {
      thread->wake();
    }
  }

private:
  friend class DisruptorSubscriber;
  void resolve(DisruptorSubscriber &subscriber);
  /// A publisher found the ring full: counts it, and logs if the interval passed since the last log
  NN_NOINLINE NN_COLD void reportFull(const Carried &carried);
  void startShared();

  MessageFilter _filter;
  ShmSegment _segment; // with shm: the memory of the ring, destroyed after it
  util::Disruptor _ring;
  std::deque<Carried> _carried;                        // stable: the dispatchers keep pointers to them
  std::vector<util::Disruptor::Publisher> _publishers; // one per publishing thread
  std::vector<DisruptorSubscriber *> _subscribers;     // alive
  /// The threads of the subscribers that sleep (libuv mode), woken after each message, from the start
  std::vector<EngineThread *> _wake;
  FullReport _fullReport;
  // Written by the publishers only when the ring is full, with fullDisruptorReport
  std::atomic<uint64_t> _fullCount{0}, _fullCountReported{0}, _fullReports{0};
  std::atomic<int64_t> _nextFullReport{INT64_MIN}; // steady clock, in ns
  bool _shm = false;
  bool _frameTicks = false;
};

} // namespace native::engine
