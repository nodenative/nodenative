#include "native/http/HttpUtils.hpp"

namespace native {
namespace http {

UrlParseException::UrlParseException(const std::string &message) : Exception(message) {}

ResponseException::ResponseException(const std::string &message) : Exception(message) {}

const char *getErrorName(llhttp_errno_t err) { return llhttp_errno_name(err); }

const char *getMethodName(llhttp_method_t m) { return llhttp_method_name(m); }

} /* namespace http */
} /* namespace native */
