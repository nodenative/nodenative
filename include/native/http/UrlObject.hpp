#ifndef __NATIVE_HTTP_URLOBJECT_HPP__
#define __NATIVE_HTTP_URLOBJECT_HPP__

#include <string>

namespace native {
namespace http {

/** Parsed URL or request target: absolute URL, absolute path, `*` or `host:port` for CONNECT.
 */
class UrlObject {
public:
  std::string schema() const { return hasSchema() ? _schema : "http"; }
  std::string host() const { return hasHost() ? _host : "localhost"; }
  int port() const;
  std::string path() const { return hasPath() ? _path : "/"; }
  std::string query() const { return _query; }
  std::string fragment() const { return _fragment; }
  const std::string &str() const { return _buf; }

  void parse(const std::string &buf, bool is_connect = false);
  void parse(const char *buf, std::size_t len, bool is_connect = false) { parse(std::string(buf, len), is_connect); }

  bool hasSchema() const { return !_schema.empty(); }
  bool hasHost() const { return !_host.empty(); }
  bool hasPort() const { return _port != 0; }
  bool hasPath() const { return !_path.empty(); }
  bool hasQuery() const { return _hasQuery; }
  bool hasFragment() const { return _hasFragment; }

private:
  void parseAuthority(const std::string &iAuthority);

  std::string _buf;
  std::string _schema;
  std::string _host;
  std::string _path;
  std::string _query;
  std::string _fragment;
  int _port = 0;
  bool _hasQuery = false;
  bool _hasFragment = false;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_URLOBJECT_HPP__ */
