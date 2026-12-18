#ifndef __NATIVE_ASYNC_FEATURESHARED_IPP__
#define __NATIVE_ASYNC_FEATURESHARED_IPP__

#include "FutureShared.hpp"

#include <memory>

namespace native {

template <class R> std::shared_ptr<FutureShared<R>> FutureShared<R>::Create(std::shared_ptr<Loop> iLoop) {
  return std::make_shared<FutureShared<R>>(std::move(iLoop));
}

template <class R> void FutureShared<R>::resolve(R iVal) {
  NNATIVE_CHECK_LOOP_THREAD(this->_loop);
  if (this->_resolver) {
    throw PromiseAlreadySatisfied();
  }

  this->_resolver.template emplace<FutureSharedResolverValue<R>>(std::forward<R>(iVal));

  runActions();
}

template <class R> void FutureShared<R>::runActions() {
  // A resolved future doesn't keep its callbacks: the loop keeps them until they run. Kept, they would keep alive
  // everything they capture, also a cycle through a future returned by a callback.
  std::shared_ptr<ActionCallbackBase<R>> action = std::move(_action);
  std::vector<std::shared_ptr<ActionCallbackBase<R>>> actions;
  actions.swap(_moreActions);
  if (action) {
    _resolver->resolve(action);
  }
  for (const std::shared_ptr<ActionCallbackBase<R>> &other : actions) {
    _resolver->resolve(other);
  }
}

template <class R> void FutureShared<R>::addAction(std::shared_ptr<ActionCallbackBase<R>> iAction) {
  if (_resolver) {
    _resolver->resolve(iAction);
  } else if (!_action) {
    _action = std::move(iAction);
  } else {
    _moreActions.push_back(std::move(iAction));
  }
}

template <typename R> void FutureShared<R>::reject(const FutureError &iError) {
  NNATIVE_CHECK_LOOP_THREAD(this->_loop);
  if (this->_resolver) {
    throw PromiseAlreadySatisfied();
  }

  this->_resolver.template emplace<FutureSharedResolverError<R>>(iError);

  runActions();
}

template <class R>
template <class F, typename... Args>
std::shared_ptr<
    FutureShared<typename ActionCallbackP1<std::invoke_result_t<F, R, Args...>, R, Args...>::ResultType>>
FutureShared<R>::then(F &&f, Args &&... args) {
  using return_type = std::invoke_result_t<F, R, Args...>;
  std::shared_ptr<ActionCallbackP1<return_type, R, Args...>> action =
      ActionCallbackP1<return_type, R, Args...>::Create(_loop, std::forward<F>(f), std::forward<Args>(args)...);
  std::shared_ptr<
      FutureShared<typename ActionCallbackP1<std::invoke_result_t<F, R, Args...>, R, Args...>::ResultType>>
      currFuture = action->getFuture();

  if (!this->_loop->isOnEventLoopThread()) {
    // avoid race condition
    std::shared_ptr<FutureShared<R>> instance = this->shared_from_this();
    async(this->_loop, [instance, action]() {
      instance->addAction(action);
    });
  } else {
    addAction(action);
  }

  return currFuture;
}

template <class F, typename... Args>
std::shared_ptr<FutureShared<typename ActionCallback<std::invoke_result_t<F, Args...>, Args...>::ResultType>>
FutureShared<void>::then(F &&f, Args &&... args) {
  using return_type = std::invoke_result_t<F, Args...>;
  std::shared_ptr<ActionCallback<return_type, Args...>> action =
      ActionCallback<return_type, Args...>::Create(_loop, std::forward<F>(f), std::forward<Args>(args)...);
  auto currFuture = action->getFuture();

  if (!this->_loop->isOnEventLoopThread()) {
    // avoid race condition
    std::shared_ptr<FutureShared<void>> instance = this->shared_from_this();

    async(this->_loop, [instance, action]() {
      instance->addAction(action);
    });
  } else {
    addAction(action);
  }
  return currFuture;
}

template <class R>
template <class F, typename... Args>
std::shared_ptr<
    FutureShared<typename ActionCallbackFinallyP1<std::invoke_result_t<F, Args...>, R, Args...>::ResultType>>
FutureShared<R>::finally(F &&f, Args &&... args) {
  using return_type = std::invoke_result_t<F, Args...>;
  auto action =
      ActionCallbackFinallyP1<return_type, R, Args...>::Create(_loop, std::forward<F>(f), std::forward<Args>(args)...);
  auto currFuture = action->getFuture();

  if (!this->_loop->isOnEventLoopThread()) {
    // avoid race condition
    std::shared_ptr<FutureShared<R>> instance = this->shared_from_this();
    async(this->_loop, [instance, action]() {
      instance->addAction(action);
    });
  } else {
    addAction(action);
  }

  return currFuture;
}

template <class F, typename... Args>
std::shared_ptr<
    FutureShared<typename ActionCallbackFinally<std::invoke_result_t<F, Args...>, Args...>::ResultType>>
FutureShared<void>::finally(F &&f, Args &&... args) {
  using return_type = std::invoke_result_t<F, Args...>;
  auto action =
      ActionCallbackFinally<return_type, Args...>::Create(_loop, std::forward<F>(f), std::forward<Args>(args)...);
  auto currFuture = action->getFuture();

  if (!this->_loop->isOnEventLoopThread()) {
    // avoid race condition
    std::shared_ptr<FutureShared<void>> instance = this->shared_from_this();

    async(this->_loop, [instance, action]() {
      instance->addAction(action);
    });
  } else {
    addAction(action);
  }
  return currFuture;
}

template <class R>
template <class F, typename... Args>
std::shared_ptr<FutureShared<R>> FutureShared<R>::error(F &&f, Args &&... args) {
  std::shared_ptr<ActionCallbackErrorP1<R, Args...>> action =
      ActionCallbackErrorP1<R, Args...>::Create(_loop, std::forward<F>(f), std::forward<Args>(args)...);
  std::shared_ptr<FutureShared<R>> currFuture = action->getFuture();

  if (!this->_loop->isOnEventLoopThread()) {
    // avoid race condition
    std::shared_ptr<FutureShared<R>> instance = this->shared_from_this();

    async(this->_loop, [instance, action]() {
      instance->addAction(action);
    });
  } else {
    addAction(action);
  }

  return currFuture;
}

template <class F, typename... Args>
std::shared_ptr<FutureShared<void>> FutureShared<void>::error(F &&f, Args &&... args) {
  std::shared_ptr<ActionCallbackError<Args...>> action =
      ActionCallbackError<Args...>::Create(_loop, std::forward<F>(f), std::forward<Args>(args)...);
  std::shared_ptr<FutureShared<void>> currFuture = action->getFuture();

  if (!this->_loop->isOnEventLoopThread()) {
    // avoid race condition
    std::shared_ptr<FutureShared<void>> instance = this->shared_from_this();
    async(this->_loop, [instance, action]() {
      instance->addAction(action);
    });
  } else {
    addAction(action);
  }

  return currFuture;
}

} /* namespace native */

#endif // __NATIVE_ASYNC_FEATURESHARED_IPP__
