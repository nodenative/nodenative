#include "native/http/ServerPlugin.hpp"
#include "native/UriTemplateValue.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"

#include <llhttp.h>

#include <stdexcept>

namespace native {
namespace http {

namespace {
/// The path a route gets: what follows its matched part, from the '/' that ends it if it does ("/api/" on "/api/x")
std::string_view restOf(std::string_view iUriPath, size_t iLength) {
  iLength = std::min(iLength, iUriPath.size());
  if (iLength > 0 && iUriPath[iLength - 1] == '/') {
    --iLength;
  }
  std::string_view rest = iUriPath.substr(iLength);
  return rest.empty() ? std::string_view("/") : rest;
}

template <typename T> bool removeFrom(std::vector<std::shared_ptr<T>> &ioRoutes, const auto &iPredicate) {
  return std::erase_if(ioRoutes, iPredicate) > 0;
}
} // namespace

/// The routes left when one did not finish at once
struct ServerPlugin::PendingRoutes {
  std::string path;
  std::vector<CallbackMatches::Entry> entries;
  size_t next = 0;
};

Future<void> PluginData::execute(std::string_view iUriPath, std::shared_ptr<ServerConnection> iTransaction) {
  return plugin->execute(iUriPath, iTransaction);
}

Future<void> CallbackData::execute(std::string_view, std::shared_ptr<ServerConnection> iTransaction) {
  return callback(iTransaction);
}

ServerPlugin::ServerPlugin(std::shared_ptr<Loop> iLoop) : _loop(iLoop) {}

std::shared_ptr<ServerPlugin> ServerPlugin::getInstance() { return shared_from_this(); }

Future<void> ServerPlugin::resolved() {
  if (!_resolved) {
    _resolved.emplace(Promise<void>::Resolve(_loop));
  }
  return *_resolved;
}

template <typename T>
void ServerPlugin::addMatches(const std::vector<std::shared_ptr<T>> &iRoutes,
                              std::string_view iUriPath,
                              CallbackMatches &oMatches) {
  for (const std::shared_ptr<T> &route : iRoutes) {
    size_t length;
    if (route->matchUri(iUriPath, length)) {
      oMatches.add(length, route);
    }
  }
}

const CallbackMatches::Entry *ServerPlugin::runRoutes(const CallbackMatches::Entry *iBegin,
                                                      const CallbackMatches::Entry *iEnd,
                                                      std::string_view iUriPath,
                                                      const std::shared_ptr<ServerConnection> &iConnection,
                                                      std::optional<Future<void>> &ioResult) {
  ServerRequest &request = iConnection->getRequest();
  for (const CallbackMatches::Entry *it = iBegin; it != iEnd; ++it) {
    if (ioResult) {
      const std::shared_ptr<FutureShared<void>> previous = ioResult->getFutureShared();
      if (!previous->isReady()) {
        return it;
      }
      if (previous->getError() != nullptr) {
        return iEnd;
      }
    }
    if (iConnection->getResponse().isSent()) {
      return iEnd;
    }
    const CallbackDataBase &route = *it->callback;
    size_t length;
    route.uri.match(iUriPath, route.end, length, &request.getUriTemplateValues());
    ioResult = it->callback->execute(restOf(iUriPath, it->length), iConnection);
  }
  return iEnd;
}

Future<void> ServerPlugin::continueRoutes(Future<void> iPrevious,
                                          std::shared_ptr<PendingRoutes> iPending,
                                          std::shared_ptr<ServerConnection> iConnection) {
  return iPrevious.then([iPending, iConnection]() -> Future<void> {
    std::optional<Future<void>> result;
    const CallbackMatches::Entry *begin = iPending->entries.data() + iPending->next;
    const CallbackMatches::Entry *end = iPending->entries.data() + iPending->entries.size();
    const CallbackMatches::Entry *stopped = runRoutes(begin, end, iPending->path, iConnection, result);
    if (stopped != end) {
      iPending->next = size_t(stopped - iPending->entries.data());
      return continueRoutes(std::move(*result), iPending, iConnection);
    }
    return result ? std::move(*result) : Promise<void>::Resolve(iConnection->_server->_loop);
  });
}

Future<void> ServerPlugin::execute(std::string_view iUriPath, std::shared_ptr<ServerConnection> iTransaction) {
  CallbackMatches matches;
  addMatches(_plugins, iUriPath, matches);
  addMatches(_use, iUriPath, matches);
  const unsigned method = iTransaction->getRequest().getMethod();
  if (method < _byMethod.size()) {
    addMatches(_byMethod[method], iUriPath, matches);
  }

  std::optional<Future<void>> result;
  const CallbackMatches::Entry *stopped = runRoutes(matches.begin(), matches.end(), iUriPath, iTransaction, result);
  if (stopped != matches.end()) {
    std::shared_ptr<PendingRoutes> pending = std::make_shared<PendingRoutes>();
    pending->path = iUriPath;
    pending->entries.assign(stopped, matches.end());
    return continueRoutes(std::move(*result), std::move(pending), std::move(iTransaction));
  }
  return result ? std::move(*result) : resolved();
}

std::shared_ptr<PluginData> ServerPlugin::addPlugin(const std::string &iUri, std::shared_ptr<ServerPlugin> iPlugin) {
  std::shared_ptr<PluginData> plugin = std::make_shared<PluginData>(iUri, iPlugin);
  _plugins.push_back(plugin);
  return plugin;
}

bool ServerPlugin::removePlugin(std::shared_ptr<PluginData> iPlugin) {
  return removeFrom(_plugins, [&](const std::shared_ptr<PluginData> &plugin) { return plugin == iPlugin; });
}

bool ServerPlugin::removePlugin(std::shared_ptr<ServerPlugin> iPlugin) {
  return removeFrom(_plugins, [&](const std::shared_ptr<PluginData> &plugin) { return plugin->plugin == iPlugin; });
}

std::shared_ptr<CallbackData>
ServerPlugin::addMethodSync(const std::string &iMethod,
                            const std::string &iUri,
                            std::function<void(std::shared_ptr<ServerConnection>)> iCallback) {
  // This instance keeps the callback
  return addMethod(iMethod, iUri, [iCallback, this](std::shared_ptr<ServerConnection> iTransaction) -> Future<void> {
    iCallback(iTransaction);
    return resolved();
  });
}

std::shared_ptr<CallbackData>
ServerPlugin::addMethod(const std::string &iMethod,
                        const std::string &iUri,
                        std::function<Future<void>(std::shared_ptr<ServerConnection>)> iCallback) {
  Routes *routes = &_use;
  if (!iMethod.empty()) {
    int method = 0;
    while (method < HTTP_ALL_METHOD_COUNT && iMethod != llhttp_method_name(static_cast<llhttp_method_t>(method))) {
      ++method;
    }
    if (method == HTTP_ALL_METHOD_COUNT) {
      throw std::invalid_argument("unknown HTTP method " + iMethod);
    }
    if (_byMethod.size() <= size_t(method)) {
      _byMethod.resize(size_t(method) + 1);
    }
    routes = &_byMethod[size_t(method)];
  }

  std::shared_ptr<CallbackData> callback =
      std::make_shared<CallbackData>(iUri.empty() ? std::string("/") : iUri, iCallback, !iMethod.empty());
  routes->push_back(callback);
  return callback;
}

bool ServerPlugin::removeMethod(std::shared_ptr<CallbackData> iCallback) {
  const auto same = [&](const std::shared_ptr<CallbackData> &callback) { return callback == iCallback; };
  bool removed = removeFrom(_use, same);
  for (Routes &routes : _byMethod) {
    removed = removeFrom(routes, same) || removed;
  }
  return removed;
}

} /* namespace http */
} /* namespace native */
