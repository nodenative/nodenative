#pragma once

#include "../log.hpp"
#include "../util/NanoTime.hpp"

#include <uv.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace native {
class Loop;
class Timer;
} // namespace native

namespace native::engine {

/// libuv: the thread waits for its events (sockets, timers, wake(), tasks posted to its loop). busy: it never waits,
/// on a core of its own.
enum class ThreadMode { Libuv, Busy };

/// An entry of the threads section of the config
struct ThreadOptions {
  ThreadMode mode = ThreadMode::Libuv;
  int cpu = -1; // to pin the thread to, -1 for none
  /// libuv: how often the periodic pollers run when nothing wakes the thread. busy: how often the loop runs (timers,
  /// libuv's sockets, tasks posted from other threads) between the rounds of the pollers; 0: in every round.
  util::NanoDuration interval = std::chrono::milliseconds(1);
  /// libuv: after a round with work, the thread runs its rounds this long before it sleeps. A message that comes
  /// meanwhile costs no wakeup (4 us on macOS, 40-50 us at p99); the thread uses a core while it spins. 0: it sleeps at
  /// once.
  util::NanoDuration spin{0};
};

/** A thread of the engine: the nodes whose config names it run on it (`thread: feed`). The engine creates one for each
 * name, starts it before the nodes' init(), and runs every phase of these nodes on it (see NodeBase).
 *
 * It runs a Loop, for the timers, sockets and servers of its nodes, and the pollers of its nodes: work that says
 * whether it did something, such as reading a ring (DisruptorSubscriber::poll()) or non-blocking sockets.
 */
class EngineThread {
public:
  using Poller = std::function<bool()>;

  EngineThread(std::string name, ThreadOptions options, log::Logger *logger);
  /// Stops it
  ~EngineThread();
  EngineThread(const EngineThread &) = delete;
  EngineThread &operator=(const EngineThread &) = delete;

  const std::string &name() const { return _name; }
  const ThreadOptions &options() const { return _options; }
  /// The loop of the thread, from the start (in init() and the other phases): use it on the thread; other threads
  /// post() to it
  const std::shared_ptr<Loop> &loop() const { return _loop; }
  /// The caller is this thread
  bool onThread() const { return std::this_thread::get_id() == _threadId.load(std::memory_order_relaxed); }

  /** Work for each round of the thread, which returns whether it did something. Busy: in every round. Libuv: after the
   * events of the loop and wake(); with periodic, also every interval, for work that no event announces (the ring of
   * another process). On the thread, or before the start. Returns its id for removePoller().
   */
  uint64_t addPoller(Poller poller, bool periodic = false);
  /// On the thread, also from a poller
  void removePoller(uint64_t id);

  /// From any thread: the pollers run soon. Costs a load (and a fence) while the thread is awake, a wakeup of the loop
  /// when it sleeps; nothing in busy mode.
  void wake() {
    if (_options.mode == ThreadMode::Libuv) {
      std::atomic_thread_fence(std::memory_order_seq_cst); // pairs with the one before the thread sleeps
      if (_sleeping.load(std::memory_order_relaxed)) {
        _wakeups.fetch_add(1, std::memory_order_relaxed);
        uv_async_send(&_async);
      }
    }
  }
  /// The wake() calls that woke the loop of the sleeping thread
  uint64_t wakeups() const { return _wakeups.load(std::memory_order_relaxed); }

  /// On the thread or before the start, libuv mode: the events of a socket that wake the thread (then the pollers
  /// run). Unwatch a socket before closing it.
  void watch(int fd, bool readable, bool writable);
  /// On the thread or before the start: calls onReadable when the socket is readable (libuv mode), or every millisecond
  /// (busy mode), so that a poller doesn't call the system for rare events: new connections, closed ones.
  void onReadable(int fd, std::function<void()> callback);
  void unwatch(int fd);

  /// On the thread: a timer of the loop that calls f every period, in both modes. Close it in a stop phase, while the
  /// thread runs.
  std::shared_ptr<Timer> startTimer(util::NanoDuration period, std::function<void()> f);

  /// Runs f on the thread and waits for it; its exception is thrown here. On the thread, or before the start, calls f.
  void call(const std::function<void()> &f);

  void start();
  bool started() const { return _thread.joinable(); }
  /// From another thread: the thread ends its rounds, waits until its loop has nothing left (at most a few seconds:
  /// then it says which handles are still open), and is joined
  void stop();

private:
  struct Entry {
    uint64_t id;
    Poller poller;
    bool periodic;
  };
  struct Watch {
    int fd;
    bool readable = false;
    bool writable = false;
    std::function<void()> onReadable;
    uv_poll_t *poll = nullptr;
  };

  void run();
  bool runPollers();
  void armTimer();
  Watch &watchOf(int fd);
  void apply(Watch &watch);
  void pollReadable(); // busy mode
  /// Runs the loop until nothing is left, a few seconds at most
  void drain();

  std::string _name;
  ThreadOptions _options;
  log::Logger *_logger;
  std::shared_ptr<Loop> _loop;
  uv_async_t _async{};
  uv_timer_t _timer{}; // libuv mode: the periodic pollers
  std::vector<Entry> _pollers;
  uint64_t _nextId = 1;
  size_t _periodic = 0;    // pollers that are periodic
  bool _removed = false;   // some entries have no poller anymore
  bool _iterating = false; // in runPollers()
  bool _timerArmed = false;
  std::vector<std::unique_ptr<Watch>> _watches;
  std::vector<int> _readableFds; // scratch of pollReadable()
  bool _running = false;         // run() started: the polls exist
  std::atomic<bool> _stop{false};
  std::atomic<bool> _stopSent{false};
  std::atomic<bool> _sleeping{false};
  std::atomic<uint64_t> _wakeups{0};
  std::atomic<std::thread::id> _threadId{};
  std::thread _thread;
};

} // namespace native::engine
