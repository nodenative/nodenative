#include "native/http/ServerPlugin.hpp"
#include "native/http/Server.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"

namespace native {
namespace http {

bool CallbackDataBase::matchUri(const std::string &iUri, size_t &oLength) {
  if (uri.isLiteral()) {
    // The pattern ends with "$", so it matches the whole path
    const std::string &text = uri.getTemplate();
    if (text.empty() || iUri != text) {
      return false;
    }
    oLength = text.size();
    return true;
  }
  if (!uriRegex) {
    uriRegex = Regex::Create(uri.getPattern());
  }

  std::unique_ptr<Smatch> match;

  if (uriRegex->match(iUri, match, (uriRegexMatchWholePath ? Regex::ANCHOR_START : Regex::ANCHOR_BOTH))) {
    size_t matchLength = match->length();
    if (matchLength > 0 && (matchLength == iUri.length() || iUri[matchLength] == '/')) {
      oLength = matchLength;
      return true;
    }
  }

  return false;
}

Future<void> PluginData::execute(const std::string &iUriPath, std::shared_ptr<ServerConnection> iTransaction) {
  return plugin->execute(iUriPath, iTransaction);
}

Future<void> CallbackData::execute(const std::string &iUriPath, std::shared_ptr<ServerConnection> iTransaction) {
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

bool ServerPlugin::getCallbacksByMethod(const std::string &iMethod,
                                        const std::string &iUriPath,
                                        CallbackMatches &oCallbacks) {
  NNATIVE_DEBUG("getCallbacksByMethod, method: " << iMethod << ", uri: " << iUriPath)
  MethodCallbackMap::iterator methodsIt = _methodCallbackMap.find(iMethod);
  bool found = false;

  if (methodsIt != _methodCallbackMap.end()) {
    for (const std::shared_ptr<CallbackData> &callback : methodsIt->second) {
      size_t length;
      if (callback->matchUri(iUriPath, length)) {
        NNATIVE_DEBUG("found uri match, length:" << length << ", pattern: " << callback->uri.getPattern())
        found = true;
        oCallbacks.add(length, callback);
      }
    }
  }

  return found;
}

Future<void> ServerPlugin::execute(const std::string &iUriPath, std::shared_ptr<ServerConnection> iTransaction) {
  CallbackMatches matches;
  // Plugins
  for (const std::shared_ptr<PluginData> &plugin : _plugins) {
    size_t length;
    if (plugin->matchUri(iUriPath, length)) {
      matches.add(length, plugin);
    }
  }
  // callbacks use
  getCallbacksByMethod("", iUriPath, matches);
  // callbacks by method
  getCallbacksByMethod(iTransaction->getRequest().getMethodStr(), iUriPath, matches);
  // execute, ordered by the length of the matched part
  std::optional<Future<void>> result;
  for (const CallbackMatches::Entry &match : matches) {
    const std::shared_ptr<CallbackDataBase> &callback = match.callback;
    if (!callback) {
      continue;
    }

    callback->uri.extract(iTransaction->getRequest().getUriTemplateValues(), iUriPath, false);

    if (result) {
      std::weak_ptr<CallbackDataBase> callbackWeak = callback;
      std::string newUriPath = iUriPath.substr(match.length);
      result = result->then([callbackWeak, iTransaction, newUriPath]() -> Future<void> {
        if (iTransaction->getResponse().isSent()) {
          return Promise<void>::Resolve(iTransaction->_server->_loop);
        }
        return callbackWeak.lock()->execute(newUriPath, iTransaction);
      });
    } else {
      result = callback->execute(iUriPath, iTransaction);
    }
  }

  return result ? *result : resolved();
}

std::shared_ptr<PluginData> ServerPlugin::addPlugin(const std::string &iUri, std::shared_ptr<ServerPlugin> iPlugin) {
  std::shared_ptr<PluginData> plugin(new PluginData(iUri, iPlugin));
  _plugins.push_back(plugin);
  return plugin;
}

bool ServerPlugin::removePlugin(std::shared_ptr<PluginData> iPlugin) {
  bool removed = false;
  _plugins.remove_if([iPlugin, &removed](std::shared_ptr<PluginData> iPluginIt) {
    if (iPlugin == iPluginIt) {
      removed = true;
      return true;
    }
    return false;
  });

  return removed;
}

bool ServerPlugin::removePlugin(std::shared_ptr<ServerPlugin> iPlugin) {
  bool removed = false;
  _plugins.remove_if([iPlugin, &removed](std::shared_ptr<PluginData> iPluginIt) {
    if (iPlugin == iPluginIt->plugin) {
      removed = true;
      return true;
    }
    return false;
  });

  return removed;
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
  std::string path = iUri;
  if (path.empty()) {
    path = "/";
  }

  std::shared_ptr<CallbackData> callback(new CallbackData(path, iCallback, !iMethod.empty()));
  _methodCallbackMap[iMethod].push_back(callback);
  return callback;
}

bool ServerPlugin::removeMethod(std::shared_ptr<CallbackData> iCallback) {
  bool removed = false;

  for (MethodCallbackMap::value_type &callbacksIt : _methodCallbackMap) {
    callbacksIt.second.remove_if([iCallback, &removed](std::shared_ptr<CallbackData> iCallbackIt) {
      if (iCallback == iCallbackIt) {
        removed = true;
        return true;
      }
      return false;
    });
  }

  return removed;
}

} /* namespace http */
} /* namespace native */
