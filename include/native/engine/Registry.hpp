#pragma once

#include "Msg.hpp"
#include "Symbol.hpp"
#include "Table.hpp"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace native::engine {

class Engine;
class NodeBase;
struct NodeConfig;
class ConfigValue;
class HttpPlugin;
class HttpServerNode;
/// Creates a plugin of an HTTP server node from its entry of the config: see NN_REGISTER_HTTP_PLUGIN in
/// HttpServerNode.hpp
using HttpPluginFactory = std::unique_ptr<HttpPlugin> (*)(HttpServerNode &node, const ConfigValue &entry);
/// Creates a node of a type: see NN_REGISTER_NODE in Node.hpp
using NodeFactory = std::unique_ptr<NodeBase> (*)(Engine &engine, const NodeConfig &config);

/// The C++ types the engine can create from a config, registered before main() with the NN_REGISTER_* macros. The
/// registry is filled once and only read after.
///
/// Registrations are static objects: in a static library the linker drops object files that nothing references, and
/// their registrations with them. Link such libraries whole ($<LINK_LIBRARY:WHOLE_ARCHIVE,...>).
class Registry {
public:
  static Registry &instance();

  /// Has nodenative's own types: MainSymbol
  Registry();

  /// Several versions of a type may be registered: the engine uses the newest, or the version of the config
  template <IsMessage T> void addMessage() { add(_messages, msgInfo<T>(), "message "); }
  /// Also adds the parents of a derived symbol
  template <IsSymbol T> void addSymbol() {
    if constexpr (HasParentSymbol<T>) {
      addSymbol<ParentSymbol<T>>();
    }
    add(_symbols, symInfo<T>(), "symbol ");
  }
  /// A node type and its factory (NN_REGISTER_NODE)
  void addNode(std::string_view type, NodeFactory factory);

  /// The newest version of a type, nullptr if unknown
  const RecordInfo *message(std::string_view type) const { return newest(_messages, type); }
  const RecordInfo *message(TypeId id) const { return newest(_messages, id); }
  const RecordInfo *symbol(std::string_view type) const { return newest(_symbols, type); }
  const RecordInfo *symbol(TypeId id) const { return newest(_symbols, id); }
  /// A message type, else a symbol type: a message can have the type of a symbol (SymbolPublisher, SymbolSubscriber)
  const RecordInfo *messageOrSymbol(std::string_view type) const {
    const RecordInfo *info = message(type);
    return info != nullptr ? info : symbol(type);
  }
  /// One version of a type, nullptr if unknown
  const RecordInfo *message(std::string_view type, uint32_t version) const { return exact(_messages, type, version); }
  const RecordInfo *symbol(std::string_view type, uint32_t version) const { return exact(_symbols, type, version); }
  /// The factory of a node type, nullptr if unknown
  NodeFactory node(std::string_view type) const;

  /// A format of the tables of the config (Table.hpp): the key that names it in an entry ({name: venues, csv: path}),
  /// its reader, and the other keys of the entry that it reads (NN_REGISTER_TABLE_FORMAT)
  struct TableFormat {
    std::string name;
    TableFormatReader reader;
    std::vector<std::string> options;
  };
  void addTableFormat(std::string_view format, TableFormatReader reader, std::vector<std::string> options = {});
  /// nullptr if unknown
  const TableFormat *tableFormat(std::string_view format) const;
  const std::vector<TableFormat> &tableFormats() const { return _tableFormats; }
  /// Creates the database of the SQL over the tables: DuckDB with -DNNATIVE_DUCKDB=ON, else none (nullptr)
  using TableDatabaseFactory = std::unique_ptr<TableDatabase> (*)();
  void setTableDatabase(TableDatabaseFactory factory) { _tableDatabase = factory; }
  TableDatabaseFactory tableDatabase() const { return _tableDatabase; }

  /// A plugin type of the HTTP server node (HttpServerNode.hpp): its factory, and the keys of its entry that it reads
  /// besides type and path (NN_REGISTER_HTTP_PLUGIN)
  struct HttpPluginType {
    std::string name;
    HttpPluginFactory factory;
    std::vector<std::string> options;
  };
  void addHttpPlugin(std::string_view type, HttpPluginFactory factory, std::vector<std::string> options = {});
  /// nullptr if unknown
  const HttpPluginType *httpPlugin(std::string_view type) const;
  const std::vector<HttpPluginType> &httpPlugins() const { return _httpPlugins; }

  /// Registrations that don't fit together, e.g. two types with one ID. The engine refuses to start with them.
  const std::vector<std::string> &errors() const { return _errors; }

private:
  void add(std::vector<RecordInfo> &list, const RecordInfo &info, const char *kind);
  static const RecordInfo *newest(const std::vector<RecordInfo> &list, std::string_view type);
  static const RecordInfo *newest(const std::vector<RecordInfo> &list, TypeId id);
  static const RecordInfo *exact(const std::vector<RecordInfo> &list, std::string_view type, uint32_t version);

  std::vector<RecordInfo> _messages; // all versions
  std::vector<RecordInfo> _symbols;
  struct NodeType {
    std::string type;
    NodeFactory factory;
  };
  std::vector<NodeType> _nodes;
  std::vector<TableFormat> _tableFormats;
  std::vector<HttpPluginType> _httpPlugins;
  TableDatabaseFactory _tableDatabase = nullptr;
  std::vector<std::string> _errors;
};

} // namespace native::engine

/// Registers a message type, at namespace scope: NN_REGISTER_MSG(BookMsg)
#define NN_REGISTER_MSG(T)                                                                                             \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredMsg, __COUNTER__) =                                          \
      (::native::engine::Registry::instance().addMessage<T>(), true);

/// Registers a symbol type, at namespace scope: NN_REGISTER_SYM(VenueSym)
#define NN_REGISTER_SYM(T)                                                                                             \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredSymbol, __COUNTER__) =                                       \
      (::native::engine::Registry::instance().addSymbol<T>(), true);

/// Registers a format of the tables of the config, at namespace scope: NN_REGISTER_TABLE_FORMAT(xml, &readXml,
/// "root"). The name is the key of a table entry ({name: t, xml: path, root: items}), then the keys it also reads.
#define NN_REGISTER_TABLE_FORMAT(Format, Reader, ...)                                                                  \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredTableFormat, __COUNTER__) =                                  \
      (::native::engine::Registry::instance().addTableFormat(#Format, Reader, {__VA_ARGS__}), true);
