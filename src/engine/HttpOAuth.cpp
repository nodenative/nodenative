// The HTTP plugin of OAuth 2.0 access tokens that are JWTs (RFC 9068), signed by the keys of their issuer: OAuth

#include "HttpAuth.hpp"
#include "native/async/coroutine.hpp"
#include "native/crypto/Jwt.hpp"
#include "native/engine/HttpServerNode.hpp"
#include "native/http/ClientRequest.hpp"
#include "native/http/ClientResponse.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"
#include "native/log.hpp"
#include "native/util/StringHash.hpp"

#include <rapidjson/document.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>

namespace native::engine {

namespace {

using namespace auth;
using Clock = std::chrono::steady_clock;

int64_t secondsSinceEpoch() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

/// A NumericDate, seconds since the epoch: clamped, a double out of the range of int64_t is undefined behaviour
int64_t secondsOf(const rapidjson::Value &value) {
  constexpr double Limit = 1e15; // 31 million years
  return int64_t(std::clamp(value.GetDouble(), -Limit, Limit));
}

std::string_view textOf(const rapidjson::Value &value) { return {value.GetString(), value.GetStringLength()}; }

/// A claim of a payload: a member, else a path of members separated by '.' (realm_access.roles). nullptr if none.
const rapidjson::Value *findClaim(const rapidjson::Value &claims, std::string_view name) {
  const auto found = claims.FindMember(rapidjson::Value(rapidjson::StringRef(name.data(), name.size())));
  if (found != claims.MemberEnd()) {
    return &found->value;
  }
  const rapidjson::Value *value = &claims;
  size_t start = 0;
  while (true) {
    const size_t dot = name.find('.', start);
    if (dot == std::string_view::npos && start == 0) {
      return nullptr; // no path
    }
    const std::string_view part = name.substr(start, dot == std::string_view::npos ? dot : dot - start);
    if (!value->IsObject()) {
      return nullptr;
    }
    const auto member = value->FindMember(rapidjson::Value(rapidjson::StringRef(part.data(), part.size())));
    if (member == value->MemberEnd()) {
      return nullptr;
    }
    value = &member->value;
    if (dot == std::string_view::npos) {
      return value;
    }
    start = dot + 1;
  }
}

/** Params: issuer (the iss of the tokens), audience (optional: their aud must have it), jwks (the keys of the issuer: a
 * URL, e.g. https://login.example.com/realms/main/protocol/openid-connect/certs, or a file), jwksCa (optional: the
 * authorities of the URL's certificate), refresh (1h: how often the keys of the URL are read again), leeway (60s:
 * for the clocks of exp and nbf), name (sub: the claim of the user's name), rolesClaim (optional: the claim of the
 * roles, a list or a text), users (optional: a table of users; then a user must be in it, and it gives the roles).
 *
 * `Authorization: Bearer` with a JWT: a wrong or expired one gets 401; a request without one, or with another token,
 * goes on, to the next plugins (TokenAuth after this one). Each thread of the server reads the keys of the URL itself
 * and remembers the tokens it checked until they expire: the next requests with a token cost a lookup.
 */
class OAuth : public HttpPlugin {
public:
  OAuth(HttpServerNode &node, const ConfigValue &entry)
      : _log(node.logger()), _name(entry.has("name") ? entry["name"].asString() : "sub") {
    if (!entry.has("issuer")) {
      throw ConfigError(entry.location(), "OAuth needs issuer: the iss of the tokens, e.g. https://login.example.com");
    }
    _issuer = entry["issuer"].asString();
    if (entry.has("audience")) {
      _audience = entry["audience"].asString();
    }
    if (!entry.has("jwks")) {
      throw ConfigError(entry.location(), "OAuth needs jwks: the keys of the issuer, a URL or a file");
    }
    const std::string &jwks = entry["jwks"].asString();
    if (jwks.starts_with("https://") || jwks.starts_with("http://")) {
      _url = jwks;
      if (entry.has("jwksCa")) {
        _ca = configPath(entry["jwksCa"]);
      }
    } else {
      if (entry.has("jwksCa")) {
        throw ConfigError(entry["jwksCa"].location(), "jwksCa is for a jwks of https: the file is read as it is");
      }
      const std::string path = configPath(entry["jwks"]);
      std::ifstream file(path, std::ios::binary);
      std::ostringstream text;
      text << file.rdbuf();
      if (!file) {
        throw ConfigError(entry["jwks"].location(), "cannot read " + path);
      }
      try {
        _fileKeys = std::make_shared<const crypto::JwkSet>(crypto::JwkSet::parse(text.str()));
      } catch (const std::invalid_argument &error) {
        throw ConfigError(entry["jwks"].location(), path + ": " + error.what());
      }
      if (_fileKeys->size() == 0) {
        throw ConfigError(entry["jwks"].location(), path + " has no key that signs");
      }
    }
    if (entry.has("refresh")) {
      _refresh = std::chrono::duration_cast<Clock::duration>(entry["refresh"].asDuration());
    }
    if (entry.has("leeway")) {
      _leeway = std::chrono::duration_cast<std::chrono::seconds>(entry["leeway"].asDuration()).count();
    }
    if (entry.has("rolesClaim")) {
      _rolesClaim = entry["rolesClaim"].asString();
    }
    if (entry.has("users")) {
      _withUsers = true;
      for (const HttpUsers::User &user : node.users(entry["users"]).users()) {
        _users.emplace(user.name, std::make_shared<http::Principal>(http::Principal{user.name, user.roles, "Bearer"}));
      }
    }
  }

  std::string challenge() const override { return "Bearer"; }

  void setup(http::ServerPlugin &router, size_t thread) override {
    auto state = std::make_shared<State>(router.getLoop());
    state->keys = _fileKeys;
    _states[thread] = state; // the threads are set up one after the other
    if (!_url.empty()) {
      fetch(state);
    }
    router.use("/", [this, state](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      return authenticate(state, std::move(connection), true);
    });
  }

  void close(size_t thread) override {
    const auto found = _states.find(thread);
    if (found == _states.end()) {
      return;
    }
    found->second->closed = true;
    // abort() may end the fetch at once, which resets the state's request
    if (const std::shared_ptr<http::ClientRequest> request = found->second->request) {
      request->abort();
    }
  }

private:
  static constexpr size_t MaxCached = 10000;
  static constexpr Clock::duration MinFetchInterval = std::chrono::seconds(10);

  struct Cached {
    std::shared_ptr<const http::Principal> principal;
    int64_t expires; // seconds since the epoch, with the leeway
  };

  /// Of one thread: no lock
  struct State {
    explicit State(std::shared_ptr<Loop> iLoop) : loop(iLoop), resolved(Promise<void>::Resolve(iLoop)) {}

    /// The keys of the URL are read again when they are old, or when a token has an unknown key: at most every
    /// MinFetchInterval for each reason, so that an issuer that is down or tokens of random keys cost little
    bool mayFetch(const Clock::time_point now, const Clock::duration refresh) const {
      return (!keys || now - loadedAt > refresh) && now - triedAt >= MinFetchInterval;
    }

    std::shared_ptr<Loop> loop;
    Future<void> resolved; // shared by the requests that don't wait
    std::shared_ptr<const crypto::JwkSet> keys;
    std::unordered_map<std::string, Cached, util::StringHash, std::equal_to<>> tokens;
    // Reading the keys of the URL
    bool fetching = false;
    std::optional<Future<void>> fetched; // of the last fetch
    std::shared_ptr<http::ClientRequest> request;
    Clock::time_point loadedAt = Clock::now();
    Clock::time_point triedAt = Clock::now() - MinFetchInterval;
    Clock::time_point unknownAt = Clock::now() - MinFetchInterval; // a fetch for an unknown key
    bool closed = false;
  };

  struct Checked {
    std::shared_ptr<const http::Principal> principal; // nullptr: wrong
    int64_t expires = 0;
    std::string error;
  };

  /// Reads the keys of the URL on the state's thread, unless it already does
  void fetch(const std::shared_ptr<State> &state) {
    if (state->fetching || state->closed) {
      return;
    }
    state->fetching = true;
    state->triedAt = Clock::now();
    state->fetched = Fetch(state, _url, _ca, _log);
  }

  /// It doesn't throw: an error is logged, and the keys stay
  static Future<void> Fetch(std::shared_ptr<State> state, std::string url, std::string ca, log::Logger *log) {
    std::string error;
    try {
      std::shared_ptr<http::ClientRequest> request = http::ClientRequest::Create(state->loop, "GET", url);
      request->setTimeout(10);
      if (!ca.empty()) {
        request->setCaFile(ca);
      }
      state->request = request;
      const std::shared_ptr<http::ClientResponse> response = co_await request->end();
      if (response->getStatusCode() != 200) {
        error = "status " + std::to_string(response->getStatusCode());
      } else {
        state->keys = std::make_shared<const crypto::JwkSet>(crypto::JwkSet::parse(response->getBody()));
        state->loadedAt = Clock::now();
        NN_LOG_DEBUG(log, "{} keys of {}", state->keys->size(), url);
      }
    } catch (const FutureError &failure) {
      error = failure.message();
    } catch (const std::exception &failure) {
      error = failure.what();
    }
    state->request.reset();
    state->fetching = false;
    if (!error.empty() && !state->closed) {
      NN_LOG_WARNING(log, "the keys of {}: {}", url, error);
    }
  }

  Future<void> authenticate(const std::shared_ptr<State> &state,
                            std::shared_ptr<http::ServerConnection> connection,
                            const bool mayWait) {
    http::ServerRequest &request = connection->getRequest();
    const std::string_view token = credentialsOf(request.getHeader("Authorization"), "Bearer");
    // Another plugin found the user, or the token is not a JWT (header.payload.signature)
    if (token.empty() || request.getPrincipal() != nullptr || std::count(token.begin(), token.end(), '.') != 2) {
      return state->resolved;
    }
    const int64_t now = secondsSinceEpoch();
    const auto cached = state->tokens.find(token);
    if (cached != state->tokens.end()) {
      if (now <= cached->second.expires) {
        request.setPrincipal(cached->second.principal);
        return state->resolved;
      }
      state->tokens.erase(cached);
    }

    const Clock::time_point clock = Clock::now();
    if (!_url.empty() && state->mayFetch(clock, _refresh)) {
      fetch(state);
    }
    const auto wait = [this, &state, &connection]() {
      return state->fetched->then([this, state, connection]() { return authenticate(state, connection, false); });
    };
    if (!state->keys) {
      if (mayWait && state->fetching) {
        return wait();
      }
      http::ServerResponse &response = connection->getResponse();
      response.setStatus(503);
      response.end("The keys of the issuer of the tokens are not available\n");
      return state->resolved;
    }
    const crypto::JwtResult result = crypto::verifyJwt(token, *state->keys);
    if (result.status == crypto::JwtResult::Status::UnknownKey && mayWait && !_url.empty()) {
      // New keys of the issuer
      if (clock - state->unknownAt >= MinFetchInterval) {
        state->unknownAt = clock;
        fetch(state);
      }
      if (state->fetching) {
        return wait();
      }
    }
    if (result.status != crypto::JwtResult::Status::Valid) {
      reject(*connection, result.error);
      return state->resolved;
    }
    Checked checked = check(result.payload, now);
    if (!checked.principal) {
      reject(*connection, checked.error);
      return state->resolved;
    }
    if (state->tokens.size() >= MaxCached) {
      state->tokens.clear();
    }
    state->tokens.emplace(token, Cached{checked.principal, checked.expires});
    request.setPrincipal(std::move(checked.principal));
    return state->resolved;
  }

  static void reject(http::ServerConnection &connection, std::string_view error) {
    unauthorized(connection, "Bearer error=\"invalid_token\", error_description=" + quotedText(error));
  }

  /// The claims of a payload with a valid signature
  Checked check(const std::string &payload, const int64_t now) const {
    Checked result;
    rapidjson::Document claims;
    claims.Parse(payload.data(), payload.size());
    if (claims.HasParseError() || !claims.IsObject()) {
      result.error = "the payload is not a JSON object";
      return result;
    }
    const rapidjson::Value *exp = findClaim(claims, "exp");
    if (exp == nullptr || !exp->IsNumber()) {
      result.error = "the token has no exp";
      return result;
    }
    result.expires = secondsOf(*exp) + _leeway;
    const rapidjson::Value *nbf = findClaim(claims, "nbf");
    const rapidjson::Value *iss = findClaim(claims, "iss");
    if (now > result.expires) {
      result.error = "the token expired";
    } else if (nbf != nullptr && (!nbf->IsNumber() || now + _leeway < secondsOf(*nbf))) {
      result.error = "the token is not valid yet";
    } else if (iss == nullptr || !iss->IsString() || _issuer != textOf(*iss)) {
      result.error = "the token is of another issuer";
    } else if (!_audience.empty() && !hasAudience(claims)) {
      result.error = "the token is for another audience";
    }
    if (!result.error.empty()) {
      return result;
    }

    const rapidjson::Value *name = findClaim(claims, _name);
    if (name == nullptr || !name->IsString() || name->GetStringLength() == 0) {
      result.error = "the token has no " + _name;
      return result;
    }
    const std::string_view user = textOf(*name);
    if (_withUsers) {
      const auto found = _users.find(user);
      if (found == _users.end()) {
        result.error = "unknown user";
      } else {
        result.principal = found->second;
      }
      return result;
    }
    std::vector<std::string> roles;
    const rapidjson::Value *claimed = _rolesClaim.empty() ? nullptr : findClaim(claims, _rolesClaim);
    if (claimed != nullptr && claimed->IsArray()) {
      for (const rapidjson::Value &role : claimed->GetArray()) {
        if (role.IsString()) {
          roles.emplace_back(role.GetString(), role.GetStringLength());
        }
      }
    } else if (claimed != nullptr && claimed->IsString()) {
      roles = HttpUsers::splitRoles(claimed->GetString()); // "read write", the scope
    }
    result.principal =
        std::make_shared<http::Principal>(http::Principal{std::string(user), std::move(roles), "Bearer"});
    return result;
  }

  bool hasAudience(const rapidjson::Value &claims) const {
    const rapidjson::Value *aud = findClaim(claims, "aud");
    if (aud != nullptr && aud->IsString()) {
      return _audience == textOf(*aud);
    }
    if (aud != nullptr && aud->IsArray()) {
      return std::any_of(aud->Begin(), aud->End(),
                         [this](const rapidjson::Value &one) { return one.IsString() && _audience == textOf(one); });
    }
    return false;
  }

  log::Logger *_log;
  std::string _issuer;
  std::string _audience;
  std::string _url; // of the keys, else _fileKeys
  std::string _ca;
  std::shared_ptr<const crypto::JwkSet> _fileKeys;
  Clock::duration _refresh = std::chrono::hours(1);
  int64_t _leeway = 60;
  std::string _name;
  std::string _rolesClaim;
  bool _withUsers = false;
  std::unordered_map<std::string, std::shared_ptr<const http::Principal>, util::StringHash, std::equal_to<>> _users;
  std::map<size_t, std::shared_ptr<State>> _states; // by thread, written only by setup()
};

} // namespace

std::unique_ptr<HttpPlugin> createOAuth(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<OAuth>(node, entry);
}

} // namespace native::engine
