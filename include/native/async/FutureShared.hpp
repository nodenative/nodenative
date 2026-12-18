#ifndef __NATIVE_ASYNC_FEATURESHARED_HPP__
#define __NATIVE_ASYNC_FEATURESHARED_HPP__

#include "../Loop.hpp"
#include "./FutureSharedResolver.hpp"
#include "ActionCallback.hpp"
#include "ActionCallbackError.hpp"
#include "ActionCallbackFinally.hpp"

#include <atomic>
#include <memory>
#include <vector>

namespace native {

template <class R> class FutureShared : public std::enable_shared_from_this<FutureShared<R>> {
private:
  std::shared_ptr<Loop> _loop;
  ResolverSlot<R> _resolver;
  /// Callbacks waiting for the result. Most futures have one, it doesn't need the vector.
  std::shared_ptr<ActionCallbackBase<R>> _action;
  std::vector<std::shared_ptr<ActionCallbackBase<R>>> _moreActions;

  void runActions();
  void addAction(std::shared_ptr<ActionCallbackBase<R>> iAction);

public:
  typedef R result_type;

  FutureShared() = delete;
  FutureShared(const FutureShared<R> &) = delete;
  /// Use Create()
  explicit FutureShared(std::shared_ptr<Loop> iLoop) : _loop(std::move(iLoop)) {}

  static std::shared_ptr<FutureShared<R>> Create(std::shared_ptr<Loop> iLoop);

  void resolve(R iVal);
  void reject(const FutureError &iError);

  std::shared_ptr<Loop> getLoop() const { return _loop; }

  /// The result is available. It can be used only on the event loop thread
  bool isReady() const { return _resolver && _loop->isOnEventLoopThread(); }
  const FutureError *getError() const { return _resolver->getError(); }
  const std::remove_reference_t<R> *getValue() const { return _resolver->getValue(); }

  template <class F, typename... Args>
  std::shared_ptr<
      FutureShared<typename ActionCallbackP1<std::invoke_result_t<F, R, Args...>, R, Args...>::ResultType>>
  then(F &&f, Args &&... args);

  template <class F, typename... Args> std::shared_ptr<FutureShared<R>> error(F &&f, Args &&... args);

  template <class F, typename... Args>
  std::shared_ptr<
      FutureShared<typename ActionCallbackFinallyP1<std::invoke_result_t<F, Args...>, R, Args...>::ResultType>>
  finally(F &&f, Args &&... args);
};

template <> class FutureShared<void> : public std::enable_shared_from_this<FutureShared<void>> {
private:
  std::shared_ptr<Loop> _loop;
  ResolverSlot<void> _resolver;
  /// Callbacks waiting for the result. Most futures have one, it doesn't need the vector.
  std::shared_ptr<ActionCallbackBase<void>> _action;
  std::vector<std::shared_ptr<ActionCallbackBase<void>>> _moreActions;

  void runActions();
  void addAction(std::shared_ptr<ActionCallbackBase<void>> iAction);

public:
  typedef void result_type;

  FutureShared() = delete;
  FutureShared(const FutureShared<void> &) = delete;
  /// Use Create()
  explicit FutureShared(std::shared_ptr<Loop> iLoop) : _loop(std::move(iLoop)) {}

  static std::shared_ptr<FutureShared<void>> Create(std::shared_ptr<Loop> iLoop);

  void resolve();
  void reject(const FutureError &iError);

  std::shared_ptr<Loop> getLoop() const { return _loop; }

  /// The result is available. It can be used only on the event loop thread
  bool isReady() const { return _resolver && _loop->isOnEventLoopThread(); }
  const FutureError *getError() const { return _resolver->getError(); }

  template <class F, typename... Args>
  std::shared_ptr<FutureShared<typename ActionCallback<std::invoke_result_t<F, Args...>, Args...>::ResultType>>
  then(F &&f, Args &&... args);

  template <class F, typename... Args> std::shared_ptr<FutureShared<void>> error(F &&f, Args &&... args);

  template <class F, typename... Args>
  std::shared_ptr<
      FutureShared<typename ActionCallbackFinally<std::invoke_result_t<F, Args...>, Args...>::ResultType>>
  finally(F &&f, Args &&... args);
};

} /* namespace native */

#endif // __NATIVE_ASYNC_FEATURESHARED_HPP__
