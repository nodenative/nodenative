#ifndef __NATIVE_LOOP_HPP__
#define __NATIVE_LOOP_HPP__

#include "./base/base_utils.hpp"
#include "helper/trace.hpp"

#include <atomic>
#include <deque>
#include <mutex>
#include <thread>

namespace native {

class AsyncBase;
/**
 *  Class that represents the Loop instance.
 */
class Loop : public std::enable_shared_from_this<Loop> {
protected:
  class HandleDeleter {
  public:
    HandleDeleter() : _default(false) {}
    HandleDeleter(const bool iDefault) : _default(iDefault) {}
    void operator()(uv_loop_t *iLoop);

  private:
    bool _default;
  };

  /**
   *  Default constructor
   */
  Loop();

public:
  Loop(const Loop &) = delete;
  void operator=(const Loop &) = delete;

  /** Create Loop instance.
   * @param iDefault True if the default loop should be used
   * @return A loop instance
   */
  static std::shared_ptr<Loop> Create();

  /** Get current event loop from current thread if any.
   * @return The event loop instance from the current thread if exists.
   */
  static std::shared_ptr<Loop> GetInstance();
  static std::shared_ptr<Loop> GetInstanceSafe();

  /** Get event loop instance from thread id.
   * @return The loop instance from the specified instance if exists.
   */
  static std::shared_ptr<Loop> GetInstance(const std::thread::id &iThreadId);

  /**
   *  Destructor
   */
  ~Loop();

  /**
   *  Returns internal handle for libuv functions.
   */
  uv_loop_t *get() { return _uv_loop.get(); }

  std::shared_ptr<Loop> getInstance() { return shared_from_this(); }

  /**
   * Returns true if the current thread is the same as event Loop thread;
   */
  bool isOnEventLoopThread() const;

  bool started() const { return _started; }

  std::thread::id getThreadId() const { return _threadId; }

  /**
   *  Runs the event Loop until the reference count drops to zero. Always returns zero.
   *  Internally, this function just calls uv_run() function.
   */
  bool run();

  /**
   *  Poll for new events once. Note that this function blocks if there are no pending events. Returns true when done
   * (no active handles
   *  or requests left), or non-zero if more events are expected (meaning you
   *  should run the event Loop again sometime in the future).
   *  Internally, this function just calls uv_run_once() function.
   */
  bool run_once();

  /**
   *  Poll for new events once but don't block if there are no pending events.
   *  Internally, this function just calls uv_run() with UV_RUN_NOWAIT. On macOS it doesn't when nothing is ready: there
   *  an empty kevent() with a zero timeout takes 15 us, against 0.5 us for the check (see ready()).
   */
  bool run_nowait();

  /**
   *  ...
   *  Internally, this function just calls uv_update_time() function.
   */
  void update_time();

  /**
   *  ...
   *  Internally, this function just calls uv_now() function.
   */
  uint64_t now();

  /** Queue a task to be executed by the event loop.
   * This is the only Loop method that can be called from any thread.
   * From the loop thread it is cheap: the task is executed in the same iteration, after the current callbacks.
   */
  void post(std::function<void()> iTask);

  /** Don't sleep when there is nothing to do. It avoids the wakeup time of the thread, but uses 100% of one CPU.
   */
  void setBusyPoll(const bool iEnable) { _busyPoll = iEnable; }

private:
  static void Register(std::shared_ptr<Loop> iLoop);

  std::unique_ptr<uv_loop_t, HandleDeleter> _uv_loop;
  std::atomic<bool> _started;
  std::atomic<std::thread::id> _threadId;
  std::atomic<std::thread::id> _registeredThreadId; // thread that finds this loop with GetInstance()

  bool runMode(uv_run_mode iMode);
  /// For UV_RUN_NOWAIT: whether uv_run() has something to do. Without a cheaper check than libuv's poll, always true
  bool ready();
  bool hasTasks();
  void drainTasks();
  void takeRemoteTasks();

  // Handle used to wake up the loop. Creating uv_async_t objects is not thread safe, sending is.
  uv_async_t _wakeup;
  std::mutex _tasksMutex;
  std::vector<std::function<void()>> _remoteTasks; // protected by the mutex
  std::deque<std::function<void()>> _tasks;        // used only by the loop thread
  uv_check_t _afterPoll;
  uv_prepare_t _beforePoll;
  bool _busyPoll;
#ifdef __APPLE__
  int _probe = -1; // a kqueue that watches the loop's one, see ready(); -2: it can't
#endif
};

/**
 *  Starts the default Loop.
 */
bool run();

/**
 *  Polls for new events once for the default Loop.
 *  Note that this function blocks if there are no pending events. Returns true when done (no active handles
 *  or requests left), or non-zero if more events are expected (meaning you
 *  should run the event Loop again sometime in the future).
 */
bool run_once();

/**
 *  Polls for new events once but don't block if there are no pending events for the default Loop.
 */
bool run_nowait();

} /* namespace native */

#endif /* __NATIVE_LOOP_HPP__ */
