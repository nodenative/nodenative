#include "native/async/FutureShared.hpp"
#include <memory>

namespace native {

std::shared_ptr<FutureShared<void>> FutureShared<void>::Create(std::shared_ptr<Loop> iLoop) {
  return std::make_shared<FutureShared<void>>(std::move(iLoop));
}

void FutureShared<void>::resolve() {
  NNATIVE_CHECK_LOOP_THREAD(this->_loop);
  if (this->_resolver) {
    throw PromiseAlreadySatisfied();
  }

  this->_resolver.emplace<FutureSharedResolverValue<void>>();

  runActions();
}

void FutureShared<void>::runActions() {
  // See FutureShared<R>::runActions()
  std::shared_ptr<ActionCallbackBase<void>> action = std::move(_action);
  std::vector<std::shared_ptr<ActionCallbackBase<void>>> actions;
  actions.swap(_moreActions);
  if (action) {
    _resolver->resolve(action);
  }
  for (const std::shared_ptr<ActionCallbackBase<void>> &other : actions) {
    _resolver->resolve(other);
  }
}

void FutureShared<void>::addAction(std::shared_ptr<ActionCallbackBase<void>> iAction) {
  if (_resolver) {
    _resolver->resolve(iAction);
  } else if (!_action) {
    _action = std::move(iAction);
  } else {
    _moreActions.push_back(std::move(iAction));
  }
}

void FutureShared<void>::reject(const FutureError &iError) {
  NNATIVE_CHECK_LOOP_THREAD(this->_loop);
  if (this->_resolver) {
    throw PromiseAlreadySatisfied();
  }

  this->_resolver.emplace<FutureSharedResolverError<void>>(iError);

  runActions();
}

} /* namespace native */
