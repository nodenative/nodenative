#include "native/http/Cluster.hpp"
#include "native/Error.hpp"
#include "native/Timer.hpp"
#include "native/tls.hpp"
#if NNATIVE_HTTP3
#include "../http3/Server.hpp"
#endif

#include <future>
#include <mutex>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace native {
namespace http {

struct Cluster::Worker {
  std::thread thread;
  std::shared_ptr<Loop> loop;
  std::thread::id caller; // a worker on the caller's loop: its thread, which runs that loop
  std::mutex mutex;
  bool finished = false; // protected by the mutex
  // Used only by the thread
  std::shared_ptr<Server> server;
  std::shared_ptr<Timer> keepAlive;

  void run(const Setup &iSetup, std::promise<void> &iStarted) {
    try {
      loop = Loop::Create();
      server = Server::Create(loop);
      // The loop must run also when nothing is listening
      const uint64_t day = 24 * 3600 * 1000;
      keepAlive = Timer::Create(loop, []() {});
      keepAlive->start(day, day);
      iSetup(server);
    } catch (...) {
      const std::exception_ptr error = std::current_exception();
      close();
      if (loop) {
        loop->run();
      }
      iStarted.set_exception(error);
      return;
    }
    iStarted.set_value();
    loop->run();
    {
      std::lock_guard<std::mutex> lock(mutex);
      finished = true;
    }
    loop->run(); // tasks that were added in the meantime
  }

  /// On the caller's loop, from its thread: calls directly what would be posted
  bool inline_() const { return caller != std::thread::id() && caller == std::this_thread::get_id(); }

  /// Set up on the caller's loop and thread
  void setUp(std::shared_ptr<Loop> iLoop, const Setup &iSetup) {
    caller = std::this_thread::get_id();
    loop = std::move(iLoop);
    server = Server::Create(loop);
    try {
      iSetup(server);
    } catch (...) {
      close();
      throw;
    }
  }

  /// Returns false if the thread is finished
  bool post(std::function<void()> iTask) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!finished) {
      loop->post(std::move(iTask));
    }
    return !finished;
  }

  void close() {
    if (keepAlive) {
      keepAlive->close();
      keepAlive.reset();
    }
    if (server) {
      server->close();
      server.reset();
    }
  }
};

std::shared_ptr<Cluster> Cluster::Create(Setup iSetup, const size_t iThreads, std::shared_ptr<Loop> iFirstLoop) {
  std::shared_ptr<Cluster> instance(new Cluster());
  const size_t count = iThreads > 0 ? iThreads : std::max<size_t>(std::thread::hardware_concurrency(), 1);
  for (size_t i = 0; i < count; ++i) {
    if (i == 0 && iFirstLoop) {
      std::unique_ptr<Worker> worker = std::make_unique<Worker>();
      worker->setUp(iFirstLoop, iSetup);
      instance->_workers.push_back(std::move(worker));
      continue;
    }
    std::promise<void> started;
    std::future<void> ready = started.get_future();
    std::unique_ptr<Worker> worker = std::make_unique<Worker>();
    Worker *pointer = worker.get();
    worker->thread = std::thread([pointer, &iSetup, &started]() { pointer->run(iSetup, started); });
    try {
      ready.get();
    } catch (...) {
      pointer->thread.join();
      throw; // the destructor closes the other ones
    }
    instance->_workers.push_back(std::move(worker));
  }
  return instance;
}

Cluster::Cluster() {}

Cluster::~Cluster() {
  close();
  wait();
}

bool Cluster::execute(const std::function<bool(Worker &, size_t)> &iFunction) {
  for (size_t i = 0; i < _workers.size(); ++i) {
    Worker &worker = *_workers[i];
    if (worker.inline_()) {
      if (!worker.server || !iFunction(worker, i)) {
        return false;
      }
      continue;
    }
    // The error goes in the caller's variable, not in the promise: see EngineThread::call()
    std::promise<bool> result;
    std::exception_ptr error;
    const bool posted = worker.post([&]() {
      bool success = false;
      try {
        success = worker.server && iFunction(worker, i);
      } catch (...) {
        error = std::current_exception();
      }
      result.set_value(success);
    });
    if (!posted) {
      return false;
    }
    const bool success = result.get_future().get();
    if (error) {
      std::rethrow_exception(error);
    }
    if (!success) {
      return false;
    }
  }
  return true;
}

bool Cluster::listenTcp(const std::string &iIp,
                        const int iPort,
                        const std::string &iCertFile,
                        const std::string &iKeyFile,
                        const tls::ClientAuth &iClientAuth) {
  std::vector<std::shared_ptr<tls::Context>> contexts(size());
  if (!iCertFile.empty() && !execute([&](Worker &, size_t i) {
        contexts[i] = tls::Context::CreateServer(iCertFile, iKeyFile, {"h2", "http/1.1"}, iClientAuth);
        return true;
      })) {
    return false;
  }

  net::SharedPort port(iPort);
  std::vector<std::shared_ptr<net::Tcp>> sockets(size());
  const bool success = execute([&](Worker &worker, size_t i) {
    if (i > 0 && !port.isBalanced()) {
      return true; // the first thread accepts for all
    }
    // The callback is copied, so its state must be shared
    auto balanced = std::make_shared<bool>(true);
    auto next = std::make_shared<size_t>(0);
    sockets[i] = worker.server->listenTcp(
        iIp, iPort, contexts[i], &port,
        [this, contexts, balanced, next](std::shared_ptr<net::Tcp> iClient) {
          return !*balanced && giveAway(iClient, (*next)++ % contexts.size(), contexts);
        });
    *balanced = port.isBalanced();
    return sockets[i] != nullptr;
  });
  if (!success) {
    execute([&](Worker &worker, size_t i) {
      if (sockets[i]) {
        worker.server->closeListener(sockets[i]);
      }
      return true;
    });
  }
  return success;
}

bool Cluster::giveAway(std::shared_ptr<net::Tcp> iClient,
                       const size_t iIndex,
                       const std::vector<std::shared_ptr<tls::Context>> &iContexts) {
#ifdef _WIN32
  // The socket belongs to the completion port of this loop: another loop would only get it emulated, see Cluster.hpp
  return false;
#else
  if (iIndex == 0) {
    return false;
  }
  // Closes the socket if the other thread doesn't take it, e.g. because it is already closed
  std::shared_ptr<int> socket(new int(iClient->duplicate()), [](int *iSocket) {
    if (*iSocket >= 0) {
      ::close(*iSocket);
    }
    delete iSocket;
  });
  if (*socket < 0) {
    return false;
  }
  iClient->close();
  Worker *worker = _workers[iIndex].get();
  worker->post([worker, socket, context = iContexts[iIndex]]() {
    if (!worker->server) {
      return;
    }
    std::shared_ptr<net::Tcp> client = net::Tcp::Create(worker->loop);
    if (client->open(*socket)) {
      client->close();
      return;
    }
    *socket = -1;
    worker->server->addClient(client, context);
  });
  return true;
#endif
}

bool Cluster::listen(const std::string &iIp, const int iPort) { return listenTcp(iIp, iPort, "", "", {}); }

bool Cluster::listenTls(const std::string &iIp,
                        const int iPort,
                        const std::string &iCertFile,
                        const std::string &iKeyFile,
                        const tls::ClientAuth &iClientAuth) {
  if (iCertFile.empty()) {
    throw Exception("The certificate is missing");
  }
  return listenTcp(iIp, iPort, iCertFile, iKeyFile, iClientAuth);
}

bool Cluster::listenQuic(const std::string &iIp,
                         const int iPort,
                         const std::string &iCertFile,
                         const std::string &iKeyFile,
                         const tls::ClientAuth &iClientAuth) {
#if NNATIVE_HTTP3
#ifdef _WIN32
  // A socket belongs to the completion port of one loop, so the threads can't share one: the first serves HTTP/3
  const size_t members = 1;
#else
  const size_t members = size();
#endif
  std::shared_ptr<http3::EndpointGroup> group = http3::createGroup(members, iPort);
  auto undo = [&]() {
    execute([&](Worker &, size_t i) {
      if (i < members) {
        http3::closeMember(group, i);
      }
      return true;
    });
  };
  try {
    // A packet can be forwarded to any thread, so all of them must be ready before the first one is received
    const bool success =
        execute([&](Worker &worker, size_t i) {
          return i >= members || http3::bindMember(group, i, worker.server, iIp, iCertFile, iKeyFile, iClientAuth);
        }) &&
        execute([&](Worker &worker, size_t i) {
          if (i < members && !http3::startMember(group, i)) {
            return false;
          }
          worker.server->setAltSvc(http3::getPort(group));
          return true;
        });
    if (!success) {
      undo();
    }
    return success;
  } catch (...) {
    undo();
    throw;
  }
#else
  throw Exception("HTTP/3 support is not compiled, see NNATIVE_HTTP3");
#endif
}

void Cluster::close() {
  for (const std::unique_ptr<Worker> &worker : _workers) {
    Worker *pointer = worker.get();
    if (pointer->inline_()) {
      pointer->close(); // its connections finish closing when the caller runs its loop
    } else {
      pointer->post([pointer]() { pointer->close(); });
    }
  }
}

void Cluster::wait() {
  for (const std::unique_ptr<Worker> &worker : _workers) {
    if (worker->thread.joinable()) {
      worker->thread.join();
    }
  }
}

} /* namespace http */
} /* namespace native */
