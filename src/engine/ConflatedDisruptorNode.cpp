#include "native/engine/ConflatedDisruptorNode.hpp"

#include <algorithm>
#include <stdexcept>

namespace native::engine {

namespace {

// From the NodeConfig: they run before the base classes are constructed
const ConfigValue &conflatedParams(const NodeConfig &node) {
  const ConfigValue &params = node.config["params"];
  if (params.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(params.isNull() ? node.config.location() : params.location(),
                      "a ConflatedDisruptor needs params: symbols and messages");
  }
  for (const std::string &key : params.keys()) {
    if (key != "symbols" && key != "messages" && key != "copies") {
      throw ConfigError(params[key].location(),
                        "unknown key " + key + " in the params of a ConflatedDisruptor: symbols, messages, copies");
    }
  }
  return params;
}

uint64_t symbolCapacity(Engine &engine, const NodeConfig &node) {
  const ConfigValue &symbols = conflatedParams(node).at("symbols");
  const RecordInfo *info = engine.registry().symbol(symbols.asString());
  if (info == nullptr) {
    throw ConfigError(symbols.location(), "unknown symbol type " + symbols.asString());
  }
  uint64_t capacity;
  try {
    capacity = engine.symbolStoreOf(info->id, info->type).capacity();
  } catch (const std::logic_error &e) {
    throw ConfigError(symbols.location(), e.what());
  }
  if (capacity >= (uint64_t(1) << 30)) {
    throw ConfigError(symbols.location(), "a ConflatedDisruptor tracks at most 2^30 symbols");
  }
  return capacity;
}

uint32_t readCopies(const NodeConfig &node) {
  const ConfigValue &copies = conflatedParams(node)["copies"];
  if (copies.isNull()) {
    return 2;
  }
  const uint64_t value = copies.asUnsigned(util::LastValueCache::MaxCopies);
  if (value == 0) {
    throw ConfigError(copies.location(), "copies: from 1 to 4");
  }
  return uint32_t(value);
}

std::string join(const std::vector<std::string> &names) {
  std::string text;
  for (const std::string &name : names) {
    text += (text.empty() ? "" : ", ") + name;
  }
  return text.empty() ? std::string("none") : text;
}

} // namespace

ConflatedDisruptorNode::ConflatedDisruptorNode(Engine &engine, const NodeConfig &config)
    : DisruptorNode(engine, config, MessageFilter::fromConfig(conflatedParams(config).at("messages")), 2),
      _symbolType(conflatedParams(config).at("symbols").asString()), _symbols(symbolCapacity(engine, config)),
      _copies(readCopies(config)) {}

ConflatedDisruptorNode::~ConflatedDisruptorNode() {
  // The queues go before the subscribers that point to them
  for (DisruptorSubscriber *subscriber : subscribers()) {
    subscriber->_conflated = nullptr;
  }
}

std::string ConflatedDisruptorNode::describe() const {
  std::vector<std::string> readers;
  for (const DisruptorSubscriber *subscriber : subscribers()) {
    readers.push_back(subscriber->node()->name());
  }
  return label() + " (" + _symbolType + ", " + std::to_string(_symbols) + " symbols, " + std::to_string(_copies) +
         " copies): messages " + join(messages()) + "; subscribers " + join(readers);
}

void ConflatedDisruptorNode::subscribeCarried(Dispatcher &dispatcher, Carried &carried) {
  Name &entry = _names.emplace_back();
  entry.carried = &carried;
  entry.index = carried.index;
  dispatcher.subscribe(dispatcher.info(), &ConflatedDisruptorNode::conflate, &entry, this);
}

void ConflatedDisruptorNode::startChannels(const std::vector<std::string> &threads,
                                           const std::vector<uint32_t> &threadOf) {
  const uint64_t keysPerName = _symbols + 1; // the last: symbols outside the table
  const uint64_t keys = keysPerName * _names.size();
  if (keys > (uint64_t(1) << 31)) {
    throw std::invalid_argument(label() + ": " + std::to_string(keys) +
                                " keys (message names x symbols), at most 2^31");
  }
  // The cells: a symbol and the message
  for (Name &entry : _names) {
    const Dispatcher &dispatcher = *entry.carried->dispatcher;
    const uint64_t valueSize = sizeof(SymbolId) + requiredSize(dispatcher.info(), dispatcher.capacities().data());
    if (valueSize > (uint64_t(1) << 30)) {
      throw std::invalid_argument(label() + ": message " + dispatcher.name() + " of " + std::to_string(valueSize) +
                                  " bytes, at most 1 GiB");
    }
    entry.cells =
        std::make_unique<util::LastValueCache>(dispatcher.name(), uint32_t(keysPerName), uint32_t(valueSize), _copies);
    const std::string &thread = threads[threadOf[entry.index]];
    entry.publisher = entry.cells->addPublisher(thread.empty() ? "(engine)" : thread);
  }
  // A queue per subscriber, with a publisher for each thread of the names it subscribed to
  uint64_t largest = 0;
  for (const Name &entry : _names) {
    largest = std::max<uint64_t>(largest, entry.cells->valueSize());
  }
  for (DisruptorSubscriber *subscriber : subscribers()) {
    ConflatedQueue &queue = _queues.emplace_back();
    queue.node = this;
    queue.subscriber = subscriber;
    queue.keysPerName = keysPerName;
    queue.queued = std::make_unique<std::atomic<uint8_t>[]>(keys);
    queue.delivered = std::make_unique<uint64_t[]>(keys); // zeroed: version 0 is a cell never published
    queue.buffer.resize(largest / 8 + 1);
    std::vector<uint32_t> used; // threads, by index
    for (const Name &entry : _names) {
      if (subscriber->_byMessage[entry.index].count != 0 &&
          std::ranges::find(used, threadOf[entry.index]) == used.end()) {
        used.push_back(threadOf[entry.index]);
      }
    }
    if (used.empty()) {
      used.push_back(0); // subscribes to nothing: its queue stays empty
    }
    queue.keys = std::make_unique<util::Disruptor>(name() + "/" + subscriber->node()->name(),
                                                   uint32_t(std::max<uint64_t>(keys, 2)), uint32_t(sizeof(uint64_t)));
    std::vector<size_t> publisherOf(threads.size(), 0);
    for (uint32_t thread : used) {
      publisherOf[thread] = queue.publishers.size();
      queue.publishers.push_back(queue.keys->addPublisher(threads[thread].empty() ? "(engine)" : threads[thread]));
    }
    queue.reader.emplace(queue.keys->addSubscriber(subscriber->node()->name()));
    queue.keys->start();
    for (Name &entry : _names) {
      queue.cells.push_back(entry.cells->addSubscriber(subscriber->node()->name()));
      if (subscriber->_byMessage[entry.index].count != 0) {
        entry.targets.push_back({&queue, &queue.publishers[publisherOf[threadOf[entry.index]]]});
      }
    }
    subscriber->_conflated = &queue;
  }
  for (Name &entry : _names) {
    entry.cells->start();
  }
  NN_LOG_INFO(logger(), "{}", describe());
}

void ConflatedDisruptorNode::conflate(void *context, SymbolId symbol, const void *msg) {
  Name &entry = *static_cast<Name *>(context);
  const ConflatedDisruptorNode &node = static_cast<const ConflatedDisruptorNode &>(*entry.carried->node);
  const uint64_t cell = symbol < node._symbols ? symbol : node._symbols;
  // The symbol and the message, in the version of the name with its arrays compacted
  const MsgInfo &info = entry.carried->dispatcher->info();
  uint32_t counts[MaxDims];
  const Dim *dims = dimsOf(info, msg);
  for (uint32_t k = 0; k < info.dims; ++k) {
    counts[k] = dims[k].count;
  }
  const uint64_t size = sizeof(SymbolId) + requiredSize(info, counts);
  thread_local std::vector<uint64_t> buffer;
  if (buffer.size() * 8 < size) [[unlikely]] {
    buffer.resize((size + 7) / 8);
  }
  buffer[0] = symbol;
  convertRecord(info.size, info, msg, buffer.data() + 1);
  entry.publisher->publish(uint32_t(cell), buffer.data(), uint32_t(size));

  // Queue the key for the subscribers that don't have it queued. The exchange pairs with the one of the subscriber:
  // if this one finds the flag set, the subscriber clears it later and reads the message just written.
  const uint64_t key = entry.index << 32 | cell;
  const uint64_t flag = entry.index * (node._symbols + 1) + cell;
  for (const Target &target : entry.targets) {
    if (target.queue->removed.load(std::memory_order_relaxed)) {
      continue;
    }
    if (!target.queue->queued[flag].exchange(1, std::memory_order_acq_rel)) {
      target.publisher->publish(0, &key, sizeof(key)); // never full: each key is queued once at most
    }
  }
  node.wakeReaders();
}

uint32_t DisruptorSubscriber::pollConflated(uint32_t batch) {
  ConflatedQueue &queue = *_conflated;
  return queue.reader->poll(
      [&](const util::Frame &frame) {
        uint64_t key;
        std::memcpy(&key, frame.data, sizeof(key));
        const uint64_t name = key >> 32, cell = key & 0xFFFFFFFF;
        const uint64_t flag = name * queue.keysPerName + cell;
        queue.queued[flag].exchange(0, std::memory_order_acq_rel);
        const auto value =
            queue.cells[name].read(uint32_t(cell), queue.buffer.data(), uint32_t(queue.buffer.size() * 8));
        if (value.version == queue.delivered[flag]) {
          return; // read already when the key was queued before
        }
        queue.delivered[flag] = value.version;
        const SymbolId symbol = queue.buffer[0];
        const void *msg = queue.buffer.data() + 1;
        const Range range = _byMessage[name];
        for (uint32_t i = range.first; i < range.first + range.count; ++i) {
          _targets[i].handler(_targets[i].context, symbol, msg);
        }
      },
      batch);
}

bool conflatedEmpty(const ConflatedQueue &queue) { return queue.reader->empty(); }

void conflatedRemove(ConflatedQueue &queue) {
  queue.removed.store(true, std::memory_order_relaxed);
  queue.reader.reset();
}

} // namespace native::engine
