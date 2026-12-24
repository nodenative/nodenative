#ifndef __NATIVE_HTTP_CLUSTER_HPP__
#define __NATIVE_HTTP_CLUSTER_HPP__

#include "Server.hpp"

#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace native {
namespace http {

/** The same server on many threads, each one with its own event loop.
 * A connection stays on one thread, so nothing is locked while a request is processed.
 *
 * The setup function is called once on every thread, it should add the handlers to the given server. The handlers of
 * one server are called only on its thread, but what they share with the other servers must be thread safe.
 *
 * On Linux and FreeBSD the kernel distributes the connections. On macOS the first thread accepts them and gives them to
 * the other ones, for HTTP/3 it does this with each packet. On Windows a socket belongs to the completion port of one
 * loop: the first thread serves all connections and HTTP/3, the others serve nothing.
 */
class Cluster {
public:
  typedef std::function<void(std::shared_ptr<Server>)> Setup;

  /** Start the threads. An exception from the setup function is passed to the caller.
   * @param iThreads number of threads, 0 means one for each logical CPU
   * @param iFirstLoop the loop of the first server, which runs on the caller's thread: the caller runs that loop, and
   * calls Create(), listen and close on its thread. Null: the first server has a thread of its own too.
   */
  static std::shared_ptr<Cluster>
  Create(Setup iSetup, const size_t iThreads = 0, std::shared_ptr<Loop> iFirstLoop = nullptr);
  /// Close and wait. It must not be called by a thread the cluster started (the caller's of iFirstLoop may)
  ~Cluster();
  Cluster(const Cluster &) = delete;
  Cluster &operator=(const Cluster &) = delete;

  // Same as for Server. They wait until all threads are listening, so don't call them from a handler
  bool listen(const std::string &iIp, const int iPort);
  bool listenTls(const std::string &iIp,
                 const int iPort,
                 const std::string &iCertFile,
                 const std::string &iKeyFile,
                 const tls::ClientAuth &iClientAuth = {});
  bool listenQuic(const std::string &iIp,
                  const int iPort,
                  const std::string &iCertFile,
                  const std::string &iKeyFile,
                  const tls::ClientAuth &iClientAuth = {});

  size_t size() const { return _workers.size(); }

  /// Close all servers without waiting. It can be called from any thread
  void close();
  /// Wait until all threads are finished. It must not be called by a thread of the cluster
  void wait();

private:
  struct Worker;

  Cluster();
  /// Execute on every thread, one after other. It stops when the function returns false
  bool execute(const std::function<bool(Worker &, size_t)> &iFunction);
  bool listenTcp(const std::string &iIp,
                 const int iPort,
                 const std::string &iCertFile,
                 const std::string &iKeyFile,
                 const tls::ClientAuth &iClientAuth);

  /// Give a new connection to other thread
  bool giveAway(std::shared_ptr<net::Tcp> iClient,
                const size_t iIndex,
                const std::vector<std::shared_ptr<tls::Context>> &iContexts);

  std::vector<std::unique_ptr<Worker>> _workers;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_CLUSTER_HPP__ */
