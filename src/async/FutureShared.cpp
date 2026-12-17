#include "native/async/FutureShared.hpp"
#include <memory>

namespace native {

std::shared_ptr<FutureShared<void>> FutureShared<void>::Create(std::shared_ptr<Loop> iLoop) {
  std::shared_ptr<FutureShared<void>> instance(new FutureShared<void>(iLoop));

  return instance;
}

void FutureShared<void>::resolve() {
  NNATIVE_CHECK_LOOP_THREAD(this->_loop);
  if (this->_resolver) {
    throw PromiseAlreadySatisfied();
  }

  this->_resolver = std::make_unique<FutureSharedResolverValue<void>>();

  runActions();
}

void FutureShared<void>::runActions() {
  // See FutureShared<R>::runActions()
  std::vector<std::shared_ptr<ActionCallbackBase<void>>> actions;
  actions.swap(_actions);
  for (const std::shared_ptr<ActionCallbackBase<void>> &action : actions) {
    _resolver->resolve(action);
  }
}

void FutureShared<void>::addAction(std::shared_ptr<ActionCallbackBase<void>> iAction) {
  if (_resolver) {
    _resolver->resolve(iAction);
  } else {
    _actions.push_back(std::move(iAction));
  }
}

void FutureShared<void>::reject(const FutureError &iError) {
  NNATIVE_CHECK_LOOP_THREAD(this->_loop);
  if (this->_resolver) {
    throw PromiseAlreadySatisfied();
  }

  this->_resolver = std::make_unique<FutureSharedResolverError<void>>(iError);

  runActions();
}

} /* namespace native */
