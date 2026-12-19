#ifndef __NATIVE_ASYNC_COROUTINE_HPP__
#define __NATIVE_ASYNC_COROUTINE_HPP__

#include "../async.hpp"

#include <coroutine>
#include <optional>
#include <type_traits>

/** C++20 coroutines support:
 * - `co_await` can be used with any Future. A rejected Future throws FutureError
 * - a function that returns Future<R> can be a coroutine. An exception rejects the Future
 *
 * The coroutine starts immediately. Its Future belongs to the first argument of type std::shared_ptr<Loop>, or to the
 * loop of the current thread if there is no such argument. It continues on the loop of the awaited Future.
 *
 * Note: take the arguments by value. The captures of a lambda live as long as the lambda itself.
 */

namespace native {

namespace internal {

template <typename R> class FutureAwaiter {
  static_assert(!std::is_reference<R>::value, "co_await doesn't support references, use a pointer");

public:
  explicit FutureAwaiter(const Future<R> &iFuture) : _future(iFuture) {}

  bool await_ready() {
    const std::shared_ptr<FutureShared<R>> shared = _future.getFutureShared();
    if (!shared->isReady()) {
      return false;
    }
    if (const FutureError *error = shared->getError()) {
      _error.emplace(*error);
    } else {
      _value.emplace(*shared->getValue());
    }
    return true;
  }

  void await_suspend(std::coroutine_handle<> iHandle) {
    // This object may be destroyed by resume()
    _future
        .then([this, iHandle](R iValue) {
          _value.emplace(std::move(iValue));
          iHandle.resume();
        })
        .error([this, iHandle](const FutureError &iError) {
          _error.emplace(iError);
          iHandle.resume();
        });
  }

  R await_resume() {
    if (_error) {
      throw FutureError(*_error);
    }
    return std::move(*_value);
  }

private:
  Future<R> _future;
  std::optional<R> _value;
  std::optional<FutureError> _error;
};

template <> class FutureAwaiter<void> {
public:
  explicit FutureAwaiter(const Future<void> &iFuture) : _future(iFuture) {}

  bool await_ready() {
    const std::shared_ptr<FutureShared<void>> shared = _future.getFutureShared();
    if (!shared->isReady()) {
      return false;
    }
    if (const FutureError *error = shared->getError()) {
      _error.emplace(*error);
    }
    return true;
  }

  void await_suspend(std::coroutine_handle<> iHandle) {
    _future.then([iHandle]() { iHandle.resume(); }).error([this, iHandle](const FutureError &iError) {
      _error.emplace(iError);
      iHandle.resume();
    });
  }

  void await_resume() {
    if (_error) {
      throw FutureError(*_error);
    }
  }

private:
  Future<void> _future;
  std::optional<FutureError> _error;
};

inline std::shared_ptr<Loop> findLoop() { return Loop::GetInstanceSafe(); }

template <typename Arg, typename... Args>
std::shared_ptr<Loop> findLoop(const Arg &iArg, const Args &... iArgs) {
  if constexpr (std::is_convertible<const Arg &, std::shared_ptr<Loop>>::value && !std::is_null_pointer<Arg>::value) {
    return iArg;
  } else {
    return findLoop(iArgs...);
  }
}

template <typename R> class CoroutineBase {
public:
  Future<R> get_return_object() { return _promise.getFuture(); }
  std::suspend_never initial_suspend() const noexcept { return {}; }
  std::suspend_never final_suspend() const noexcept { return {}; }
  void unhandled_exception() { _promise.reject(FutureError::FromCurrentException()); }

protected:
  explicit CoroutineBase(std::shared_ptr<Loop> iLoop) : _promise(iLoop) {}
  Promise<R> _promise;
};

template <typename R> class CoroutinePromise : public CoroutineBase<R> {
public:
  template <typename... Args>
  explicit CoroutinePromise(const Args &... iArgs) : CoroutineBase<R>(findLoop(iArgs...)) {}
  void return_value(R iValue) { this->_promise.resolve(std::forward<R>(iValue)); }
};

template <> class CoroutinePromise<void> : public CoroutineBase<void> {
public:
  template <typename... Args>
  explicit CoroutinePromise(const Args &... iArgs) : CoroutineBase<void>(findLoop(iArgs...)) {}
  void return_void() { this->_promise.resolve(); }
};

} /* namespace internal */

template <typename R> internal::FutureAwaiter<R> operator co_await(const Future<R> &iFuture) {
  return internal::FutureAwaiter<R>(iFuture);
}

} /* namespace native */

template <typename R, typename... Args> struct std::coroutine_traits<native::Future<R>, Args...> {
  using promise_type = native::internal::CoroutinePromise<R>;
};

#endif /* __NATIVE_ASYNC_COROUTINE_HPP__ */
