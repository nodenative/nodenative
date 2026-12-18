#include "native/http/UrlObject.hpp"
#include "native/http/HttpUtils.hpp"

#include <cctype>

namespace native {
namespace http {

int UrlObject::port() const {
  if (_port != 0) {
    return _port;
  }
  return (schema() == "http" ? 80 : 443);
}

void UrlObject::parseAuthority(const std::string &iAuthority) {
  // skip user information
  const size_t userEnd = iAuthority.rfind('@');
  const std::string hostPort = (userEnd == std::string::npos) ? iAuthority : iAuthority.substr(userEnd + 1);
  size_t hostEnd;

  if (!hostPort.empty() && hostPort[0] == '[') {
    // IPv6
    hostEnd = hostPort.find(']');
    if (hostEnd == std::string::npos) {
      throw UrlParseException();
    }
    _host = hostPort.substr(1, hostEnd - 1);
    ++hostEnd;
  } else {
    hostEnd = std::min(hostPort.find(':'), hostPort.size());
    _host = hostPort.substr(0, hostEnd);
  }

  if (_host.empty()) {
    throw UrlParseException();
  }
  if (hostEnd == hostPort.size()) {
    return;
  }
  if (hostPort[hostEnd] != ':') {
    throw UrlParseException();
  }
  for (size_t i = hostEnd + 1; i < hostPort.size(); ++i) {
    if (hostPort[i] < '0' || hostPort[i] > '9') {
      throw UrlParseException();
    }
    _port = _port * 10 + (hostPort[i] - '0');
    if (_port > 65535) {
      throw UrlParseException();
    }
  }
}

void UrlObject::parse(const std::string &buf, bool is_connect) {
  UrlObject result;
  result._buf = buf;

  if (buf.empty()) {
    throw UrlParseException();
  }
  for (const unsigned char c : buf) {
    if (c <= ' ' || c == 0x7f) {
      throw UrlParseException();
    }
  }

  if (is_connect) {
    result.parseAuthority(buf);
    *this = std::move(result);
    return;
  }

  size_t pos = 0;
  if (buf[0] != '/' && buf != "*") {
    const size_t schemaEnd = buf.find("://");
    if (schemaEnd == std::string::npos || schemaEnd == 0) {
      throw UrlParseException();
    }
    for (size_t i = 0; i < schemaEnd; ++i) {
      const unsigned char c = buf[i];
      if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') {
        throw UrlParseException();
      }
      result._schema += static_cast<char>(std::tolower(c));
    }
    const size_t authorityStart = schemaEnd + 3;
    pos = std::min(buf.find_first_of("/?#", authorityStart), buf.size());
    result.parseAuthority(buf.substr(authorityStart, pos - authorityStart));
  }

  const size_t fragmentStart = std::min(buf.find('#', pos), buf.size());
  if (fragmentStart < buf.size()) {
    result._hasFragment = true;
    result._fragment = buf.substr(fragmentStart + 1);
  }
  const size_t queryStart = std::min(buf.find('?', pos), fragmentStart);
  if (queryStart < fragmentStart) {
    result._hasQuery = true;
    result._query = buf.substr(queryStart + 1, fragmentStart - queryStart - 1);
  }
  result._path = buf.substr(pos, queryStart - pos);
  *this = std::move(result);
}

} /* namespace http */
} /* namespace native */
