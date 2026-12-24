#include "native/Loop.hpp"
#include "native/Error.hpp"
#include "native/helper/trace.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>

#ifndef _WIN32
#include <csignal>

#ifdef __APPLE__
#include <sys/event.h>
#include <unistd.h>
#endif
#endif

namespace {

// TODO: move to std::shared_mutex
class RWLock {
public:
  RWLock() { uv_rwlock_init(&_lock); }
  ~RWLock() { uv_rwlock_destroy(&_lock); }
  RWLock(const RWLock &) = delete;
  RWLock operator=(const RWLock &) = delete;

  // RW
  void lock() { uv_rwlock_wrlock(&_lock); }
  bool try_lock() { return uv_rwlock_trywrlock(&_lock) == 0; }
  void unlock() { uv_rwlock_wrunlock(&_lock); }

  // R
  void lock_shared() { uv_rwlock_rdlock(&_lock); }
  bool try_lock_shared() { return uv_rwlock_tryrdlock(&_lock) == 0; }
  void unlock_shared() { uv_rwlock_rdunlock(&_lock); }

private:
  uv_rwlock_t _lock;
};

typedef std::map<std::thread::id, std::weak_ptr<native::Loop>> LoopMapType;
LoopMapType _loopMap;
RWLock _mutexloopMap;

bool deregisterLoop(native::Loop *iLoopPtr) {
  std::unique_lock<RWLock> lock(_mutexloopMap);
  for (LoopMapType::iterator it = _loopMap.begin(); it != _loopMap.end(); ++it) {
    if (!it->second.expired() && it->second.lock().get() == iLoopPtr) {
      _loopMap.erase(it);
      return true;
    }
  }

  return false;
}

void initUv() {
  static std::once_flag initialized;
  std::call_once(initialized, []() {
    // Make inherited handles noninheritable.
    uv_disable_stdio_inheritance();
#ifndef _WIN32
    // On Linux a write to a socket closed by the peer raises SIGPIPE, which ends the process; libuv leaves it to the
    // application. Ignore it like node.js does, the write then fails with EPIPE. Keep a handler set by the application.
    struct sigaction current {};
    if (sigaction(SIGPIPE, nullptr, &current) == 0 && current.sa_handler == SIG_DFL) {
      std::signal(SIGPIPE, SIG_IGN);
    }
#endif
  });
}

/// Loop of the current thread, to avoid the lock that is shared by all threads
thread_local std::weak_ptr<native::Loop> _currentLoop;

} /* namespace */

namespace native {

void Loop::HandleDeleter::operator()(uv_loop_t *iLoop) {
  NNATIVE_DEBUG("destroying Loop.." << iLoop << ", default: " << _default);
  // Close everything that is still open, otherwise uv_loop_close() returns UV_EBUSY forever.
  while (uv_loop_close(iLoop) == UV_EBUSY) {
    uv_walk(iLoop,
            [](uv_handle_t *handle, void *) {
              if (!uv_is_closing(handle)) {
                uv_close(handle, nullptr);
              }
            },
            nullptr);
    uv_run(iLoop, UV_RUN_ONCE);
  }

  if (!_default) {
    delete iLoop;
  }
}

void Loop::Register(std::shared_ptr<Loop> iLoop) {
  const std::thread::id threadId = std::this_thread::get_id();
  if (iLoop->_registeredThreadId == threadId && _currentLoop.lock() == iLoop) {
    return;
  }
  deregisterLoop(iLoop.get());
  iLoop->_registeredThreadId = threadId;
  _currentLoop = iLoop;
  std::unique_lock<RWLock> lock(_mutexloopMap);
  _loopMap[threadId] = iLoop;
}

std::shared_ptr<Loop> Loop::Create() {
  NNATIVE_FCALL();
  initUv();

  std::shared_ptr<Loop> instance(new Loop());

  // Register loop in the current thread
  Register(instance);

  return instance;
}

std::shared_ptr<Loop> Loop::GetInstance() {
  NNATIVE_FCALL();
  std::shared_ptr<Loop> loop = _currentLoop.lock();
  // It may have been started later on other thread
  return loop && loop->_registeredThreadId == std::this_thread::get_id() ? loop : std::shared_ptr<Loop>();
}

std::shared_ptr<Loop> Loop::GetInstanceSafe() {
  NNATIVE_FCALL();
  std::shared_ptr<Loop> instance = Loop::GetInstance();
  NNATIVE_ASSERT(instance);
  return instance;
}

std::shared_ptr<Loop> Loop::GetInstance(const std::thread::id &iThreadId) {
  NNATIVE_FCALL();
  std::shared_lock<RWLock> lock(_mutexloopMap);
  LoopMapType::iterator it = _loopMap.find(iThreadId);
  if (it != _loopMap.end() && !it->second.expired()) {
    return it->second.lock();
  }
  return std::shared_ptr<Loop>();
}

bool Loop::isOnEventLoopThread() const {
  return (!this->started() || (this->getThreadId() == std::this_thread::get_id()));
}

Loop::Loop() : _started(false), _busyPoll(false) {
  NNATIVE_FCALL();
  std::unique_ptr<uv_loop_t> loopInstance(new uv_loop_t);
  if (uv_loop_init(loopInstance.get()) != 0) {
    throw Exception("uv_loop_init failed");
  }
  _uv_loop = std::unique_ptr<uv_loop_t, HandleDeleter>(loopInstance.release(), HandleDeleter());

  if (uv_async_init(_uv_loop.get(), &_wakeup, [](uv_async_t *handle) {
        static_cast<Loop *>(handle->data)->takeRemoteTasks();
      }) != 0) {
    throw Exception("uv_async_init failed");
  }
  _wakeup.data = this;
  // An idle loop should be able to finish. runMode() takes care about the queued tasks.
  uv_unref(reinterpret_cast<uv_handle_t *>(&_wakeup));

  // Execute the continuations immediately after the I/O callbacks, and never sleep while there is something to do
  uv_check_init(_uv_loop.get(), &_afterPoll);
  _afterPoll.data = this;
  uv_check_start(&_afterPoll, [](uv_check_t *handle) { static_cast<Loop *>(handle->data)->drainTasks(); });
  uv_unref(reinterpret_cast<uv_handle_t *>(&_afterPoll));
  uv_prepare_init(_uv_loop.get(), &_beforePoll);
  _beforePoll.data = this;
  uv_prepare_start(&_beforePoll, [](uv_prepare_t *handle) {
    Loop *loop = static_cast<Loop *>(handle->data);
    loop->drainTasks();
    if (!loop->_tasks.empty()) {
      uv_async_send(&loop->_wakeup);
    }
  });
  uv_unref(reinterpret_cast<uv_handle_t *>(&_beforePoll));
}

Loop::~Loop() {
  deregisterLoop(this);
#ifdef __APPLE__
  if (_probe >= 0) {
    ::close(_probe);
  }
#endif
}

bool Loop::ready() {
#ifdef __APPLE__
  uv_loop_t *loop = _uv_loop.get();
  uv_update_time(loop);
  // Timers due, callbacks pending, handles closing, sockets not given to the kqueue yet
  if (uv_backend_timeout(loop) == 0) {
    return true;
  }
  if (_probe == -1) {
    _probe = kqueue();
    struct kevent64_s watch;
    EV_SET64(&watch, uv_backend_fd(loop), EVFILT_READ, EV_ADD, 0, 0, 0, 0, 0);
    if (_probe >= 0 && kevent64(_probe, &watch, 1, nullptr, 0, 0, nullptr) != 0) {
      ::close(_probe);
      _probe = -1;
    }
    if (_probe < 0) {
      _probe = -2;
    }
  }
  if (_probe < 0) {
    return true;
  }
  // The kqueue of the loop is readable when it has events. KEVENT_FLAG_IMMEDIATE returns at once, a zero timeout
  // makes kevent() wait for the next tick of the scheduler. The events stay in the loop's kqueue.
  struct kevent64_s event;
  return kevent64(_probe, nullptr, 0, &event, 1, KEVENT_FLAG_IMMEDIATE, nullptr) != 0;
#else
  return true;
#endif
}

void Loop::post(std::function<void()> iTask) {
  if (_started && _threadId.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
    _tasks.push_back(std::move(iTask));
    return;
  }

  {
    std::lock_guard<std::mutex> lock(_tasksMutex);
    _remoteTasks.push_back(std::move(iTask));
  }
  uv_async_send(&_wakeup);
}

void Loop::takeRemoteTasks() {
  std::lock_guard<std::mutex> lock(_tasksMutex);
  for (std::function<void()> &task : _remoteTasks) {
    _tasks.push_back(std::move(task));
  }
  _remoteTasks.clear();
}

bool Loop::hasTasks() {
  if (!_tasks.empty()) {
    return true;
  }
  std::lock_guard<std::mutex> lock(_tasksMutex);
  return !_remoteTasks.empty();
}

void Loop::drainTasks() {
  // The tasks may add other ones, the limit avoids that I/O is starved by an endless chain
  for (int i = 0; i < 10000 && !_tasks.empty(); ++i) {
    std::function<void()> task = std::move(_tasks.front());
    _tasks.pop_front();
    task();
  }
}

bool Loop::runMode(uv_run_mode iMode) {
  NNATIVE_FCALL();
  NNATIVE_ASSERT(_uv_loop);
  struct StartedGuard {
    std::atomic<bool> &started;
    ~StartedGuard() { started = false; }
  };

  _threadId = std::this_thread::get_id();
  _started = true;
  StartedGuard guard{_started};
  Register(getInstance());

  int result;
  do {
    uv_run_mode mode = iMode;
    if (hasTasks()) {
      takeRemoteTasks();
      // The wakeup handle is not referenced: do the queued work even if nothing else keeps the loop alive.
      drainTasks();
      if (mode == UV_RUN_ONCE) {
        mode = UV_RUN_NOWAIT; // progress was made, do not block
      }
    }
    if (_busyPoll && iMode == UV_RUN_DEFAULT) {
      do {
        result = ready() ? uv_run(_uv_loop.get(), UV_RUN_NOWAIT) : uv_loop_alive(_uv_loop.get());
      } while (result != 0);
    } else if (mode == UV_RUN_NOWAIT && !ready()) {
      result = uv_loop_alive(_uv_loop.get());
    } else {
      result = uv_run(_uv_loop.get(), mode);
    }
  } while (iMode == UV_RUN_DEFAULT && result == 0 && hasTasks());

  return result == 0 && !hasTasks();
}

bool Loop::run() { return runMode(UV_RUN_DEFAULT); }

bool Loop::run_once() { return runMode(UV_RUN_ONCE); }

bool Loop::run_nowait() { return runMode(UV_RUN_NOWAIT); }

void Loop::update_time() { uv_update_time(_uv_loop.get()); }

uint64_t Loop::now() { return uv_now(_uv_loop.get()); }

bool run() { return Loop::GetInstanceSafe()->run(); }

bool run_once() { return Loop::GetInstanceSafe()->run_once(); }

bool run_nowait() { return Loop::GetInstanceSafe()->run_nowait(); }

} /* namespace native */
