#ifndef __NATIVE_HELPER_TRACE_HPP__
#define __NATIVE_HELPER_TRACE_HPP__

#include <iostream>
#include <sstream>
#include <stdexcept>

// The signature of the function, with its class and template arguments
#if defined(_MSC_VER) && !defined(__clang__)
#define NNATIVE_FUNCTION __FUNCSIG__
#else
#define NNATIVE_FUNCTION __PRETTY_FUNCTION__
#endif

#define NNATIVE_INFO(log) std::cout << __FILE__ << ":" << __LINE__ << " (INFO): " << log << "\n";
#define PROMISE_REJECT(promise, msg)                                                                                   \
  {                                                                                                                    \
    std::stringstream ss;                                                                                              \
    ss << msg;                                                                                                         \
    native::FutureError err(ss.str(), __FILE__, __LINE__, NNATIVE_FUNCTION);                                           \
    (promise).reject(err);                                                                                             \
  }

#define ERROR_COPY(dest, source) dest(source, __FILE__, __LINE__, NNATIVE_FUNCTION);

#ifndef NNATIVE_NO_ASSERT

#define NNATIVE_ASSERT(condition)                                                                                      \
  if (!(condition)) {                                                                                                  \
    std::stringstream ss;                                                                                              \
    ss << NNATIVE_FUNCTION << ": Assertion \"" << #condition << "\" failed";                                           \
    NNATIVE_INFO(ss.str());                                                                                            \
    throw std::runtime_error(ss.str());                                                                                \
  }

#define NNATIVE_ASSERT_MSG(condition, msg)                                                                             \
  if (!(condition)) {                                                                                                  \
    std::stringstream ss;                                                                                              \
    ss << NNATIVE_FUNCTION << ": Assertion \"" << #condition << "\" failed. Message:" << msg;                          \
    NNATIVE_INFO(msg);                                                                                                 \
    throw std::runtime_error(ss.str());                                                                                \
  }

#define NNATIVE_CHECK_LOOP_THREAD(iLoop)                                                                               \
  NNATIVE_ASSERT_MSG(iLoop && iLoop->isOnEventLoopThread(), "Not on the event Loop thread")

#else /* NNATIVE_NO_ASSERT */

#define NNATIVE_ASSERT(condition) (void)(condition);
#define NNATIVE_ASSERT_MSG(condition, msg)
#define NNATIVE_CHECK_LOOP_THREAD(iLoop)

#endif /* NNATIVE_NO_ASSERT */

#ifdef DEBUG

#include <cstdlib>
#include <string>

#define NNATIVE_DEBUG(log) std::cout << __FILE__ << ":" << __LINE__ << " (DBG): " << log << "\n";
#define NNATIVE_FCALL() native::helper::TraceFunction __currFunction(__FILE__, __LINE__, NNATIVE_FUNCTION);
#define NNATIVE_MCALL() native::helper::TraceFunction __currFunction(__FILE__, __LINE__, NNATIVE_FUNCTION);

namespace native {
namespace helper {

struct TraceFunction {
  const std::string _file;
  const unsigned int _line;
  const std::string _function;

  TraceFunction(const std::string &iFile, unsigned int iLine, const std::string &iFunction)
      : _file(iFile), _line(iLine), _function(iFunction) {
    std::cout << _file << ":" << _line << ":>> enter " << _function << "\n";
  }

  ~TraceFunction() { std::cout << _file << ":" << _line << ":<< exit " << _function << "\n"; }
};

} // namespace helper
} /* namespace native */

#else

#define NNATIVE_DEBUG(log)
#define NNATIVE_FCALL()
#define NNATIVE_MCALL()

#endif /* DEBUG */

#endif /* __NATIVE_HELPER_TRACE_HPP__ */
