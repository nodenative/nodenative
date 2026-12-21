#include "native/engine/HttpServerNode.hpp"

#include "NodeParams.hpp"
#include "native/UriTemplate.hpp"
#include "native/http/Cluster.hpp"
#include "native/http/Server.hpp"
#include "native/log.hpp"

#include <charconv>
#include <stdexcept>

namespace native::engine {

namespace {

/// "host:port", "[::1]:port" or ":port" (every address)
void readAddress(const ConfigValue &value, HttpServerNode::Listener &listener) {
  const std::string &text = value.asString();
  const size_t colon = text.rfind(':');
  if (colon == std::string::npos) {
    throw ConfigError(value.location(), "expected host:port, found " + text);
  }
  std::string host = text.substr(0, colon);
  if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
    host = host.substr(1, host.size() - 2);
  }
  const std::string_view port = std::string_view(text).substr(colon + 1);
  int number = 0;
  const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), number);
  if (error != std::errc() || end != port.data() + port.size() || number <= 0 || number > 65535) {
    throw ConfigError(value.location(), "expected a port from 1 to 65535 in " + text);
  }
  listener.host = host.empty() ? "0.0.0.0" : host;
  listener.port = number;
}

HttpServerNode::Listener readListener(const ConfigValue &entry) {
  if (entry.kind() != ConfigValue::Kind::Map) {
    throw ConfigError(entry.location(), "a listener is a map: {http: host:port}, {https: host:port, cert, key} or "
                                        "{h3: host:port, cert, key}");
  }
  HttpServerNode::Listener listener;
  listener.location = entry.location();
  for (const std::string &key : entry.keys()) {
    if (key == "http" || key == "https" || key == "h3") {
      if (!listener.protocol.empty()) {
        throw ConfigError(entry[key].location(), "a listener has one protocol: http, https or h3");
      }
      listener.protocol = key;
      readAddress(entry[key], listener);
    } else if (key == "cert") {
      listener.cert = configPath(entry[key]);
    } else if (key == "key") {
      listener.key = configPath(entry[key]);
    } else {
      throw ConfigError(entry[key].location(), "unknown key " + key + " in a listener: http, https, h3, cert, key");
    }
  }
  if (listener.protocol.empty()) {
    throw ConfigError(entry.location(), "a listener needs http, https or h3: host:port");
  }
  const bool secure = listener.protocol != "http";
  if (secure && (listener.cert.empty() || listener.key.empty())) {
    throw ConfigError(entry.location(), "a listener of " + listener.protocol + " needs cert and key");
  }
  if (!secure && (!listener.cert.empty() || !listener.key.empty())) {
    throw ConfigError(entry.location(), "a listener of http has no cert or key: use https");
  }
  return listener;
}

uint64_t readSeconds(const ConfigValue &params, std::string_view key, uint64_t otherwise) {
  const util::NanoDuration value = readInterval(params, key, std::chrono::seconds(otherwise));
  // The server counts in seconds: round up
  return uint64_t((value.count() + 999'999'999) / 1'000'000'000);
}

} // namespace

HttpServerNode::HttpServerNode(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
  const ConfigValue &params = readParams(
      config, "HttpServer", {"listeners", "plugins", "threads", "idleTimeout", "responseTimeout", "maxBodySize"});
  if (params.has("threads")) {
    _threads = size_t(params["threads"].asUnsigned(1024));
    if (_threads == 0) {
      throw ConfigError(params["threads"].location(), "threads must be at least 1");
    }
  }
  _idleTimeoutSeconds = readSeconds(params, "idleTimeout", _idleTimeoutSeconds);
  _responseTimeoutSeconds = readSeconds(params, "responseTimeout", _responseTimeoutSeconds);
  if (params.has("maxBodySize")) {
    _maxBodySize = size_t(params["maxBodySize"].asUnsigned());
  }

  const ConfigValue &listeners = params["listeners"];
  if (listeners.kind() != ConfigValue::Kind::List || listeners.size() == 0) {
    throw ConfigError(listeners.isNull() ? params.location() : listeners.location(),
                      "an HttpServer needs listeners: a list of {http: host:port}, {https: ...} or {h3: ...}");
  }
  for (size_t i = 0; i < listeners.size(); ++i) {
    _listeners.push_back(readListener(listeners[i]));
  }

  const ConfigValue &plugins = params["plugins"];
  if (!plugins.isNull() && plugins.kind() != ConfigValue::Kind::List) {
    throw ConfigError(plugins.location(), "plugins is a list of {type, path, ...}");
  }
  for (size_t i = 0; i < plugins.size(); ++i) {
    const ConfigValue &entry = plugins[i];
    if (entry.kind() != ConfigValue::Kind::Map || !entry.has("type")) {
      throw ConfigError(entry.location(), "a plugin is a map with its type: {type: StaticFile, path: /, ...}");
    }
    const std::string &type = entry["type"].asString();
    const Registry::HttpPluginType *known = engine.registry().httpPlugin(type);
    if (known == nullptr) {
      std::string list;
      for (const Registry::HttpPluginType &other : engine.registry().httpPlugins()) {
        list += (list.empty() ? "" : ", ") + other.name;
      }
      throw ConfigError(entry["type"].location(), "unknown HTTP plugin " + type + ": " + list);
    }
    for (const std::string &key : entry.keys()) {
      if (key != "type" && key != "path" &&
          std::find(known->options.begin(), known->options.end(), key) == known->options.end()) {
        std::string list = "type, path";
        for (const std::string &option : known->options) {
          list += ", " + option;
        }
        throw ConfigError(entry[key].location(), "unknown key " + key + " in a plugin " + type + ": " + list);
      }
    }
    Mount mount;
    mount.path = entry.has("path") ? entry["path"].asString() : "/";
    if (mount.path.empty() || mount.path.front() != '/') {
      throw ConfigError(entry["path"].location(), "the path of a plugin starts with '/'");
    }
    try {
      const UriTemplate check(mount.path);
      mount.plugin = known->factory(*this, entry);
    } catch (const ConfigError &) {
      throw;
    } catch (const std::exception &e) {
      throw ConfigError(entry.location(), "plugin " + type + ": " + e.what());
    }
    _mounts.push_back(std::move(mount));
  }
}

HttpServerNode::~HttpServerNode() { close(); }

void HttpServerNode::startPublish() {
  size_t nextThread = 0; // Cluster sets up the threads one after the other
  log::Logger *log = logger();
  std::shared_ptr<http::Cluster> cluster = http::Cluster::Create(
      [this, &nextThread, log](std::shared_ptr<http::Server> server) {
        const size_t thread = nextThread++;
        server->setIdleConnectionTimeout(_idleTimeoutSeconds);
        server->setResponseTimeout(_responseTimeoutSeconds);
        server->setMaxBodySize(_maxBodySize);
        server->onError([log](const Error &error) { NN_LOG_WARNING(log, "{}", error.str()); });
        for (Mount &mount : _mounts) {
          std::shared_ptr<http::ServerPlugin> router = std::make_shared<http::ServerPlugin>(server->getLoop());
          mount.plugin->setup(*router, thread);
          // Every plugin at "/" of the server, so that they run in the order of the config, each under its path
          std::shared_ptr<http::ServerPlugin> mounted = std::make_shared<http::ServerPlugin>(server->getLoop());
          mounted->use(mount.path, router);
          server->use("/", mounted);
        }
      },
      _threads);

  for (const Listener &listener : _listeners) {
    bool ok = false;
    if (listener.protocol == "http") {
      ok = cluster->listen(listener.host, listener.port);
    } else if (listener.protocol == "https") {
      ok = cluster->listenTls(listener.host, listener.port, listener.cert, listener.key);
    } else {
      ok = cluster->listenQuic(listener.host, listener.port, listener.cert, listener.key);
    }
    if (!ok) {
      throw std::runtime_error("cannot listen for " + listener.protocol + " on " + listener.host + ":" +
                               std::to_string(listener.port) + " (" + listener.location + ")");
    }
    NN_LOG_INFO(logger(), "listening for {} on {}:{}", listener.protocol, listener.host, listener.port);
  }
  _cluster = std::move(cluster);
}

void HttpServerNode::preStopPublish() { close(); }

void HttpServerNode::close() {
  if (_cluster) {
    _cluster->close();
    _cluster->wait();
    _cluster.reset();
  }
}

} // namespace native::engine
