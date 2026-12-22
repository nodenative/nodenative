#ifndef __NATIVE_HTTP_SERVERPLUGIN_HPP__
#define __NATIVE_HTTP_SERVERPLUGIN_HPP__

#include "../Regex.hpp"
#include "../UriTemplate.hpp"
#include "../async.hpp"
#include "ServerConnection.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <string_view>
#include <vector>

#define NNATIVE_HTTP_METHODS(XX)                                                                                       \
  XX(deleteMethod, DELETE, "DELETE")                                                                                   \
  XX(get, GET, "GET")                                                                                                  \
  XX(head, HEAD, "HEAD")                                                                                               \
  XX(post, POST, "POST")                                                                                               \
  XX(put, PUT, "PUT")                                                                                                  \
  /* pathological */                                                                                                   \
  XX(connect, CONNECT, "CONNECT")                                                                                      \
  XX(options, OPTIONS, "OPTIONS")                                                                                      \
  XX(trace, TRACE, "TRACE")                                                                                            \
  /* WebDAV */                                                                                                         \
  XX(copy, COPY, "COPY")                                                                                               \
  XX(lock, LOCK, "LOCK")                                                                                               \
  XX(mkcol, MKCOL, "MKCOL")                                                                                            \
  XX(move, MOVE, "MOVE")                                                                                               \
  XX(propfind, PROPFIND, "PROPFIND")                                                                                   \
  XX(proppatch, PROPPATCH, "PROPPATCH")                                                                                \
  XX(search, SEARCH, "SEARCH")                                                                                         \
  XX(unlock, UNLOCK, "UNLOCK")                                                                                         \
  XX(bind, BIND, "BIND")                                                                                               \
  XX(rebind, REBIND, "REBIND")                                                                                         \
  XX(unbind, UNBIND, "UNBIND")                                                                                         \
  XX(acl, ACL, "ACL")                                                                                                  \
  /* subversion */                                                                                                     \
  XX(report, REPORT, "REPORT")                                                                                         \
  XX(mkactivity, MKACTIVITY, "MKACTIVITY")                                                                             \
  XX(checkout, CHECKOUT, "CHECKOUT")                                                                                   \
  XX(merge, MERGE, "MERGE")                                                                                            \
  /* upnp */                                                                                                           \
  XX(mSearch, MSEARCH, "M-SEARCH")                                                                                     \
  XX(notify, NOTIFY, "NOTIFY")                                                                                         \
  XX(subscribe, SUBSCRIBE, "SUBSCRIBE")                                                                                \
  XX(unsubscribe, UNSUBSCRIBE, "UNSUBSCRIBE")                                                                          \
  /* RFC-5789 */                                                                                                       \
  XX(patch, PATCH, "PATCH")                                                                                            \
  XX(purge, PURGE, "PURGE")                                                                                            \
  /* CalDAV */                                                                                                         \
  XX(mkcalendar, MKCALENDAR, "MKCALENDAR")                                                                             \
  /* RFC-2068, section 19.6.1.2 */                                                                                     \
  XX(link, LINK, "LINK")                                                                                               \
  XX(unlink, UNLINK, "UNLINK")

namespace native {

namespace http {

class ServerPlugin;

/// A route: a URI template and what it runs
struct CallbackDataBase {
  CallbackDataBase() = delete;
  /// iFullPathMatch: the template matches the whole path (a method), else whole segments at its start (a plugin, use)
  CallbackDataBase(const std::string &iUri, const bool iFullPathMatch)
      : uri(iUri), end(iFullPathMatch ? UriTemplate::End::Whole : UriTemplate::End::Segments) {};
  virtual ~CallbackDataBase() {};
  /// iUriPath: the rest of the path after the matched part, "/" if nothing is left
  virtual Future<void> execute(std::string_view iUriPath, std::shared_ptr<ServerConnection>) = 0;
  bool matchUri(std::string_view iUri, size_t &oLength) const { return uri.match(iUri, end, oLength); }

  UriTemplate uri;
  const UriTemplate::End end;
};

/// Callbacks that match a path, ordered by the length of the matched part. Up to 4 don't need an allocation.
class CallbackMatches {
public:
  struct Entry {
    size_t length = 0;
    std::shared_ptr<CallbackDataBase> callback;
  };

  void add(const size_t iLength, std::shared_ptr<CallbackDataBase> iCallback) {
    if (_size == _fixed.size() && _more.empty()) {
      _more.assign(std::make_move_iterator(_fixed.begin()), std::make_move_iterator(_fixed.end()));
    }
    const auto shorter = [](const size_t length, const Entry &entry) { return length < entry.length; };
    Entry entry{iLength, std::move(iCallback)};
    if (_more.empty()) {
      Entry *end = _fixed.data() + _size;
      Entry *position = std::upper_bound(_fixed.data(), end, iLength, shorter);
      std::move_backward(position, end, end + 1);
      *position = std::move(entry);
    } else {
      _more.insert(std::upper_bound(_more.begin(), _more.end(), iLength, shorter), std::move(entry));
    }
    ++_size;
  }
  const Entry *begin() const { return _more.empty() ? _fixed.data() : _more.data(); }
  const Entry *end() const { return begin() + _size; }

private:
  std::array<Entry, 4> _fixed;
  std::vector<Entry> _more;
  size_t _size = 0;
};

struct PluginData : public CallbackDataBase {
  PluginData(const std::string &Uri, std::shared_ptr<ServerPlugin> iPluginInstance)
      : CallbackDataBase(Uri, false /*iFullPathMatch*/), plugin(iPluginInstance) {}

  Future<void> execute(std::string_view iUriPath, std::shared_ptr<ServerConnection> iTransaction) override;

  std::shared_ptr<ServerPlugin> plugin;
};

struct CallbackData : public CallbackDataBase {
  CallbackData(const std::string &iUri,
               std::function<Future<void>(std::shared_ptr<ServerConnection>)> iCallback,
               const bool iFullPathMatch)
      : CallbackDataBase(iUri, iFullPathMatch), callback(iCallback) {}

  Future<void> execute(std::string_view iUriPath, std::shared_ptr<ServerConnection> iTransaction) override;

  std::function<Future<void>(std::shared_ptr<ServerConnection>)> callback;
};

class ServerPlugin : public std::enable_shared_from_this<ServerPlugin> {
public:
  ServerPlugin() = delete;
  ServerPlugin(std::shared_ptr<Loop> iLoop);
  virtual ~ServerPlugin() {}

  std::shared_ptr<ServerPlugin> getInstance();
  /// The loop of the routes
  const std::shared_ptr<Loop> &getLoop() const { return _loop; }

  /** Runs the routes that match the path, in the order of the length of their matched part, the shortest first: plugins
   * and `use` callbacks match whole segments at the start of the path ("/api" matches "/api/users", not "/apis"),
   * methods the whole path. A route runs once the one before it finished, unless that one sent the response or failed.
   * The parameters of each route are added to the request's getUriTemplateValues() before it runs.
   *
   * A plugin may override it to serve the paths under it itself: iUriPath is the rest of the path after the part its
   * route matched, starting with '/'.
   */
  virtual Future<void> execute(std::string_view iUriPath, std::shared_ptr<ServerConnection>);

  /**
   * Registering a ServerPlugin instance
   * @param iUri            URI template pattern
   * @param iPluginInstance Plugin instance
   */
  std::shared_ptr<PluginData> addPlugin(const std::string &iUri, std::shared_ptr<ServerPlugin> iPlugin);

  /**
   * Deregistering a Plugindata instance
   * @param iPluginInstance Plugin instance
   * @return true if exists, false otherwise
   */
  bool removePlugin(std::shared_ptr<PluginData> iPluginData);

  /**
   * Deregistering a ServerPlugin instance
   * @param iPluginInstance Plugin instance
   * @return true if exists, false otherwise
   */
  bool removePlugin(std::shared_ptr<ServerPlugin> iPlugin);

  /**
   * same as `registerPlugin()`
   */
  std::shared_ptr<PluginData> use(const std::string &iUri, std::shared_ptr<ServerPlugin> iPlugin) {
    return addPlugin(iUri, iPlugin);
  }

  /**
   * Add/Register a syncronous method callback based on `iUri` template string.
   *
   * a list of possible methods can be found https://github.com/jshttp/methods/blob/master/index.js
   *
   * @param iMethod method text for filtering
   * @param iUri                URI template string
   * @param iCallback           callback function to be called
   */
  std::shared_ptr<CallbackData> addMethodSync(const std::string &iMethod,
                                              const std::string &iUri,
                                              std::function<void(std::shared_ptr<ServerConnection>)> iCallback);

  /**
   * Register a method callback based on `iUri` template string: it finishes when the returned future does.
   *
   * @param iMethod   a method of llhttp ("GET", "M-SEARCH"...), or "" for every method (use): then it matches whole
   *                  segments at the start of the path. Throws std::invalid_argument for an unknown method.
   * @param iUri      URI template string
   * @param iCallback callback function to be called
   */
  std::shared_ptr<CallbackData> addMethod(const std::string &iMethod,
                                          const std::string &iUri,
                                          std::function<Future<void>(std::shared_ptr<ServerConnection>)> iCallback);

  /**
   * Remove/deregister method callback
   *
   * a list of possible methods can be found https://github.com/jshttp/methods/blob/master/index.js
   *
   * @param iCallback           callback function to be called
   */
  bool removeMethod(std::shared_ptr<CallbackData> iMethodCallbackInst);

/**
 * For each method, exists the possibility to register a sync and async callback.
 */
#define XX(methodIdLower, methodIdUpper, methodStr)                                                                    \
  std::shared_ptr<CallbackData> methodIdLower##Sync(                                                                   \
      const std::string &iUri, std::function<void(std::shared_ptr<ServerConnection>)> iCallback) {                     \
    return addMethodSync(methodStr, iUri, iCallback);                                                                  \
  }                                                                                                                    \
  std::shared_ptr<CallbackData> addMethod##methodIdUpper##Sync(                                                        \
      const std::string &iUri, std::function<void(std::shared_ptr<ServerConnection>)> iCallback) {                     \
    return addMethodSync(methodStr, iUri, iCallback);                                                                  \
  }                                                                                                                    \
  std::shared_ptr<CallbackData> methodIdLower(                                                                         \
      const std::string &iUri, std::function<Future<void>(std::shared_ptr<ServerConnection>)> iCallback) {             \
    return addMethod(methodStr, iUri, iCallback);                                                                      \
  }                                                                                                                    \
  std::shared_ptr<CallbackData> addMethod##methodIdUpper(                                                              \
      const std::string &iUri, std::function<Future<void>(std::shared_ptr<ServerConnection>)> iCallback) {             \
    return addMethod(methodStr, iUri, iCallback);                                                                      \
  }                                                                                                                    \
  bool removeMethod##methodIdUpper(std::shared_ptr<CallbackData> iCallbackInst) { return removeMethod(iCallbackInst); }

  XX(use, USE, "")
  NNATIVE_HTTP_METHODS(XX)
#undef XX

private:
  struct PendingRoutes;
  using Routes = std::vector<std::shared_ptr<CallbackData>>;

  template <typename T>
  static void
  addMatches(const std::vector<std::shared_ptr<T>> &iRoutes, std::string_view iUriPath, CallbackMatches &oMatches);
  /// Runs the routes from iBegin until one doesn't finish at once: returns it, or iEnd
  static const CallbackMatches::Entry *runRoutes(const CallbackMatches::Entry *iBegin,
                                                 const CallbackMatches::Entry *iEnd,
                                                 std::string_view iUriPath,
                                                 const std::shared_ptr<ServerConnection> &iConnection,
                                                 std::optional<Future<void>> &ioResult);
  /// Runs the rest of the routes once iPrevious is resolved
  static Future<void> continueRoutes(Future<void> iPrevious,
                                     std::shared_ptr<PendingRoutes> iPending,
                                     std::shared_ptr<ServerConnection> iConnection);

protected:
  /// A resolved future, for the handlers that finish at once. Shared: a resolved future doesn't change anymore.
  Future<void> resolved();

private:
  std::shared_ptr<Loop> _loop;
  std::optional<Future<void>> _resolved;
  std::vector<std::shared_ptr<PluginData>> _plugins;
  Routes _use;                   // callbacks of every method
  std::vector<Routes> _byMethod; // by method of llhttp
};

} // namespace http
} // namespace native

#endif /* __NATIVE_HTTP_SERVERPLUGIN_HPP__ */
