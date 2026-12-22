// The HTTP plugins that authenticate with a password, a token of a table or a client certificate: BasicAuth,
// TokenAuth and SslAuth

#include "HttpAuth.hpp"
#include "native/crypto/PBKDF2.hpp"
#include "native/crypto/utils.hpp"
#include "native/engine/HttpServerNode.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"
#include "native/log.hpp"
#include "native/tls.hpp"
#include "native/worker.hpp"
#include "native/worker.ipp"

#include <openssl/crypto.h>

#include <cctype>
#include <unordered_map>

namespace native::engine {

namespace auth {

std::string_view credentialsOf(std::string_view authorization, std::string_view scheme) {
  if (authorization.size() <= scheme.size() || authorization[scheme.size()] != ' ' ||
      !std::equal(scheme.begin(), scheme.end(), authorization.begin(),
                  [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); })) {
    return {};
  }
  std::string_view credentials = authorization.substr(scheme.size() + 1);
  while (!credentials.empty() && credentials.front() == ' ') {
    credentials.remove_prefix(1);
  }
  return credentials;
}

void unauthorized(http::ServerConnection &connection, const std::string &challenge) {
  http::ServerResponse &response = connection.getResponse();
  response.setStatus(401);
  response.setHeader("WWW-Authenticate", challenge);
  response.end();
}

std::string quotedText(std::string_view text) {
  std::string result = "\"";
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      result += '\\';
    }
    result += c;
  }
  return result + "\"";
}

} // namespace auth

namespace {

using namespace auth;

/// The table of users of an entry: its key users, "users" without it
const HttpUsers &usersOf(HttpServerNode &node, const ConfigValue &entry) {
  if (entry.has("users")) {
    return node.users(entry["users"]);
  }
  ConfigValue name("users");
  name.setLocation(entry.location());
  return node.users(name);
}

/// Params: users (the table, users), realm (the node's name). `Authorization: Basic` with a user of the table and its
/// password. A wrong one gets 401; a request without credentials goes on, to the next plugins. A password is checked
/// once on the thread pool (PBKDF2 is slow on purpose), then each thread of the server remembers it.
class BasicAuth : public HttpPlugin {
public:
  BasicAuth(HttpServerNode &node, const ConfigValue &entry)
      : _challenge("Basic realm=" + quotedText(entry.has("realm") ? entry["realm"].asString() : node.name()) +
                   ", charset=\"UTF-8\""),
        _secret(crypto::randomBytes(32)) {
    for (const HttpUsers::User &user : usersOf(node, entry).users()) {
      if (user.passwordHash.empty()) {
        continue;
      }
      auto principal = std::make_shared<http::Principal>(http::Principal{user.name, user.roles, "Basic"});
      _users.emplace(user.name, Known{std::move(principal), user.passwordHash});
    }
    if (_users.empty()) {
      throw ConfigError(entry.location(), "BasicAuth: no user of the table has a password");
    }
    _anyHash = _users.begin()->second.passwordHash;
  }

  std::string challenge() const override { return _challenge; }

  void setup(http::ServerPlugin &router, size_t) override {
    // One cache per thread: no lock
    std::shared_ptr<Cache> cache = std::make_shared<Cache>();
    std::shared_ptr<Loop> loop = router.getLoop();
    router.use("/", [this, cache, loop](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      return authenticate(cache, loop, std::move(connection));
    });
  }

private:
  struct Known {
    std::shared_ptr<const http::Principal> principal;
    std::string passwordHash;
  };
  /// Checked passwords: a keyed hash of the user and the password, not the password itself
  using Cache = std::unordered_map<std::string, std::shared_ptr<const http::Principal>>;
  static constexpr size_t MaxCached = 10000;

  Future<void> authenticate(const std::shared_ptr<Cache> &cache,
                            const std::shared_ptr<Loop> &loop,
                            std::shared_ptr<http::ServerConnection> connection) {
    const std::string_view credentials = credentialsOf(connection->getRequest().getHeader("Authorization"), "Basic");
    if (credentials.empty()) {
      return Promise<void>::Resolve(loop);
    }
    std::string decoded;
    const size_t colon = crypto::base64Decode(credentials, decoded) ? decoded.find(':') : std::string::npos;
    if (colon == std::string::npos) {
      unauthorized(*connection, _challenge);
      return Promise<void>::Resolve(loop);
    }
    const std::string_view name = std::string_view(decoded).substr(0, colon);
    std::string key = crypto::sha256(_secret + decoded);
    const auto cached = cache->find(key);
    if (cached != cache->end()) {
      connection->getRequest().setPrincipal(cached->second);
      return Promise<void>::Resolve(loop);
    }

    const auto known = _users.find(name);
    // An unknown user takes as long as a wrong password: the time doesn't tell which users exist
    std::shared_ptr<const http::Principal> principal = known == _users.end() ? nullptr : known->second.principal;
    std::string hash = known == _users.end() ? _anyHash : known->second.passwordHash;
    std::string password = decoded.substr(colon + 1);
    return worker(loop,
                  [hash = std::move(hash), password = std::move(password)]() {
                    const bool valid = crypto::verifyPassword(hash, password);
                    // The threads of the pool never end: free the state OpenSSL keeps for this one, made again if
                    // needed
                    OPENSSL_thread_stop();
                    return valid;
                  })
        .then([this, cache, connection, principal, key = std::move(key)](bool valid) {
          if (!valid || principal == nullptr) {
            unauthorized(*connection, _challenge);
            return;
          }
          if (cache->size() >= MaxCached) {
            cache->clear();
          }
          cache->emplace(key, principal);
          connection->getRequest().setPrincipal(principal);
        });
  }

  std::string _challenge;
  std::string _secret; // of the keys of the caches
  std::unordered_map<std::string, Known, util::StringHash, std::equal_to<>> _users;
  std::string _anyHash;
};

/// Params: tokens (a table: hash, the SHA-256 of a token in hexadecimal, `engine --new-token`; name, of its user;
/// roles, optional), users (optional: a table of users that gives the roles of the token's user), header
/// (Authorization: `Authorization: Bearer TOKEN`; another header has the token alone, e.g. X-API-Key). A wrong token
/// gets 401; a request without token goes on, to the next plugins.
class TokenAuth : public HttpPlugin {
public:
  TokenAuth(HttpServerNode &node, const ConfigValue &entry)
      : _header(entry.has("header") ? entry["header"].asString() : "Authorization") {
    if (!entry.has("tokens")) {
      throw ConfigError(entry.location(), "TokenAuth needs tokens: a table with the columns hash, name and roles");
    }
    const Table *tokens = node.engine().findTable(entry["tokens"].asString());
    if (tokens == nullptr) {
      throw ConfigError(entry["tokens"].location(), "no table " + entry["tokens"].asString() + ": add it to tables");
    }
    const HttpUsers *users = entry.has("users") ? &node.users(entry["users"]) : nullptr;
    const int hashColumn = tokens->find("hash");
    const int nameColumn = tokens->find("name");
    const int rolesColumn = tokens->find("roles");
    if (hashColumn < 0 || nameColumn < 0) {
      throw ConfigError(entry["tokens"].location(), "the table " + tokens->name() + " needs the columns hash and name");
    }
    for (size_t row = 0; row < tokens->size(); ++row) {
      const std::string hex = tokens->toText(row, size_t(hashColumn));
      const std::string name = tokens->toText(row, size_t(nameColumn));
      std::string hash;
      if (hex.size() != 64 || !fromHex(hex, hash)) {
        throw ConfigError(entry["tokens"].location(), "the token of " + name + " in " + tokens->name() +
                                                          " is not a SHA-256 in hexadecimal: " + hex);
      }
      std::vector<std::string> roles;
      if (users != nullptr) {
        const HttpUsers::User *user = users->find(name);
        if (user == nullptr) {
          throw ConfigError(entry["users"].location(),
                            "the token of " + name + " has no user in " + entry["users"].asString());
        }
        roles = user->roles;
      } else if (rolesColumn >= 0 && !tokens->null(row, size_t(rolesColumn))) {
        roles = HttpUsers::splitRoles(tokens->toText(row, size_t(rolesColumn)));
      }
      auto principal = std::make_shared<http::Principal>(http::Principal{name, std::move(roles), "Bearer"});
      if (!_tokens.emplace(std::move(hash), std::move(principal)).second) {
        throw ConfigError(entry["tokens"].location(), "the table " + tokens->name() + " has a token twice");
      }
    }
  }

  std::string challenge() const override { return isAuthorization() ? "Bearer" : std::string(); }

  void setup(http::ServerPlugin &router, size_t) override {
    router.useSync("/", [this](std::shared_ptr<http::ServerConnection> connection) {
      const std::string &value = connection->getRequest().getHeader(_header);
      const std::string_view token = isAuthorization() ? credentialsOf(value, "Bearer") : std::string_view(value);
      if (token.empty()) {
        return;
      }
      // The table has hashes: a copy of the config doesn't give the tokens
      const auto found = _tokens.find(crypto::sha256(token));
      if (found == _tokens.end()) {
        unauthorized(*connection, isAuthorization() ? "Bearer error=\"invalid_token\"" : "Bearer");
        return;
      }
      connection->getRequest().setPrincipal(found->second);
    });
  }

private:
  bool isAuthorization() const {
    return _header.size() == 13 && std::equal(_header.begin(), _header.end(), "authorization",
                                              [](char a, char b) { return std::tolower(uint8_t(a)) == b; });
  }

  static bool fromHex(std::string_view hex, std::string &bytes) {
    const auto digit = [](char c) {
      return c >= '0' && c <= '9'   ? c - '0'
             : c >= 'a' && c <= 'f' ? c - 'a' + 10
             : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                    : -1;
    };
    bytes.clear();
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
      const int high = digit(hex[i]);
      const int low = digit(hex[i + 1]);
      if (high < 0 || low < 0) {
        return false;
      }
      bytes += char(high * 16 + low);
    }
    return true;
  }

  std::string _header;
  std::unordered_map<std::string, std::shared_ptr<const http::Principal>, util::StringHash, std::equal_to<>> _tokens;
};

/// Params: users (optional: a table of users that must have the name, and gives its roles), name (the field of the
/// certificate that names the user: commonName, email, subject or fingerprint; commonName). The client's certificate,
/// verified during the handshake against the authorities of the listener (clientCa). Without users, the user has no
/// roles: it can use the plugins with roles "*". A certificate whose name is not in users authenticates nobody.
class SslAuth : public HttpPlugin {
public:
  SslAuth(HttpServerNode &node, const ConfigValue &entry) {
    if (entry.has("name")) {
      const std::string &field = entry["name"].asString();
      if (field == "commonName") {
        _field = Field::CommonName;
      } else if (field == "email") {
        _field = Field::Email;
      } else if (field == "subject") {
        _field = Field::Subject;
      } else if (field == "fingerprint") {
        _field = Field::Fingerprint;
      } else {
        throw ConfigError(entry["name"].location(),
                          "name is the field of the certificate: commonName, email, subject or fingerprint");
      }
    }
    if (entry.has("users")) {
      _withUsers = true;
      for (const HttpUsers::User &user : node.users(entry["users"]).users()) {
        _users.emplace(user.name,
                       std::make_shared<http::Principal>(http::Principal{user.name, user.roles, "Certificate"}));
      }
    }
    bool asked = false;
    for (const HttpServerNode::Listener &listener : node.listeners()) {
      asked = asked || !listener.clientCa.empty();
    }
    if (!asked) {
      throw ConfigError(entry.location(), "SslAuth needs a listener with clientCa: the authorities of the clients");
    }
  }

  void setup(http::ServerPlugin &router, size_t) override {
    std::shared_ptr<Cache> cache = std::make_shared<Cache>();
    router.useSync("/", [this, cache](std::shared_ptr<http::ServerConnection> connection) {
      const std::shared_ptr<const tls::PeerCertificate> certificate = connection->getPeerCertificate();
      if (!certificate) {
        return;
      }
      const std::string_view name = nameOf(*certificate);
      if (name.empty()) {
        return;
      }
      if (_withUsers) {
        const auto found = _users.find(name);
        if (found != _users.end()) {
          connection->getRequest().setPrincipal(found->second);
        }
        return;
      }
      // A user without roles: one Principal per certificate and thread
      auto cached = cache->find(certificate->fingerprint);
      if (cached == cache->end()) {
        if (cache->size() >= MaxCached) {
          cache->clear();
        }
        cached = cache
                     ->emplace(certificate->fingerprint,
                               std::make_shared<http::Principal>(http::Principal{std::string(name), {}, "Certificate"}))
                     .first;
      }
      connection->getRequest().setPrincipal(cached->second);
    });
  }

private:
  enum class Field { CommonName, Email, Subject, Fingerprint };
  using Cache = std::unordered_map<std::string, std::shared_ptr<const http::Principal>>;
  static constexpr size_t MaxCached = 10000;

  std::string_view nameOf(const tls::PeerCertificate &certificate) const {
    switch (_field) {
    case Field::CommonName:
      return certificate.commonName;
    case Field::Email:
      return certificate.emails.empty() ? std::string_view() : std::string_view(certificate.emails.front());
    case Field::Subject:
      return certificate.subject;
    case Field::Fingerprint:
      return certificate.fingerprint;
    }
    return {};
  }

  Field _field = Field::CommonName;
  bool _withUsers = false;
  std::unordered_map<std::string, std::shared_ptr<const http::Principal>, util::StringHash, std::equal_to<>> _users;
};

} // namespace

std::unique_ptr<HttpPlugin> createSslAuth(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<SslAuth>(node, entry);
}

std::unique_ptr<HttpPlugin> createBasicAuth(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<BasicAuth>(node, entry);
}

std::unique_ptr<HttpPlugin> createTokenAuth(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<TokenAuth>(node, entry);
}

} // namespace native::engine
