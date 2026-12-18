#ifndef __ASYNC_FUTUREERROR_HPP__
#define __ASYNC_FUTUREERROR_HPP__

#include "../Error.hpp"

#include <exception>

namespace native {

class FutureError : public Exception {
public:
  FutureError(const std::string &iError) : Exception(iError) {}
  FutureError(const std::string &iError, const std::string &iFile, const int iLine, const std::string &iFunction)
      : Exception(iError, iFile, iLine, iFunction) {}
  FutureError(const int &errorNo) : FutureError(errorNo, "") {}
  /** System error with its libuv code
   */
  FutureError(const int errorNo, const std::string &iContext)
      : Exception((iContext.empty() ? "" : iContext + ": ") + (errorNo < 0 ? uv_strerror(errorNo) : "unknown error")),
        error(errorNo) {}

  /** Convert the exception that is currently handled. Must be called from a catch block.
   */
  static FutureError FromCurrentException() {
    try {
      throw;
    } catch (const FutureError &e) {
      return e;
    } catch (const Exception &e) {
      return FutureError(e.message());
    } catch (const std::exception &e) {
      return FutureError(std::string(e.what()));
    } catch (...) {
      return FutureError("Unknown exception");
    }
  }

  Error error;
};

class PromiseAlreadySatisfied : public FutureError {
public:
  PromiseAlreadySatisfied() : FutureError("Promise already satisfied") {}
};

} /* namespace native */

#endif /* __ASYNC_FUTUREERROR_HPP__ */
