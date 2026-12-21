#pragma once

#include "Node.hpp"
#include "Registry.hpp"

#include <memory>
#include <string>
#include <vector>

/// An HTTP server in the engine: HTTP/1.1, HTTP/2 and HTTP/3, on threads of its own, with plugins that the config
/// mounts at paths. A plugin type is registered like a node type, and an entry of the config creates a plugin of it.
///
///   - type: HttpServer
///     name: web
///     params:
///       threads: 1                          # event loops, each with its own connections
///       listeners:
///         - http: 0.0.0.0:8080              # HTTP/1.1, and HTTP/2 with prior knowledge (h2c)
///         - https: 0.0.0.0:8443             # HTTP/2 or HTTP/1.1, chosen by ALPN
///           cert: cert.pem
///           key: key.pem
///         - h3: 0.0.0.0:8443                # HTTP/3 over QUIC: the https responses advertise it (Alt-Svc)
///           cert: cert.pem
///           key: key.pem
///       plugins:
///         - type: StaticFile                # the files of a single page application
///           path: /
///           root: ui/dist
///           spa: true
///
/// The plugins run in the order of the config, each for the paths under its path: a plugin that checks the users
/// comes first, StaticFile last. A plugin that sends the response ends the chain; without a response, 404.

namespace native::http {
class ServerPlugin;
class Cluster;
} // namespace native::http

namespace native::engine {

/// A plugin of an HTTP server node, created from an entry of its `plugins` by the factory of its type, in the node's
/// constructor: before the engine starts, so a plugin can register publishers and subscribers with node.engine().
class HttpPlugin {
public:
  virtual ~HttpPlugin() = default;

  /// On each thread of the server, before it listens: adds the plugin's routes to router, which the server mounts at
  /// the plugin's path. A route only runs on this thread. Routes of the router see the paths after the mount path: a
  /// plugin at /api serves /api/users with router.get("/users", ...).
  virtual void setup(http::ServerPlugin &router, size_t thread) = 0;
};

/// The factory NN_REGISTER_HTTP_PLUGIN(T) uses without one: T's constructor with the same arguments
template <typename T> std::unique_ptr<HttpPlugin> createHttpPlugin(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<T>(node, entry);
}

/// Params: listeners (http, https or h3: host:port, cert and key for https and h3), plugins (type, path: / without one,
/// and the plugin's own keys), threads (1), idleTimeout (30s), responseTimeout (60s), maxBodySize (bytes, 1 MiB).
/// It listens from startPublish, when every node receives, and closes in preStopPublish.
class HttpServerNode : public NodeBase {
public:
  HttpServerNode(Engine &engine, const NodeConfig &config);
  ~HttpServerNode() override;

  struct Listener {
    std::string protocol; // http, https or h3
    std::string host;
    int port = 0;
    std::string cert;
    std::string key;
    std::string location; // in the config
  };
  const std::vector<Listener> &listeners() const { return _listeners; }
  size_t threads() const { return _threads; }
  /// The plugin of an entry of `plugins`, by index in the config
  HttpPlugin &plugin(size_t index) const { return *_mounts.at(index).plugin; }
  size_t pluginCount() const { return _mounts.size(); }
  /// Listening, from startPublish to preStopPublish
  bool listening() const { return _cluster != nullptr; }

protected:
  void startPublish() override;
  void preStopPublish() override;

private:
  struct Mount {
    std::string path;
    std::unique_ptr<HttpPlugin> plugin;
  };
  void close();

  std::vector<Listener> _listeners;
  std::vector<Mount> _mounts;
  size_t _threads = 1;
  uint64_t _idleTimeoutSeconds = 30;
  uint64_t _responseTimeoutSeconds = 60;
  size_t _maxBodySize = 1 << 20;
  std::shared_ptr<http::Cluster> _cluster;
};

} // namespace native::engine

/// Registers a plugin type of the HTTP server node, at namespace scope, as the text of T (the type in the config), and
/// the keys of its entry that it reads besides type and path:
///   NN_REGISTER_HTTP_PLUGIN(Hello, "text")    // created with Hello(HttpServerNode &, const ConfigValue &entry)
#define NN_REGISTER_HTTP_PLUGIN(T, ...)                                                                                \
  [[maybe_unused]] static const bool NNI_CAT(nniRegisteredHttpPlugin, __COUNTER__) =                                   \
      (::native::engine::Registry::instance().addHttpPlugin(#T, &::native::engine::createHttpPlugin<T>,                \
                                                            {__VA_ARGS__}),                                            \
       true);
