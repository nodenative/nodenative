#ifndef __NATIVE_ASYNC_ACTIONCALLBACK_IPP__
#define __NATIVE_ASYNC_ACTIONCALLBACK_IPP__

/*-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.
 * Propose :
 * -.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.-.*/

#include "./ActionCallback.hpp"
#include "./Future.hpp"

namespace native {

template <typename R, typename... Args>
std::shared_ptr<ActionCallback<R, Args...>>
ActionCallback<R, Args...>::Create(std::shared_ptr<Loop> iLoop, std::function<R(Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallback<R, Args...>>(
      new ActionCallback<R, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename R, typename... Args>
std::shared_ptr<ActionCallback<Future<R>, Args...>> ActionCallback<Future<R>, Args...>::Create(
    std::shared_ptr<Loop> iLoop, std::function<Future<R>(Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallback<Future<R>, Args...>>(
      new ActionCallback<Future<R>, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename... Args>
std::shared_ptr<ActionCallback<Future<void>, Args...>> ActionCallback<Future<void>, Args...>::Create(
    std::shared_ptr<Loop> iLoop, std::function<Future<void>(Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallback<Future<void>, Args...>>(
      new ActionCallback<Future<void>, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename... Args>
std::shared_ptr<ActionCallback<void, Args...>>
ActionCallback<void, Args...>::Create(std::shared_ptr<Loop> iLoop, std::function<void(Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallback<void, Args...>>(
      new ActionCallback<void, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename R, typename P, typename... Args>
std::shared_ptr<ActionCallbackP1<R, P, Args...>>
ActionCallbackP1<R, P, Args...>::Create(std::shared_ptr<Loop> iLoop, std::function<R(P, Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallbackP1<R, P, Args...>>(
      new ActionCallbackP1<R, P, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename R, typename P, typename... Args>
std::shared_ptr<ActionCallbackP1<Future<R>, P, Args...>> ActionCallbackP1<Future<R>, P, Args...>::Create(
    std::shared_ptr<Loop> iLoop, std::function<Future<R>(P, Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallbackP1<Future<R>, P, Args...>>(
      new ActionCallbackP1<Future<R>, P, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename P, typename... Args>
std::shared_ptr<ActionCallbackP1<Future<void>, P, Args...>> ActionCallbackP1<Future<void>, P, Args...>::Create(
    std::shared_ptr<Loop> iLoop, std::function<Future<void>(P, Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallbackP1<Future<void>, P, Args...>>(
      new ActionCallbackP1<Future<void>, P, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename P, typename... Args>
std::shared_ptr<ActionCallbackP1<void, P, Args...>> ActionCallbackP1<void, P, Args...>::Create(
    std::shared_ptr<Loop> iLoop, std::function<void(P, Args...)> f, Args &&... args) {
  return std::shared_ptr<ActionCallbackP1<void, P, Args...>>(
      new ActionCallbackP1<void, P, Args...>(iLoop, f, std::forward<Args>(args)...));
}

template <typename R, typename... Args>
ActionCallback<R, Args...>::ActionCallback(std::shared_ptr<Loop> iLoop, std::function<R(Args...)> f, Args &&... args)
    : ActionCallbackBase<void>(iLoop), _f(f), _args(std::forward<Args>(args)...),
      _future(FutureShared<R>::Create(iLoop)) {}

template <typename R, typename... Args>
ActionCallback<Future<R>, Args...>::ActionCallback(std::shared_ptr<Loop> iLoop,
                                                   std::function<Future<R>(Args...)> f,
                                                   Args &&... args)
    : ActionCallbackBase<void>(iLoop), _f(f), _args(std::forward<Args>(args)...),
      _future(FutureShared<R>::Create(iLoop)) {}

template <typename... Args>
ActionCallback<Future<void>, Args...>::ActionCallback(std::shared_ptr<Loop> iLoop,
                                                      std::function<Future<void>(Args...)> f,
                                                      Args &&... args)
    : ActionCallbackBase<void>(iLoop), _f(f), _args(std::forward<Args>(args)...),
      _future(FutureShared<void>::Create(iLoop)) {}

template <typename... Args>
ActionCallback<void, Args...>::ActionCallback(std::shared_ptr<Loop> iLoop,
                                              std::function<void(Args...)> f,
                                              Args &&... args)
    : ActionCallbackBase<void>(iLoop), _f(f), _args(std::forward<Args>(args)...),
      _future(FutureShared<void>::Create(iLoop)) {}

template <typename R, typename P, typename... Args>
ActionCallbackP1<R, P, Args...>::ActionCallbackP1(std::shared_ptr<Loop> iLoop,
                                                  std::function<R(P, Args...)> f,
                                                  Args &&... args)
    : ActionCallbackBase<P>(iLoop), _f(f), _args(std::forward<Args>(args)...), _future(FutureShared<R>::Create(iLoop)) {
}

template <typename R, typename P, typename... Args>
ActionCallbackP1<Future<R>, P, Args...>::ActionCallbackP1(std::shared_ptr<Loop> iLoop,
                                                          std::function<Future<R>(P, Args...)> f,
                                                          Args &&... args)
    : ActionCallbackBase<P>(iLoop), _f(f), _args(std::forward<Args>(args)...), _future(FutureShared<R>::Create(iLoop)) {
}

template <typename P, typename... Args>
ActionCallbackP1<Future<void>, P, Args...>::ActionCallbackP1(std::shared_ptr<Loop> iLoop,
                                                             std::function<Future<void>(P, Args...)> f,
                                                             Args &&... args)
    : ActionCallbackBase<P>(iLoop), _f(f), _args(std::forward<Args>(args)...),
      _future(FutureShared<void>::Create(iLoop)) {}

template <typename P, typename... Args>
ActionCallbackP1<void, P, Args...>::ActionCallbackP1(std::shared_ptr<Loop> iLoop,
                                                     std::function<void(P, Args...)> f,
                                                     Args &&... args)
    : ActionCallbackBase<P>(iLoop), _f(f), _args(std::forward<Args>(args)...),
      _future(FutureShared<void>::Create(iLoop)) {}

template <typename R, typename... Args> std::shared_ptr<FutureShared<R>> ActionCallback<R, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename R, typename... Args>
std::shared_ptr<FutureShared<R>> ActionCallback<Future<R>, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename... Args> std::shared_ptr<FutureShared<void>> ActionCallback<Future<void>, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename... Args> std::shared_ptr<FutureShared<void>> ActionCallback<void, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename R, typename P, typename... Args>
std::shared_ptr<FutureShared<R>> ActionCallbackP1<R, P, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename R, typename P, typename... Args>
std::shared_ptr<FutureShared<R>> ActionCallbackP1<Future<R>, P, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename P, typename... Args>
std::shared_ptr<FutureShared<void>> ActionCallbackP1<Future<void>, P, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename P, typename... Args>
std::shared_ptr<FutureShared<void>> ActionCallbackP1<void, P, Args...>::getFuture() {
  NNATIVE_ASSERT(this->_future);
  return this->_future;
}

template <typename R, typename... Args>
template <std::size_t... Is>
void ActionCallback<R, Args...>::callFn(helper::TemplateSeqInd<Is...>) {
  try {
    this->getFuture()->resolve(this->_f(std::get<Is>(this->_args)...));
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename R, typename... Args>
template <std::size_t... Is>
void ActionCallback<Future<R>, Args...>::callFn(helper::TemplateSeqInd<Is...>) {
  std::shared_ptr<ActionCallbackBase<void>> iInstance = this->getInstance();
  try {
    this->_f(std::get<Is>(this->_args)...)
        .template then<std::function<void(R)>>([iInstance](R &&r) {
          ActionCallback<Future<R>, Args...> *currPtr =
              static_cast<ActionCallback<Future<R>, Args...> *>(iInstance.get());
          currPtr->getFuture()->resolve(std::forward<R>(r));
        })
        .template error<std::function<void(const FutureError &)>>([iInstance](const FutureError &iError) {
          ActionCallback<Future<R>, Args...> *currPtr =
              static_cast<ActionCallback<Future<R>, Args...> *>(iInstance.get());
          currPtr->getFuture()->reject(iError);
        });
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename... Args>
template <std::size_t... Is>
void ActionCallback<Future<void>, Args...>::callFn(helper::TemplateSeqInd<Is...>) {
  std::shared_ptr<ActionCallbackBase<void>> iInstance = this->getInstance();
  try {
    this->_f(std::get<Is>(this->_args)...)
        .template then<std::function<void()>>([iInstance]() {
          ActionCallback<Future<void>, Args...> *currPtr =
              static_cast<ActionCallback<Future<void>, Args...> *>(iInstance.get());
          currPtr->getFuture()->resolve();
        })
        .template error<std::function<void(const FutureError &)>>([iInstance](const FutureError &iError) {
          ActionCallback<Future<void>, Args...> *currPtr =
              static_cast<ActionCallback<Future<void>, Args...> *>(iInstance.get());
          currPtr->getFuture()->reject(iError);
        });
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename... Args>
template <std::size_t... Is>
void ActionCallback<void, Args...>::callFn(helper::TemplateSeqInd<Is...>) {
  try {
    this->_f(std::get<Is>(this->_args)...);
    this->getFuture()->resolve();
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename R, typename P, typename... Args>
template <std::size_t... Is>
void ActionCallbackP1<R, P, Args...>::callFn(P p, helper::TemplateSeqInd<Is...>) {
  try {
    this->getFuture()->resolve(this->_f(std::forward<P>(p), std::get<Is>(this->_args)...));
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename R, typename P, typename... Args>
template <std::size_t... Is>
void ActionCallbackP1<Future<R>, P, Args...>::callFn(P p, helper::TemplateSeqInd<Is...>) {
  std::shared_ptr<ActionCallbackBase<P>> iInstance = this->getInstance();
  try {
    this->_f(std::forward<P>(p), std::get<Is>(this->_args)...)
        .template then<std::function<void(R)>>([iInstance](R &&r) {
          ActionCallbackP1<Future<R>, P, Args...> *currPtr =
              static_cast<ActionCallbackP1<Future<R>, P, Args...> *>(iInstance.get());
          currPtr->getFuture()->resolve(std::forward<R>(r));
        })
        .template error<std::function<void(const FutureError &)>>([iInstance](const FutureError &iError) {
          ActionCallbackP1<Future<R>, P, Args...> *currPtr =
              static_cast<ActionCallbackP1<Future<R>, P, Args...> *>(iInstance.get());
          currPtr->getFuture()->reject(iError);
        });
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename P, typename... Args>
template <std::size_t... Is>
void ActionCallbackP1<Future<void>, P, Args...>::callFn(P p, helper::TemplateSeqInd<Is...>) {
  std::shared_ptr<ActionCallbackBase<P>> iInstance = this->getInstance();
  try {
    this->_f(std::forward<P>(p), std::get<Is>(this->_args)...)
        .template then<std::function<void()>>([iInstance]() {
          ActionCallbackP1<Future<void>, P, Args...> *currPtr =
              static_cast<ActionCallbackP1<Future<void>, P, Args...> *>(iInstance.get());
          currPtr->getFuture()->resolve();
        })
        .template error<std::function<void(const FutureError &)>>([iInstance](const FutureError &iError) {
          ActionCallbackP1<Future<void>, P, Args...> *currPtr =
              static_cast<ActionCallbackP1<Future<void>, P, Args...> *>(iInstance.get());
          currPtr->getFuture()->reject(iError);
        });
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename P, typename... Args>
template <std::size_t... Is>
void ActionCallbackP1<void, P, Args...>::callFn(P p, helper::TemplateSeqInd<Is...>) {
  try {
    this->_f(std::forward<P>(p), std::get<Is>(this->_args)...);
    this->getFuture()->resolve();
  } catch (...) {
    this->getFuture()->reject(FutureError::FromCurrentException());
  }
}

template <typename R, typename... Args> void ActionCallback<R, Args...>::resolveCb() {
  this->callFn(helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename R, typename... Args> void ActionCallback<Future<R>, Args...>::resolveCb() {
  this->callFn(helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename... Args> void ActionCallback<Future<void>, Args...>::resolveCb() {
  this->callFn(helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename... Args> void ActionCallback<void, Args...>::resolveCb() {
  this->callFn(helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename R, typename P, typename... Args> void ActionCallbackP1<R, P, Args...>::resolveCb(P p) {
  this->callFn(std::forward<P>(p), helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename R, typename P, typename... Args> void ActionCallbackP1<Future<R>, P, Args...>::resolveCb(P p) {
  this->callFn(std::forward<P>(p), helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename P, typename... Args> void ActionCallbackP1<Future<void>, P, Args...>::resolveCb(P p) {
  this->callFn(std::forward<P>(p), helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename P, typename... Args> void ActionCallbackP1<void, P, Args...>::resolveCb(P p) {
  this->callFn(std::forward<P>(p), helper::TemplateSeqIndGen<sizeof...(Args)>());
}

template <typename R, typename... Args> void ActionCallback<R, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename R, typename... Args> void ActionCallback<Future<R>, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename... Args> void ActionCallback<Future<void>, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename... Args> void ActionCallback<void, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename R, typename P, typename... Args>
void ActionCallbackP1<R, P, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename R, typename P, typename... Args>
void ActionCallbackP1<Future<R>, P, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename P, typename... Args>
void ActionCallbackP1<Future<void>, P, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

template <typename P, typename... Args> void ActionCallbackP1<void, P, Args...>::rejectCb(const FutureError &iError) {
  this->getFuture()->reject(iError);
}

} /* namespace native */

#endif /* __NATIVE_ASYNC_ACTIONCALLBACK_IPP__ */
