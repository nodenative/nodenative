#ifndef __NATIVE_HTTP_SERVERREQUEST_HPP__
#define __NATIVE_HTTP_SERVERREQUEST_HPP__

#include "../UriTemplateValue.hpp"
#include "../text.hpp"
#include "IncomingMessage.hpp"
#include "UrlObject.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace native {
namespace http {

class ServerConnection;

/// Who sent a request: set by an authentication (a plugin of the HTTP server node, or a handler)
struct Principal {
  std::string name;
  std::vector<std::string> roles;
  std::string scheme; // how it was authenticated: Basic, Bearer, Certificate, Negotiate...

  bool hasRole(std::string_view role) const { return std::find(roles.begin(), roles.end(), role) != roles.end(); }
};

class ServerRequest : public IncomingMessage {
  friend class ServerConnection;

private:
  ServerRequest(std::shared_ptr<ServerConnection> iTransaction);

public:
  ServerRequest() = delete;
  ~ServerRequest();

  bool isComplete() { return _complete; }
  const UriTemplateValue &getUriTemplateValues() const { return _uriTemplateValues; }
  UriTemplateValue &getUriTemplateValues() { return _uriTemplateValues; }

  /// Who sent the request, nullptr until an authentication sets it
  const Principal *getPrincipal() const { return _principal.get(); }
  void setPrincipal(std::shared_ptr<const Principal> iPrincipal) { _principal = std::move(iPrincipal); }

protected:
  void onMessageComplete() override;

  std::weak_ptr<ServerConnection> _connection;
  UriTemplateValue _uriTemplateValues;
  std::shared_ptr<const Principal> _principal;
  bool _complete;
};

} /* namespace http */
} /* namespace native */

#endif /* __NATIVE_HTTP_SERVERREQUEST_HPP__ */
