// JSON answers of the HTTP plugins of the engine: HttpMessages.cpp, HttpTable.cpp

#ifndef __NATIVE_SRC_ENGINE_HTTPJSON_HPP__
#define __NATIVE_SRC_ENGINE_HTTPJSON_HPP__

#include "native/http.hpp"
#include "native/http/ServerConnection.hpp"
#include "native/http/ServerResponse.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

namespace native::engine::httpjson {

/// Appends text as a JSON string, quoted and escaped
inline void appendString(std::string &out, std::string_view text) {
  out += '"';
  for (const char c : text) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(c) < 0x20) {
        char escaped[8];
        std::snprintf(escaped, sizeof(escaped), "\\u%04x", unsigned(c));
        out += escaped;
      } else {
        out += c;
      }
    }
  }
  out += '"';
}

/// The value of a parameter of a query (a=1&b=x%20y), decoded; false without it
inline bool queryValue(std::string_view query, std::string_view name, std::string &value) {
  while (!query.empty()) {
    const size_t end = std::min(query.find('&'), query.size());
    const std::string_view pair = query.substr(0, end);
    const size_t equal = std::min(pair.find('='), pair.size());
    if (http::decodeUrl(std::string(pair.substr(0, equal))) == name) {
      value = http::decodeUrl(std::string(pair.substr(std::min(equal + 1, pair.size()))));
      return true;
    }
    query.remove_prefix(std::min(end + 1, query.size()));
  }
  return false;
}

inline void send(http::ServerConnection &connection, int status, std::string body) {
  http::ServerResponse &response = connection.getResponse();
  response.setStatus(status);
  response.setHeader("Content-Type", "application/json");
  response.end(body);
}

/// {"error": "..."}
inline void sendError(http::ServerConnection &connection, int status, std::string_view message) {
  std::string body = "{\"error\":";
  appendString(body, message);
  body += "}\n";
  send(connection, status, std::move(body));
}

} // namespace native::engine::httpjson

#endif /* __NATIVE_SRC_ENGINE_HTTPJSON_HPP__ */
