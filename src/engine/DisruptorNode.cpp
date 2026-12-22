#include "native/engine/DisruptorNode.hpp"
#include "native/engine/ConflatedDisruptorNode.hpp"

#include <algorithm>
#include <stdexcept>

namespace native::engine {

namespace {

const ConfigValue &disruptorParams(const NodeBase &node) {
  const ConfigValue &params = node.params();
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? node.config().location() : params.location(),
                      "a Disruptor needs params: capacity and messages");
  }
  for (const std::string &key : params.keys()) {
    if (key != "capacity" && key != "messages" && key != "fullDisruptorReport" && key != "fullDisruptorInterval" &&
        key != "shm") {
      throw ConfigError(params[key].location(), "unknown key " + key +
                                                    " in the params of a Disruptor: capacity, messages, "
                                                    "fullDisruptorReport, fullDisruptorInterval, shm");
    }
  }
  return params;
}

MessageFilter readFilter(const NodeBase &node) {
  return MessageFilter::fromConfig(disruptorParams(node).at("messages"));
}

uint32_t readCapacity(const NodeBase &node) {
  const ConfigValue &capacity = disruptorParams(node).at("capacity");
  const uint64_t slots = capacity.asUnsigned(uint64_t(1) << 31);
  if (slots < 2) {
    throw ConfigError(capacity.location(), "capacity: at least 2 slots");
  }
  return uint32_t(slots);
}

bool readShm(NodeBase &node) {
  const ConfigValue &shm = disruptorParams(node)["shm"];
  if (shm.isNull() || !shm.asBool()) {
    return false;
  }
  if (node.engine().sharedMemory() == nullptr) {
    throw ConfigError(shm.location(), "disruptor " + node.name() + " is in shared memory: the config needs shm: true");
  }
  return true;
}

std::string threadName(const Dispatcher::Endpoint &endpoint) {
  return endpoint.node == nullptr ? std::string() : endpoint.node->thread();
}

std::string describeThread(const std::string &thread) { return thread.empty() ? "of the engine" : thread; }

} // namespace

// DisruptorSubscriber

DisruptorSubscriber::DisruptorSubscriber(DisruptorNode *disruptor, NodeBase *node, util::Disruptor::Subscriber ring)
    : _disruptor(disruptor), _node(node), _ring(std::move(ring)) {
  _disruptor->_subscribers.push_back(this);
}

DisruptorSubscriber::DisruptorSubscriber(DisruptorSubscriber &&other) noexcept
    : _disruptor(std::exchange(other._disruptor, nullptr)), _node(other._node), _ring(std::move(other._ring)),
      _subscriptions(std::move(other._subscriptions)), _byMessage(std::move(other._byMessage)),
      _targets(std::move(other._targets)), _conflated(std::exchange(other._conflated, nullptr)) {
  other._ring.reset();
  if (_disruptor != nullptr) {
    std::ranges::replace(_disruptor->_subscribers, &other, this);
  }
}

DisruptorSubscriber &DisruptorSubscriber::operator=(DisruptorSubscriber &&other) noexcept {
  if (this != &other) {
    reset();
    _disruptor = std::exchange(other._disruptor, nullptr);
    _node = other._node;
    _ring = std::move(other._ring);
    other._ring.reset();
    _subscriptions = std::move(other._subscriptions);
    _byMessage = std::move(other._byMessage);
    _targets = std::move(other._targets);
    _conflated = std::exchange(other._conflated, nullptr);
    if (_disruptor != nullptr) {
      std::ranges::replace(_disruptor->_subscribers, &other, this);
    }
  }
  return *this;
}

void DisruptorSubscriber::reset() {
  if (_disruptor != nullptr) {
    std::erase(_disruptor->_subscribers, this);
    _disruptor = nullptr;
  }
  _ring.reset(); // removes the subscriber from the ring
  if (_conflated != nullptr) {
    conflatedRemove(*std::exchange(_conflated, nullptr)); // publishers stop queuing for it
  }
}

bool DisruptorSubscriber::empty() const {
  if (_conflated != nullptr) {
    return conflatedEmpty(*_conflated);
  }
  return _ring->empty();
}

void DisruptorSubscriber::subscribe(std::string_view name,
                                    const MsgInfo &info,
                                    Dispatcher::Handler handler,
                                    void *context) {
  if (_disruptor == nullptr) {
    throw std::logic_error("subscribe to " + std::string(name) + " with a removed Disruptor subscriber");
  }
  if (_disruptor->ring().started()) {
    throw std::logic_error("node " + _node->name() + " subscribes to " + std::string(name) + " of disruptor " +
                           _disruptor->name() + " after the start: only in its constructor or init()");
  }
  _subscriptions.push_back({std::string(name), &info, handler, context});
}

// DisruptorNode

DisruptorNode::FullReport DisruptorNode::readFullReport(const ConfigValue &params) {
  FullReport report;
  if (params.has("fullDisruptorReport")) {
    report.enabled = params["fullDisruptorReport"].asBool();
  }
  if (params.has("fullDisruptorInterval")) {
    const ConfigValue &interval = params["fullDisruptorInterval"];
    report.interval = interval.asDuration();
    if (report.interval < NanoDuration::zero()) {
      throw ConfigError(interval.location(), "fullDisruptorInterval: 0 (every time) or more");
    }
  }
  return report;
}

DisruptorNode::DisruptorNode(Engine &engine, const NodeConfig &config)
    : NodeBase(engine, config), _filter(readFilter(*this)), _ring(name(), readCapacity(*this), 1),
      _fullReport(readFullReport(disruptorParams(*this))), _shm(readShm(*this)) {}

DisruptorNode::DisruptorNode(
    Engine &engine, const NodeConfig &config, MessageFilter filter, uint32_t capacity, FullReport fullReport, bool shm)
    : NodeBase(engine, config), _filter(std::move(filter)), _ring(name(), capacity, 1), _fullReport(fullReport),
      _shm(shm) {}

DisruptorNode::~DisruptorNode() {
  // Subscribers that outlive the node can't reach it anymore
  for (DisruptorSubscriber *subscriber : _subscribers) {
    subscriber->_disruptor = nullptr;
    subscriber->_ring.reset();
  }
}

void DisruptorNode::onRegisterMsg(Dispatcher &dispatcher) {
  for (const Carried &carried : _carried) {
    if (carried.dispatcher == &dispatcher) {
      return;
    }
  }
  if (!carries(dispatcher)) {
    return;
  }
  _carried.push_back({this, uint32_t(_carried.size()), &dispatcher});
  subscribeCarried(dispatcher, _carried.back());
  NN_LOG_DEBUG(logger(), "carries {}", dispatcher.name());
}

DisruptorSubscriber DisruptorNode::addSubscriber(NodeBase &node) {
  return DisruptorSubscriber(this, &node, _ring.addSubscriber(node.name()));
}

std::vector<std::string> DisruptorNode::messages() const {
  std::vector<std::string> names;
  for (const Carried &carried : _carried) {
    names.push_back(carried.dispatcher->name());
  }
  return names;
}

std::string DisruptorNode::describe() const {
  const auto join = [](const std::vector<std::string> &names) {
    std::string text;
    for (const std::string &name : names) {
      text += (text.empty() ? "" : ", ") + name;
    }
    return text.empty() ? std::string("none") : text;
  };
  return label() + ": messages " + join(messages()) + "; publishers " + join(_ring.publishers()) + "; subscribers " +
         join(_ring.subscribers());
}

void DisruptorNode::preStartReceive() {
  if (_carried.empty()) {
    throw std::invalid_argument(label() + " carries no message: no message name with a publisher matches " +
                                _filter.describe());
  }
  if (_subscribers.empty() && needsSubscribers() && !_shm) {
    throw std::invalid_argument(label() + " has no subscriber: nodes get one with Engine::addDisruptorSubscriber()");
  }
  // The threads that publish: one per message name
  std::vector<std::string> threads;
  std::vector<uint32_t> threadOf(_carried.size());
  for (const Carried &carried : _carried) {
    const Dispatcher &dispatcher = *carried.dispatcher;
    const std::string thread = threadName(dispatcher.publishers().front());
    for (const Dispatcher::Endpoint &publisher : dispatcher.publishers()) {
      if (threadName(publisher) != thread) {
        throw std::invalid_argument("message " + dispatcher.name() + " is published on the threads " +
                                    describeThread(thread) + " and " + describeThread(threadName(publisher)) + ": " +
                                    label() + " takes a message name from one thread");
      }
    }
    auto it = std::ranges::find(threads, thread);
    if (it == threads.end()) {
      threads.push_back(thread);
      it = threads.end() - 1;
    }
    threadOf[carried.index] = uint32_t(it - threads.begin());
  }
  if (waitsWhenFull()) {
    // A reader on a thread that publishes into the ring would wait for itself once the ring is full
    std::vector<std::pair<std::string, std::string>> readers; // node, thread
    for (const DisruptorSubscriber *subscriber : _subscribers) {
      if (subscriber->node() != nullptr) {
        readers.emplace_back(subscriber->node()->name(), subscriber->node()->thread());
      }
    }
    if (!ownReaderThread().empty()) {
      readers.emplace_back(name(), ownReaderThread());
    }
    for (const auto &[reader, thread] : readers) {
      if (!thread.empty() && std::ranges::find(threads, thread) != threads.end()) {
        throw std::invalid_argument("node " + reader + " reads " + label() + " on thread " + thread +
                                    ", which publishes into it: a full ring would wait for the thread that reads "
                                    "it. Put the reader on another thread, or use a ConflatedDisruptor node");
      }
    }
  }
  for (DisruptorSubscriber *subscriber : _subscribers) {
    resolve(*subscriber);
    EngineThread *thread = subscriber->node() != nullptr ? subscriber->node()->engineThread() : nullptr;
    if (thread != nullptr && thread->options().mode == ThreadMode::Libuv &&
        std::ranges::find(_wake, thread) == _wake.end()) {
      _wake.push_back(thread);
    }
  }
  startChannels(threads, threadOf);
}

uint64_t DisruptorNode::largestMessage() const {
  uint64_t largest = 0;
  for (const Carried &carried : _carried) {
    const Dispatcher &dispatcher = *carried.dispatcher;
    largest = std::max(largest, (_frameTicks ? 8 : 0) + sizeof(SymbolId) +
                                    requiredSize(dispatcher.info(), dispatcher.capacities().data()));
  }
  if (largest > (uint64_t(1) << 30)) {
    throw std::invalid_argument(label() + ": a message of " + std::to_string(largest) + " bytes, at most 1 GiB");
  }
  return largest;
}

void DisruptorNode::startChannels(const std::vector<std::string> &threads, const std::vector<uint32_t> &threadOf) {
  _ring.setSlotSize(uint32_t(largestMessage()));
  for (const std::string &thread : threads) {
    _publishers.push_back(_ring.addPublisher(thread.empty() ? "(engine)" : thread));
  }
  if (_shm) {
    startShared();
  } else {
    _ring.start();
  }
  for (Carried &carried : _carried) {
    carried.publisher = &_publishers[threadOf[carried.index]];
  }
  NN_LOG_INFO(logger(), "{}, {} slots of {} bytes{}{}", describe(), _ring.slots(), _ring.slotSize(),
              _ring.usesSpsc() ? ", as an SPSC ring" : (_ring.usesCas() ? ", publishers with CAS" : ""),
              _shm ? ", in shared memory" : "");
}

void DisruptorNode::startShared() {
  // The message names, then the ring
  const uint64_t catalog = _carried.size() * sizeof(ShmMessage);
  const uint64_t ringOffset = (catalog + util::CacheLineSize - 1) / util::CacheLineSize * util::CacheLineSize;
  _segment = engine().sharedMemory()->create(SharedMemory::fileName({"disruptor", name()}), ShmKind::Disruptor,
                                             ringOffset + _ring.memoryBytes());
  ShmHeader &header = _segment.header();
  ShmHeader::setText(header.node, sizeof(header.node), name());
  ShmHeader::setText(header.name, sizeof(header.name), name());
  auto *messages = static_cast<ShmMessage *>(_segment.payload());
  for (const Carried &carried : _carried) {
    const Dispatcher &dispatcher = *carried.dispatcher;
    messages[carried.index].set(dispatcher.name(), dispatcher.info(), dispatcher.capacities().data());
  }
  header.params[0] = _ring.slots();
  header.params[1] = _ring.slotSize();
  header.params[2] = _ring.stride();
  header.params[3] = _carried.size();
  header.params[4] = ringOffset;
  _ring.start(static_cast<std::byte *>(_segment.payload()) + ringOffset);
  _segment.ready();
}

void DisruptorNode::resolve(DisruptorSubscriber &subscriber) {
  std::vector<std::vector<DisruptorSubscriber::Target>> byMessage(_carried.size());
  for (const DisruptorSubscriber::Subscription &subscription : subscriber._subscriptions) {
    auto it = std::ranges::find_if(
        _carried, [&](const Carried &carried) { return carried.dispatcher->name() == subscription.name; });
    const std::string who = "node " + subscriber._node->name();
    if (it == _carried.end()) {
      std::string carried;
      for (const std::string &message : messages()) {
        carried += (carried.empty() ? "" : ", ") + message;
      }
      throw std::invalid_argument(who + " subscribes to " + subscription.name + ", which disruptor " + name() +
                                  " doesn't carry: it carries " + carried);
    }
    const MsgInfo &main = it->dispatcher->info();
    if (subscription.info->id != main.id) {
      throw std::invalid_argument(who + " subscribes to " + subscription.name + " as " +
                                  std::string(subscription.info->type) + ", but it is " + std::string(main.type));
    }
    if (subscription.info->version > main.version) {
      throw std::invalid_argument(who + " uses " + describeRecord(*subscription.info) + ", newer than message " +
                                  subscription.name + ", " + describeRecord(main));
    }
    byMessage[it->index].push_back({subscription.handler, subscription.context});
  }
  subscriber._byMessage.clear();
  subscriber._targets.clear();
  for (const auto &targets : byMessage) {
    subscriber._byMessage.push_back({uint32_t(subscriber._targets.size()), uint32_t(targets.size())});
    subscriber._targets.insert(subscriber._targets.end(), targets.begin(), targets.end());
  }
  subscriber._subscriptions.clear();
  subscriber._subscriptions.shrink_to_fit();
}

template <bool Report, bool Ticks> void DisruptorNode::forward(void *context, SymbolId symbol, const void *msg) {
  [[maybe_unused]] uint64_t start = 0;
  if constexpr (Ticks) {
    start = util::cpuTicks();
  }
  const Carried &carried = *static_cast<const Carried *>(context);
  const MsgInfo &info = carried.dispatcher->info();
  // The record in the version of the message name, its arrays compacted
  uint32_t counts[MaxDims];
  const Dim *dims = dimsOf(info, msg);
  for (uint32_t k = 0; k < info.dims; ++k) {
    counts[k] = dims[k].count;
  }
  constexpr uint32_t Head = Ticks ? sizeof(uint64_t) + sizeof(SymbolId) : sizeof(SymbolId);
  const auto size = uint32_t(Head + requiredSize(info, counts));
  util::Disruptor::Publisher &publisher = *carried.publisher;
  void *frame = publisher.tryClaim(carried.index, size);
  if (frame == nullptr) [[unlikely]] {
    if constexpr (Report) {
      carried.node->reportFull(carried);
    }
    frame = publisher.claim(carried.index, size);
  }
  auto *bytes = static_cast<std::byte *>(frame);
  if constexpr (Ticks) {
    std::memcpy(bytes, &start, sizeof(start));
    bytes += sizeof(start);
  }
  std::memcpy(bytes, &symbol, sizeof(symbol));
  convertRecord(info.size, info, msg, bytes + sizeof(SymbolId));
  publisher.commit();
  carried.node->wakeReaders();
}

template void DisruptorNode::forward<false, false>(void *, SymbolId, const void *);
template void DisruptorNode::forward<true, false>(void *, SymbolId, const void *);
template void DisruptorNode::forward<false, true>(void *, SymbolId, const void *);
template void DisruptorNode::forward<true, true>(void *, SymbolId, const void *);

void DisruptorNode::reportFull(const Carried &carried) {
  const uint64_t count = _fullCount.fetch_add(1, std::memory_order_relaxed) + 1;
  const int64_t now =
      std::chrono::duration_cast<NanoDuration>(std::chrono::steady_clock::now().time_since_epoch()).count();
  int64_t next = _nextFullReport.load(std::memory_order_relaxed);
  // One publisher logs, the others of the same interval only count
  if (now < next ||
      !_nextFullReport.compare_exchange_strong(next, now + _fullReport.interval.count(), std::memory_order_relaxed)) {
    return;
  }
  const uint64_t since = count - _fullCountReported.exchange(count, std::memory_order_relaxed);
  _fullReports.fetch_add(1, std::memory_order_relaxed);
  NN_LOG_WARNING(logger(), "{} is full: message {} waits for subscriber {}; full {} times since the last report",
                 label(), carried.dispatcher->name(), _ring.slowestSubscriber(), since);
}

DisruptorSubscriber Engine::addDisruptorSubscriber(NodeBase *node, std::string_view disruptor) {
  if (node == nullptr) {
    throw std::invalid_argument("addDisruptorSubscriber needs the node that subscribes");
  }
  if (_dispatchersStarted) {
    throw std::logic_error("node " + node->name() + " adds a subscriber of disruptor " + std::string(disruptor) +
                           " after the start: only in its constructor or init()");
  }
  NodeBase *found = findNode(disruptor);
  auto *target = dynamic_cast<DisruptorNode *>(found);
  if (target == nullptr) {
    throw std::logic_error("node " + node->name() + " asks for disruptor " + std::string(disruptor) +
                           (found != nullptr ? ", a node of type " + found->type()
                                             : ", which is no node: ask in init() if it comes later in the config"));
  }
  return target->addSubscriber(*node);
}

} // namespace native::engine
