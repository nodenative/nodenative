#ifndef __NATIVE_HTTP_HTTPUTILS_HPP__
#define __NATIVE_HTTP_HTTPUTILS_HPP__

// TODO: split into files for easy to maintain

#include "../Error.hpp"
#include <llhttp.h>

namespace native {
namespace http {

class UrlParseException : public native::Exception {
public:
  UrlParseException(const std::string &message = "Failed to parse URL.");
};

class ResponseException : public native::Exception {
public:
  ResponseException(const std::string &message = "HTTP respsonse Error.");
};

const char *getErrorName(llhttp_errno_t err);
const char *getMethodName(llhttp_method_t m);

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_HTTPUTILS_HPP__ */
