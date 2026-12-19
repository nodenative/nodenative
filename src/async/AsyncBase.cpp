#include "native/async/AsyncBase.hpp"
#include "native/helper/trace.hpp"

namespace native {

AsyncBase::AsyncBase(std::shared_ptr<Loop> iLoop) : _loop(iLoop) {
  NNATIVE_FCALL();
  NNATIVE_ASSERT(_loop);
}

AsyncBase::~AsyncBase() { NNATIVE_FCALL(); }

void AsyncBase::enqueue() {
  NNATIVE_FCALL();
  std::shared_ptr<AsyncBase> instance = getInstance();
  _loop->post([instance]() {
    instance->executeAsync();
    instance->closeAsync();
  });
}

} /* namespace native */
