#include "native/engine/SymbolNodes.hpp"

#include "NodeParams.hpp"
#include "native/engine/EngineThread.hpp"

#include <array>
#include <cstring>

namespace native::engine {

namespace {

constexpr size_t Batch = 256; // changes published in one step

} // namespace

SymbolPublisherNode::SymbolPublisherNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
  const ConfigValue &params = readParams(config, config.type, {"symbols", "message"});
  if (config.thread.empty()) {
    throw ConfigError(
        config.config.location(),
        "a SymbolPublisher reads the changes of its table on a thread of its own: give the node a thread");
  }
  _store = readSymbols(engine, params);
  if (_store == nullptr) {
    throw ConfigError(params.location(), "SymbolPublisher: symbols is missing, the type of the table it publishes");
  }
  _message = params.at("message").asString();
  _io = engineThread();
  const RecordInfo &info = _store->info();
  // The struct, then arrays of no element: their descriptors are written again after each read() (which zeroes them)
  const std::array<uint32_t, MaxDims> none{};
  const uint64_t size = requiredSize(info, none.data());
  _record.resize(align8(size) / 8);
  initRecord(info, _record.data(), size, none.data());
  _dims.assign(dimsOf(info, _record.data()), dimsOf(info, _record.data()) + info.dims);
}

SymbolPublisherNode::~SymbolPublisherNode() = default;

void SymbolPublisherNode::init() {
  // The capacities of the table: those of a node that publishes the same type with its arrays
  std::vector<uint32_t> capacities;
  for (uint32_t k = 0; k < _store->info().dims; ++k) {
    capacities.push_back(_store->maxDim(k));
  }
  _publisher = engine().registerMsg(*this, _message, _store->info(), MsgSymbols::of(*_store), capacities);
}

void SymbolPublisherNode::startPublish() {
  _changes = std::make_unique<SymbolChanges>(*_store);
  NN_LOG_INFO(logger(), "publishes the symbols of the table {} as {}: {} now", _store->info().type, _message,
              _store->size());
  // Nothing announces a change: libuv threads poll every interval
  _poller = _io->addPoller([this] { return step(); }, true);
  _polling = true;
}

void SymbolPublisherNode::preStopPublish() {
  if (_polling) {
    _io->removePoller(_poller);
    _polling = false;
  }
}

bool SymbolPublisherNode::step() {
  std::array<SymbolChange, Batch> changes;
  const size_t count = _changes->poll(changes);
  const RecordInfo &info = _store->info();
  void *record = _record.data();
  for (size_t i = 0; i < count; ++i) {
    _store->read(changes[i].id, record, info.size);
    if (!_dims.empty()) { // memcpy() takes no null pointer, even for 0 bytes
      std::memcpy(dimsOf(info, record), _dims.data(), _dims.size() * sizeof(Dim));
    }
    if (_publisher.publish(changes[i].id, record) == PublishResult::Ok) {
      _published.fetch_add(1, std::memory_order_relaxed);
    }
  }
  _rescans.store(_changes->rescans(), std::memory_order_relaxed);
  return count != 0;
}

} // namespace native::engine
