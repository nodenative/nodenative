#ifndef __NATIVE_HTTP_AGENT_HPP__
#define __NATIVE_HTTP_AGENT_HPP__

#include "../Timer.hpp"
#include "../async.hpp"

#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace native {

namespace tls {
class Context;
}

namespace http {

class ClientRequest;
class ClientTransport;
struct CancelToken;
struct ConnectOptions;

/** Keeps the client connections open, so the next requests don't wait for a new TCP, TLS or QUIC handshake.
 * HTTP/1.1 connections are used by one request at a time, HTTP/2 and HTTP/3 ones are shared by simultaneous requests.
 *
 * Connections are shared only by requests with the same host, port, version and TLS settings.
 * A request that is safe to repeat (RFC 9110, 9.2.2) is sent again if the server has closed the reused connection in
 * the meantime. The other ones, e.g. POST, are rejected in this case, unless the server has told that it didn't process
 * them.
 *
 * Unused connections don't keep the loop running. All methods must be called on the thread of the loop.
 */
class Agent : public std::enable_shared_from_this<Agent> {
  friend class ClientRequest;

public:
  static std::shared_ptr<Agent> Create(std::shared_ptr<Loop> iLoop);
  ~Agent();
  Agent(const Agent &) = delete;
  Agent &operator=(const Agent &) = delete;

  /// Create a request that uses this agent
  std::shared_ptr<ClientRequest> request(const std::string &iMethod, const std::string &iUri);

  /** Close a connection that is not used for this time. Default is 20 seconds.
   * It should be shorter than the server timeout. The header `Keep-Alive: timeout` from server is respected too.
   */
  void setIdleTimeout(const uint64_t iSeconds);

  /** Close the unused connections. The active requests continue, then their connections are closed.
   */
  void close();

  /// Number of connections that were opened since the beginning
  size_t getOpenedCount() const { return _opened; }

private:
  struct Connecting;

  explicit Agent(std::shared_ptr<Loop> iLoop);

  /// Get an open connection or nullptr. It must be given back with release()
  std::shared_ptr<ClientTransport> find(const ConnectOptions &iOptions);
  /// Open a connection, or wait for one that is already opening
  Future<std::shared_ptr<ClientTransport>> connect(const ConnectOptions &iOptions, std::shared_ptr<CancelToken> iToken);
  void release(std::shared_ptr<ClientTransport> iTransport);

  static Future<void>
  RunConnecting(std::shared_ptr<Loop> iLoop, std::shared_ptr<Agent> iAgent, std::shared_ptr<Connecting> iConnecting);
  std::shared_ptr<tls::Context> getContext(const ConnectOptions &iOptions);
  bool isShared(const ConnectOptions &iOptions) const;
  void removeUnused();

  std::shared_ptr<Timer> takeTimer();
  void giveTimer(std::shared_ptr<Timer> iTimer);

  std::shared_ptr<Loop> _loop;
  // Unused HTTP/1.1 connections, and all the HTTP/2 and HTTP/3 ones
  std::unordered_map<std::string, std::vector<std::shared_ptr<ClientTransport>>> _pool;
  std::unordered_map<std::string, std::shared_ptr<Connecting>> _connecting;
  std::unordered_map<std::string, std::shared_ptr<tls::Context>> _contexts;
  std::set<std::string> _onlyHttp1; // the server has selected HTTP/1.1
  std::vector<std::shared_ptr<Timer>> _timers;
  std::shared_ptr<Timer> _idleTimer;
  uint64_t _idleTimeout; // milliseconds
  size_t _opened;
  bool _closed;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_AGENT_HPP__ */
