#ifndef __NATIVE_ASYNC_ASYNCBASE_HPP__
#define __NATIVE_ASYNC_ASYNCBASE_HPP__

#include "../Loop.hpp"
#include "../helper/trace.hpp"

#include <memory>

namespace native {

/** Base class for a unit of work that is executed once by the event loop.
 */
class AsyncBase : public std::enable_shared_from_this<AsyncBase> {
  std::shared_ptr<Loop> _loop;

protected:
  /** Method called at event Loop
   * Extend this class for custom usage
   */
  virtual void executeAsync() = 0;
  virtual void closeAsync() {}

  /** Add to the event loop queue. Can be called from any thread.
   * The instance is kept alive until it is executed.
   */
  void enqueue();
  AsyncBase() = delete;
  AsyncBase(std::shared_ptr<Loop> iLoop);

public:
  virtual ~AsyncBase();
  std::shared_ptr<Loop> getLoop() { return _loop; }
  std::shared_ptr<AsyncBase> getInstance() { return this->shared_from_this(); }
};

} /* namespace native */

#endif /* __NATIVE_ASYNC_ASYNCBASE_HPP__ */
