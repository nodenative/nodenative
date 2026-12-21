#include "native/engine/HttpServerNode.hpp"

#include "NodeParams.hpp"
#include "native/UriTemplate.hpp"
#include "native/http/Cluster.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"
#include "native/log.hpp"

#include <algorithm>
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

/// Lets the requests of a user with one of the roles through: 401 without a user, 403 without the roles
class RoleCheck : public http::ServerPlugin {
public:
  RoleCheck(std::shared_ptr<Loop> loop, std::vector<std::string> roles, std::string challenges)
      : ServerPlugin(std::move(loop)), _roles(std::move(roles)), _challenges(std::move(challenges)),
        _anyUser(std::find(_roles.begin(), _roles.end(), "*") != _roles.end()) {}

  Future<void> execute(std::string_view, std::shared_ptr<http::ServerConnection> connection) override {
    const http::Principal *principal = connection->getRequest().getPrincipal();
    http::ServerResponse &response = connection->getResponse();
    if (principal == nullptr) {
      response.setStatus(401);
      if (!_challenges.empty()) {
        response.setHeader("WWW-Authenticate", _challenges);
      }
      response.end();
    } else if (!_anyUser && std::none_of(_roles.begin(), _roles.end(),
                                         [principal](const std::string &role) { return principal->hasRole(role); })) {
      response.setStatus(403);
      response.end();
    }
    return resolved();
  }

private:
  std::vector<std::string> _roles;
  std::string _challenges;
  bool _anyUser;
};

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
    } else if (key == "clientCa") {
      listener.clientCa = configPath(entry[key]);
    } else if (key == "clientCert") {
      const std::string &mode = entry[key].asString();
      if (mode != "request" && mode != "require") {
        throw ConfigError(entry[key].location(), "clientCert is request or require, not " + mode);
      }
      listener.clientRequired = mode == "require";
    } else {
      throw ConfigError(entry[key].location(),
                        "unknown key " + key + " in a listener: http, https, h3, cert, key, clientCa, clientCert");
    }
  }
  if (listener.protocol.empty()) {
    throw ConfigError(entry.location(), "a listener needs http, https or h3: host:port");
  }
  const bool secure = listener.protocol != "http";
  if (secure && (listener.cert.empty() || listener.key.empty())) {
    throw ConfigError(entry.location(), "a listener of " + listener.protocol + " needs cert and key");
  }
  if (!secure && (!listener.cert.empty() || !listener.key.empty() || !listener.clientCa.empty())) {
    throw ConfigError(entry.location(), "a listener of http has no cert, key or clientCa: use https");
  }
  if (listener.clientRequired && listener.clientCa.empty()) {
    throw ConfigError(entry["clientCert"].location(), "clientCert needs clientCa: the authorities of the clients");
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
      if (key != "type" && key != "path" && key != "roles" &&
          std::find(known->options.begin(), known->options.end(), key) == known->options.end()) {
        std::string list = "type, path, roles";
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
    if (entry.has("roles")) {
      const ConfigValue &roles = entry["roles"];
      if (roles.kind() == ConfigValue::Kind::List) {
        for (size_t r = 0; r < roles.size(); ++r) {
          mount.roles.push_back(roles[r].asString());
        }
      } else {
        mount.roles = HttpUsers::splitRoles(roles.asString());
      }
      if (mount.roles.empty()) {
        throw ConfigError(roles.location(),
                          "roles: the roles of the users that may use the plugin, \"*\" for any user");
      }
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

const HttpUsers &HttpServerNode::users(const ConfigValue &table) {
  const std::string &name = table.asString();
  const auto known = _users.find(name);
  if (known != _users.end()) {
    return *known->second;
  }
  const Table *found = engine().findTable(name);
  if (found == nullptr) {
    throw ConfigError(table.location(), "no table " + name + " of users: add it to tables");
  }
  try {
    return *_users.emplace(name, std::make_unique<HttpUsers>(*found)).first->second;
  } catch (const std::invalid_argument &e) {
    throw ConfigError(table.location(), e.what());
  }
}

HttpUsers::HttpUsers(const Table &table) {
  const int name = table.find("name");
  const int roles = table.find("roles");
  const int password = table.find("password");
  if (name < 0) {
    throw std::invalid_argument("the table " + table.name() + " of users has no column name");
  }
  for (size_t row = 0; row < table.size(); ++row) {
    if (table.null(row, size_t(name))) {
      continue;
    }
    User user;
    user.name = table.toText(row, size_t(name));
    if (roles >= 0 && !table.null(row, size_t(roles))) {
      user.roles = splitRoles(table.toText(row, size_t(roles)));
    }
    if (password >= 0 && !table.null(row, size_t(password))) {
      user.passwordHash = table.toText(row, size_t(password));
    }
    if (!_byName.emplace(user.name, _users.size()).second) {
      throw std::invalid_argument("the table " + table.name() + " has the user " + user.name + " twice");
    }
    _users.push_back(std::move(user));
  }
}

const HttpUsers::User *HttpUsers::find(std::string_view name) const {
  const auto found = _byName.find(name);
  return found == _byName.end() ? nullptr : &_users[found->second];
}

std::vector<std::string> HttpUsers::splitRoles(std::string_view text) {
  std::vector<std::string> roles;
  size_t start = 0;
  while (start < text.size()) {
    const size_t end = std::min(text.find_first_of(", \t", start), text.size());
    if (end > start) {
      roles.emplace_back(text.substr(start, end - start));
    }
    start = end + 1;
  }
  return roles;
}

void HttpServerNode::startPublish() {
  size_t nextThread = 0;  // Cluster sets up the threads one after the other
  std::string challenges; // of the plugins that authenticate, for a 401
  std::vector<std::string> seen;
  for (const Mount &mount : _mounts) {
    std::string challenge = mount.plugin->challenge();
    if (!challenge.empty() && std::find(seen.begin(), seen.end(), challenge) == seen.end()) {
      challenges += (challenges.empty() ? "" : ", ") + challenge;
      seen.push_back(std::move(challenge));
    }
  }
  log::Logger *log = logger();
  std::shared_ptr<http::Cluster> cluster = http::Cluster::Create(
      [this, &nextThread, &challenges, log](std::shared_ptr<http::Server> server) {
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
          if (!mount.roles.empty()) {
            mounted->use(mount.path, std::make_shared<RoleCheck>(server->getLoop(), mount.roles, challenges));
          }
          mounted->use(mount.path, router);
          server->use("/", mounted);
          server->onClose([plugin = mount.plugin.get(), thread, log]() {
            try {
              plugin->close(thread);
            } catch (const std::exception &error) {
              NN_LOG_WARNING(log, "closing a plugin: {}", error.what());
            }
          });
        }
      },
      _threads,
      // The node's thread is the first thread of the server: what plugins do on thread 0 happens on the node's thread
      engineThread() != nullptr ? engineThread()->loop() : nullptr);

  for (const Listener &listener : _listeners) {
    bool ok = false;
    if (listener.protocol == "http") {
      ok = cluster->listen(listener.host, listener.port);
    } else if (listener.protocol == "https") {
      ok = cluster->listenTls(listener.host, listener.port, listener.cert, listener.key,
                              {listener.clientCa, listener.clientRequired});
    } else {
      ok = cluster->listenQuic(listener.host, listener.port, listener.cert, listener.key,
                               {listener.clientCa, listener.clientRequired});
    }
    if (!ok) {
      throw std::runtime_error("cannot listen for " + listener.protocol + " on " + listener.host + ":" +
                               std::to_string(listener.port) + " (" + listener.location + ")");
    }
    NN_LOG_INFO(logger(), "listening for {} on {}:{}", listener.protocol, listener.host, listener.port);
  }
  _cluster = std::move(cluster);
}

void HttpServerNode::init() {
  for (Mount &mount : _mounts) {
    mount.plugin->init();
  }
}

void HttpServerNode::onRegisterMsg(Dispatcher &dispatcher) {
  for (Mount &mount : _mounts) {
    mount.plugin->onRegisterMsg(dispatcher);
  }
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
