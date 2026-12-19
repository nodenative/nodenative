#include "native/engine/Engine.hpp"

namespace native::engine {

Engine::Engine(Registry &registry) : _registry(registry) {
  if (!registry.errors().empty()) {
    std::string text = "the registry has conflicts:";
    for (const std::string &error : registry.errors()) {
      text += "\n  " + error;
    }
    throw std::invalid_argument(text);
  }
}

Engine::~Engine() = default;

SymbolStore &Engine::addSymbolTable(std::string_view type, uint64_t capacity, std::span<const uint32_t> maxDims) {
  const RecordInfo *info = _registry.symbol(type);
  if (info == nullptr) {
    throw std::invalid_argument("unknown symbol type " + std::string(type));
  }
  if (maxDims.size() != info->dims) {
    throw std::invalid_argument("symbol type " + std::string(type) + " has " + std::to_string(info->dims) +
                                " arrays, maxDims has " + std::to_string(maxDims.size()) + " values");
  }
  if (findSymbolStore(info->id) != nullptr) {
    throw std::invalid_argument("symbol type " + std::string(type) + " is activated twice");
  }
  _symbols.push_back(std::make_unique<SymbolStore>(*info, capacity, maxDims.data()));
  return *_symbols.back();
}

SymbolStore *Engine::findSymbolStore(TypeId id) {
  for (const std::unique_ptr<SymbolStore> &store : _symbols) {
    if (store->info().id == id) {
      return store.get();
    }
  }
  return nullptr;
}

Dispatcher &Engine::addMessage(std::string_view name, std::string_view type, std::span<const uint32_t> capacities) {
  const RecordInfo *info = _registry.message(type);
  if (info == nullptr) {
    throw std::invalid_argument("message " + std::string(name) + " has an unknown type " + std::string(type));
  }
  auto [it, added] = _messages.try_emplace(std::string(name));
  if (!added) {
    throw std::invalid_argument("message " + std::string(name) + " is added twice");
  }
  try {
    it->second = std::make_unique<Dispatcher>(name, *info, capacities);
  } catch (...) {
    _messages.erase(it);
    throw;
  }
  return *it->second;
}

Dispatcher *Engine::findDispatcher(std::string_view name) {
  const auto it = _messages.find(std::string(name));
  return it == _messages.end() ? nullptr : it->second.get();
}

void Engine::start() {
  for (auto &[name, dispatcher] : _messages) {
    dispatcher->start();
  }
}

} // namespace native::engine
