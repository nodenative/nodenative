#include "native/engine/EngineThread.hpp"
#include "native/Loop.hpp"
#include "native/Timer.hpp"
#include "native/util/Cpu.hpp"
#include "native/util/ThreadAffinity.hpp"

#include <algorithm>
#include <chrono>
#include <future>

namespace native::engine {

namespace {

/// While a libuv thread spins, its loop runs this often (timers, tasks posted from other threads); its pollers run in
/// every round. A message took 0.42-0.50 us at p50 with the loop in every round, 0.28-0.34 us every 2 us, and
/// 0.18-0.20 us every 10 us, as with a busy thread (doc/benchmarks.md, between threads)
constexpr std::chrono::microseconds SpinLoopEvery{10};

} // namespace

EngineThread::EngineThread(std::string name, ThreadOptions options, log::Logger *logger)
    : _name(std::move(name)), _options(options), _logger(logger) {}

EngineThread::~EngineThread() { stop(); }

uint64_t EngineThread::addPoller(Poller poller, bool periodic) {
  const uint64_t id = _nextId++;
  _pollers.push_back({id, std::move(poller), periodic});
  if (periodic) {
    ++_periodic;
    armTimer();
  }
  return id;
}

void EngineThread::removePoller(uint64_t id) {
  for (size_t i = 0; i < _pollers.size(); ++i) {
    Entry &entry = _pollers[i];
    if (entry.id != id || !entry.poller) {
      continue;
    }
    if (entry.periodic) {
      --_periodic;
      armTimer();
    }
    if (_iterating) {
      entry.poller = nullptr; // runPollers() removes it after the round
      _removed = true;
    } else {
      _pollers.erase(_pollers.begin() + ptrdiff_t(i));
    }
    return;
  }
}

void EngineThread::armTimer() {
  if (_options.mode != ThreadMode::Libuv || !_running) {
    return; // run() arms it
  }
  const bool arm = _periodic > 0;
  if (arm == _timerArmed) {
    return;
  }
  _timerArmed = arm;
  if (!arm) {
    uv_timer_stop(&_timer);
    return;
  }
  const auto ms =
      uint64_t(std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(_options.interval).count()));
  uv_timer_start(&_timer, [](uv_timer_t *) {}, ms, ms); // the pollers run after each event of the loop
}

bool EngineThread::runPollers() {
  bool worked = false;
  _iterating = true;
  // By index: a poller may add others
  for (size_t i = 0; i < _pollers.size(); ++i) {
    if (_pollers[i].poller) {
      const Poller &poller = _pollers[i].poller;
      worked = poller() || worked;
    }
  }
  _iterating = false;
  if (_removed) {
    _removed = false;
    std::erase_if(_pollers, [](const Entry &entry) { return !entry.poller; });
  }
  return worked;
}

EngineThread::Watch &EngineThread::watchOf(int fd) {
  for (const std::unique_ptr<Watch> &watch : _watches) {
    if (watch->fd == fd) {
      return *watch;
    }
  }
  _watches.push_back(std::make_unique<Watch>(Watch{fd, false, false, {}, nullptr}));
  return *_watches.back();
}

void EngineThread::watch(int fd, bool readable, bool writable) {
  Watch &watch = watchOf(fd);
  watch.readable = readable;
  watch.writable = writable;
  apply(watch);
}

void EngineThread::onReadable(int fd, std::function<void()> callback) {
  Watch &watch = watchOf(fd);
  watch.onReadable = std::move(callback);
  apply(watch);
}

void EngineThread::apply(Watch &watch) {
  if (_options.mode != ThreadMode::Libuv || !_running) {
    return; // run() creates the polls
  }
  if (watch.poll == nullptr) {
    watch.poll = new uv_poll_t;
    uv_poll_init_socket(_loop->get(), watch.poll, watch.fd);
    watch.poll->data = &watch;
  }
  const int events = (watch.readable || watch.onReadable ? UV_READABLE : 0) | (watch.writable ? UV_WRITABLE : 0);
  if (events == 0) {
    uv_poll_stop(watch.poll);
    return;
  }
  uv_poll_start(watch.poll, events, [](uv_poll_t *poll, int status, int events) {
    auto *watch = static_cast<Watch *>(poll->data);
    if (watch != nullptr && watch->onReadable && (status < 0 || (events & UV_READABLE) != 0)) {
      const std::function<void()> callback = watch->onReadable; // it may unwatch, which frees watch
      callback();
    }
  });
}

void EngineThread::unwatch(int fd) {
  for (auto it = _watches.begin(); it != _watches.end(); ++it) {
    if ((*it)->fd != fd) {
      continue;
    }
    if (uv_poll_t *poll = (*it)->poll) {
      uv_poll_stop(poll);
      poll->data = nullptr;
      uv_close(reinterpret_cast<uv_handle_t *>(poll),
               [](uv_handle_t *handle) { delete reinterpret_cast<uv_poll_t *>(handle); });
    }
    _watches.erase(it);
    return;
  }
}

void EngineThread::pollReadable() {
  _readableFds.clear();
  for (const std::unique_ptr<Watch> &watch : _watches) {
    if (watch->onReadable) {
      _readableFds.push_back(watch->fd);
    }
  }
  for (int fd : _readableFds) { // a callback may unwatch any socket
    for (const std::unique_ptr<Watch> &watch : _watches) {
      if (watch->fd == fd) {
        const std::function<void()> callback = watch->onReadable;
        callback();
        break;
      }
    }
  }
}

std::shared_ptr<Timer> EngineThread::startTimer(util::NanoDuration period, std::function<void()> f) {
  const auto ms = uint64_t(std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::milliseconds>(period).count()));
  std::shared_ptr<Timer> timer = Timer::Create(_loop, std::move(f));
  timer->start(ms, ms);
  return timer;
}

void EngineThread::call(const std::function<void()> &f) {
  if (!started() || onThread()) {
    f();
    return;
  }
  // The error goes in the caller's variable, not in the promise: this thread must hold no reference to it once the
  // caller wakes up. set_exception() drops its own copy after the caller may have freed the exception, and the
  // reference count, in libstdc++, is hidden from ThreadSanitizer.
  std::promise<void> done;
  std::exception_ptr error;
  _loop->post([&f, &done, &error]() {
    try {
      f();
    } catch (...) {
      error = std::current_exception();
    }
    done.set_value();
  });
  done.get_future().get();
  if (error) {
    std::rethrow_exception(error);
  }
}

void EngineThread::start() {
  if (started()) {
    return;
  }
  _stop.store(false, std::memory_order_relaxed);
  _stopSent.store(false, std::memory_order_relaxed);
  std::promise<void> running;
  _thread = std::thread([this, &running] {
    try {
      // On the thread: Loop::GetInstance() of the thread gives it, and the caller's loop stays its own
      _loop = Loop::Create();
      uv_async_init(_loop->get(), &_async, [](uv_async_t *) {});
      uv_timer_init(_loop->get(), &_timer);
    } catch (...) {
      running.set_exception(std::current_exception());
      return;
    }
    _threadId.store(std::this_thread::get_id(), std::memory_order_relaxed);
    running.set_value();
    run();
  });
  try {
    running.get_future().get(); // loop() and onThread() are right from now
  } catch (...) {
    _thread.join();
    throw;
  }
}

void EngineThread::stop() {
  if (!_thread.joinable()) {
    return;
  }
  _stop.store(true, std::memory_order_release);
  uv_async_send(&_async);
  _stopSent.store(true, std::memory_order_release); // the thread may close the handle now: see drain()
  _thread.join();
  _threadId.store({}, std::memory_order_relaxed);
}

void EngineThread::run() {
  util::setThreadName(_name);
  if (_options.cpu >= 0) {
    if (const std::error_code error = util::pinThread(unsigned(_options.cpu))) {
      NN_LOG_WARNING(_logger, "thread {} runs unpinned: cpu {}: {}", _name, _options.cpu, error.message());
    }
  }
  _running = true;
  for (const std::unique_ptr<Watch> &watch : _watches) {
    apply(*watch);
  }
  armTimer();
  // The loop runs once first: the tasks posted before the start (phases)
  _loop->run_nowait();
  const auto every = std::chrono::duration_cast<std::chrono::steady_clock::duration>(_options.interval);
  auto nextLoop = std::chrono::steady_clock::now();
  auto nextPoll = nextLoop;
  const auto spin = std::chrono::duration_cast<std::chrono::steady_clock::duration>(_options.spin);
  bool spinning = false; // libuv: a round had work less than spin ago
  std::chrono::steady_clock::time_point spinEnd{};
  std::chrono::steady_clock::time_point spinLoop{};
  while (!_stop.load(std::memory_order_acquire)) {
    const bool worked = runPollers();
    if (_options.mode == ThreadMode::Busy) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= nextLoop) {
        _loop->run_nowait();
        nextLoop = now + every;
      }
      if (now >= nextPoll) {
        pollReadable();
        nextPoll = now + std::chrono::milliseconds(1);
      } else if (!worked) {
        util::cpuRelax();
      }
      continue;
    }
    if (worked) {
      _loop->run_nowait();
      spinning = spin.count() > 0;
      spinEnd = {}; // from the next round without work
      continue;
    }
    if (spinning) {
      // No clock read in the rounds with work: the spin counts from the first round without
      const auto now = std::chrono::steady_clock::now();
      if (spinEnd == std::chrono::steady_clock::time_point{}) {
        spinEnd = now + spin;
      }
      if (now < spinEnd) {
        if (now >= spinLoop) {
          _loop->run_nowait();
          spinLoop = now + SpinLoopEvery;
        }
        util::cpuRelax();
        continue;
      }
      spinning = false;
    }
    // Sleep, unless a publisher put something in while this thread said it sleeps: see wake()
    _sleeping.store(true, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!runPollers() && !_stop.load(std::memory_order_acquire)) {
      _loop->run_once();
    }
    _sleeping.store(false, std::memory_order_relaxed);
  }
  drain();
}

void EngineThread::drain() {
  while (!_watches.empty()) {
    unwatch(_watches.back()->fd);
  }
  _pollers.clear();
  _periodic = 0;
  _running = false;
  while (!_stopSent.load(std::memory_order_acquire)) {
    std::this_thread::yield(); // stop() is still in uv_async_send()
  }
  uv_close(reinterpret_cast<uv_handle_t *>(&_timer), nullptr);
  uv_close(reinterpret_cast<uv_handle_t *>(&_async), nullptr);
  // What the nodes closed in their stop phases finishes closing; a handle left open would keep the loop forever
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (uv_loop_alive(_loop->get()) != 0) {
    if (std::chrono::steady_clock::now() >= deadline) {
      std::string open;
      uv_walk(
          _loop->get(),
          [](uv_handle_t *handle, void *text) {
            if (uv_is_active(handle) != 0 && uv_has_ref(handle) != 0) {
              auto &names = *static_cast<std::string *>(text);
              names += (names.empty() ? "" : ", ") + std::string(uv_handle_type_name(uv_handle_get_type(handle)));
            }
          },
          &open);
      NN_LOG_WARNING(_logger, "thread {} stops with handles its nodes left open: {}", _name, open);
      break;
    }
    if (_loop->run_nowait()) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1)); // a close in progress: not on a path that matters
  }
  _loop->run_nowait(); // the tasks posted last
}

} // namespace native::engine
