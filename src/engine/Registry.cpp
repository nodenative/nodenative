#include "native/engine/Registry.hpp"
#include "native/engine/ConflatedDisruptorNode.hpp"
#include "native/engine/DisruptorNode.hpp"
#if NNATIVE_DUCKDB
#include "native/engine/DuckDbNodes.hpp"
#endif
#include "native/engine/HttpServerNode.hpp"
#include "native/engine/KdbNodes.hpp"
#include "native/engine/LatencyMonitorNode.hpp"
#include "native/engine/LvcNode.hpp"
#include "native/engine/MsgPrinterNode.hpp"
#include "native/engine/NetNodes.hpp"
#if NNATIVE_POSTGRESQL
#include "native/engine/PgNodes.hpp"
#endif
#include "native/engine/ShmSubscriberNode.hpp"
#include "native/engine/SymbolNodes.hpp"
#include "native/engine/ThrottleDisruptorNode.hpp"

namespace native::engine {

void addBuiltinTableFormats(Registry &registry); // TableFormats.cpp
void addBuiltinHttpPlugins(Registry &registry);  // HttpPlugins.cpp
#if NNATIVE_DUCKDB
std::unique_ptr<TableDatabase> createDuckDbTables(); // DuckDb.cpp
#endif

Registry &Registry::instance() {
  static Registry registry;
  return registry;
}

Registry::Registry() {
  addSymbol<MainSymbol>();
  addNode("Disruptor", &createNode<DisruptorNode>);
  addNode("LVC", &createNode<LvcNode>);
  addNode("ThrottleDisruptor", &createNode<ThrottleDisruptorNode>);
  addNode("ConflatedDisruptor", &createNode<ConflatedDisruptorNode>);
  addNode("MsgPrinter", &createNode<MsgPrinterNode>);
  addNode("TcpPublisher", &createNode<TcpPublisherNode>);
  addNode("TcpSubscriber", &createNode<TcpSubscriberNode>);
  addNode("UdpPublisher", &createNode<UdpPublisherNode>);
  addNode("UdpSubscriber", &createNode<UdpSubscriberNode>);
  addNode("ShmSubscriber", &createNode<ShmSubscriberNode>);
  addNode("SymbolPublisher", &createNode<SymbolPublisherNode>);
  addNode("SymbolSubscriber", &createNode<SymbolSubscriberNode>);
  addNode("HttpServer", &createNode<HttpServerNode>);
  addNode("LatencyMonitor", &createNode<LatencyMonitorNode>);
  addNode("KdbPublisher", &createNode<KdbPublisherNode>);
  addNode("KdbSubscriber", &createNode<KdbSubscriberNode>);
#if NNATIVE_POSTGRESQL
  addNode("PgPublisher", &createNode<PgPublisherNode>);
  addNode("PgSubscriber", &createNode<PgSubscriberNode>);
#endif
#if NNATIVE_DUCKDB
  addNode("DuckDbPublisher", &createNode<DuckDbPublisherNode>);
#endif
  addMessage<LatencyMsg>();
  addBuiltinTableFormats(*this);
  addBuiltinHttpPlugins(*this);
#if NNATIVE_DUCKDB
  setTableDatabase(&createDuckDbTables);
#endif
}

void Registry::addTableFormat(std::string_view format, TableFormatReader reader, std::vector<std::string> options) {
  for (const TableFormat &known : _tableFormats) {
    if (known.name == format) {
      if (known.reader != reader) {
        _errors.push_back("table format " + std::string(format) + " is registered twice, with two readers");
      }
      return;
    }
  }
  if (reader == nullptr) {
    _errors.push_back("table format " + std::string(format) + " has no reader");
    return;
  }
  _tableFormats.push_back({std::string(format), reader, std::move(options)});
}

void Registry::addHttpPlugin(std::string_view type, HttpPluginFactory factory, std::vector<std::string> options) {
  for (const HttpPluginType &known : _httpPlugins) {
    if (known.name == type) {
      if (known.factory != factory) {
        _errors.push_back("HTTP plugin " + std::string(type) + " is registered twice, with two factories");
      }
      return;
    }
  }
  if (factory == nullptr) {
    _errors.push_back("HTTP plugin " + std::string(type) + " has no factory");
    return;
  }
  _httpPlugins.push_back({std::string(type), factory, std::move(options)});
}

const Registry::HttpPluginType *Registry::httpPlugin(std::string_view type) const {
  for (const HttpPluginType &known : _httpPlugins) {
    if (known.name == type) {
      return &known;
    }
  }
  return nullptr;
}

const Registry::TableFormat *Registry::tableFormat(std::string_view format) const {
  for (const TableFormat &known : _tableFormats) {
    if (known.name == format) {
      return &known;
    }
  }
  return nullptr;
}

const RecordInfo *Registry::exact(const std::vector<RecordInfo> &list, std::string_view type, uint32_t version) {
  for (const RecordInfo &info : list) {
    if (info.type == type && info.version == version) {
      return &info;
    }
  }
  return nullptr;
}

void Registry::add(std::vector<RecordInfo> &list, const RecordInfo &info, const char *kind) {
  for (const RecordInfo &known : list) {
    if (known.id == info.id && known.version == info.version && known.size == info.size &&
        known.elemSize == info.elemSize) {
      return; // the same struct, registered twice
    }
    if (std::string conflict = versionConflict(known, info); !conflict.empty()) {
      _errors.push_back(kind + conflict);
    }
  }
  list.push_back(info);
}

void Registry::addNode(std::string_view type, NodeFactory factory) {
  for (const NodeType &known : _nodes) {
    if (known.type == type) {
      if (known.factory != factory) {
        _errors.push_back("node " + std::string(type) + " is registered twice, with two factories");
      }
      return;
    }
  }
  if (factory == nullptr) {
    _errors.push_back("node " + std::string(type) + " has no factory");
    return;
  }
  _nodes.push_back({std::string(type), factory});
}

NodeFactory Registry::node(std::string_view type) const {
  for (const NodeType &known : _nodes) {
    if (known.type == type) {
      return known.factory;
    }
  }
  return nullptr;
}

const RecordInfo *Registry::newest(const std::vector<RecordInfo> &list, std::string_view type) {
  const RecordInfo *found = nullptr;
  for (const RecordInfo &info : list) {
    if (info.type == type && (found == nullptr || info.version > found->version)) {
      found = &info;
    }
  }
  return found;
}

const RecordInfo *Registry::newest(const std::vector<RecordInfo> &list, TypeId id) {
  const RecordInfo *found = nullptr;
  for (const RecordInfo &info : list) {
    if (info.id == id && (found == nullptr || info.version > found->version)) {
      found = &info;
    }
  }
  return found;
}

} // namespace native::engine
