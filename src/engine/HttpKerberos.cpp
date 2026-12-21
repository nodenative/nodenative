// The HTTP plugin that authenticates the users of Kerberos: KerberosAuth, SPNEGO (RFC 4559) with the GSSAPI of MIT
// Kerberos. Built with -DNNATIVE_GSSAPI=ON; without it, a config with the plugin fails.

#include "native/engine/HttpServerNode.hpp"

#if NNATIVE_GSSAPI

#include "HttpAuth.hpp"
#include "native/crypto/utils.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/http/ServerRequest.hpp"
#include "native/http/ServerResponse.hpp"
#include "native/log.hpp"
#include "native/worker.hpp"
#include "native/worker.ipp"

#include <gssapi/gssapi.h>
#include <gssapi/gssapi_ext.h>
#include <gssapi/gssapi_krb5.h>
#include <krb5.h>
#include <openssl/crypto.h>

#include <unordered_map>

#endif

namespace native::engine {

#if NNATIVE_GSSAPI

namespace {

using namespace auth;

/// The text of a GSSAPI status
std::string gssError(OM_uint32 major, OM_uint32 minor) {
  std::string text;
  for (const auto &[code, type] : {std::pair{major, GSS_C_GSS_CODE}, std::pair{minor, GSS_C_MECH_CODE}}) {
    if (code == 0) {
      continue;
    }
    OM_uint32 more = 0;
    do {
      OM_uint32 status = 0;
      gss_buffer_desc message = GSS_C_EMPTY_BUFFER;
      if (gss_display_status(&status, code, type, GSS_C_NO_OID, &more, &message) != GSS_S_COMPLETE) {
        break;
      }
      text += text.empty() ? "" : ": ";
      text.append(static_cast<const char *>(message.value), message.length);
      gss_release_buffer(&status, &message);
    } while (more != 0);
  }
  return text;
}

/// Throws std::invalid_argument if the keytab has no key of the principal. MIT's gss_acquire_cred_from() says so too,
/// but doesn't free the principal it copied then (1.21, acquire_cred.c: acquire_cred_context(), error_out).
void checkKeytab(const std::string &keytab, const std::string &principal) {
  krb5_context context = nullptr;
  if (krb5_init_context(&context) != 0) {
    throw std::invalid_argument("can't initialize Kerberos");
  }
  krb5_keytab table = nullptr;
  krb5_principal name = nullptr;
  krb5_keytab_entry entry{};
  krb5_error_code code =
      keytab.empty() ? krb5_kt_default(context, &table) : krb5_kt_resolve(context, keytab.c_str(), &table);
  if (code == 0) {
    code = krb5_parse_name(context, principal.c_str(), &name);
  }
  if (code == 0) {
    code = krb5_kt_get_entry(context, table, name, 0, 0, &entry);
  }
  std::string error;
  if (code == 0) {
    krb5_free_keytab_entry_contents(context, &entry);
  } else {
    const char *message = krb5_get_error_message(context, code);
    error = message;
    krb5_free_error_message(context, message);
  }
  krb5_free_principal(context, name);
  if (table != nullptr) {
    krb5_kt_close(context, table);
  }
  krb5_free_context(context);
  if (!error.empty()) {
    throw std::invalid_argument("no key of the service " + principal + " in " +
                                (keytab.empty() ? std::string("the default keytab") : keytab) + ": " + error);
  }
}

/// The keys of the service: used by the threads of the pool at once (MIT locks what it changes), released by the last
class Credential {
public:
  Credential(const std::string &keytab, const std::string &principal) {
    OM_uint32 minor = 0;
    gss_name_t name = GSS_C_NO_NAME;
    if (!principal.empty()) {
      checkKeytab(keytab, principal);
      gss_buffer_desc text{principal.size(), const_cast<char *>(principal.data())};
      const OM_uint32 major = gss_import_name(&minor, &text, GSS_KRB5_NT_PRINCIPAL_NAME, &name);
      if (GSS_ERROR(major)) {
        throw std::invalid_argument("principal " + principal + ": " + gssError(major, minor));
      }
    }
    gss_key_value_element_desc element{"keytab", keytab.c_str()};
    gss_key_value_set_desc store{1, &element};
    const OM_uint32 major =
        gss_acquire_cred_from(&minor, name, GSS_C_INDEFINITE, GSS_C_NO_OID_SET, GSS_C_ACCEPT,
                              keytab.empty() ? GSS_C_NO_CRED_STORE : &store, &_cred, nullptr, nullptr);
    OM_uint32 ignored = 0;
    gss_release_name(&ignored, &name);
    if (GSS_ERROR(major)) {
      gss_release_cred(&ignored, &_cred); // the destructor won't run
      throw std::invalid_argument("no key of the service in " +
                                  (keytab.empty() ? std::string("the default keytab") : keytab) + ": " +
                                  gssError(major, minor));
    }
  }
  ~Credential() {
    OM_uint32 minor = 0;
    gss_release_cred(&minor, &_cred);
  }
  Credential(const Credential &) = delete;
  Credential &operator=(const Credential &) = delete;

  struct Accepted {
    std::string name;  // of the client's principal: alice@EXAMPLE.COM
    std::string token; // for the client: the server's half of mutual authentication, or a Kerberos error
    std::string error;
  };

  /// One token of the client, a whole SPNEGO exchange: with Kerberos the client needs one round trip
  Accepted accept(const std::string &input) const {
    OM_uint32 minor = 0;
    OM_uint32 ignored = 0;
    gss_ctx_id_t context = GSS_C_NO_CONTEXT;
    gss_buffer_desc in{input.size(), const_cast<char *>(input.data())};
    gss_name_t client = GSS_C_NO_NAME;
    gss_buffer_desc out = GSS_C_EMPTY_BUFFER;
    OM_uint32 flags = 0;
    const OM_uint32 major = gss_accept_sec_context(&minor, &context, _cred, &in, GSS_C_NO_CHANNEL_BINDINGS, &client,
                                                   nullptr, &out, &flags, nullptr, nullptr);
    Accepted result;
    if (out.length > 0) {
      result.token.assign(static_cast<const char *>(out.value), out.length);
    }
    gss_release_buffer(&ignored, &out);
    if (major == GSS_S_COMPLETE && (flags & GSS_C_ANON_FLAG) != 0) {
      result.error = "an anonymous client";
    } else if (major == GSS_S_COMPLETE) {
      gss_buffer_desc name = GSS_C_EMPTY_BUFFER;
      const OM_uint32 status = gss_display_name(&minor, client, &name, nullptr);
      if (GSS_ERROR(status)) {
        result.error = gssError(status, minor);
      } else {
        result.name.assign(static_cast<const char *>(name.value), name.length);
      }
      gss_release_buffer(&ignored, &name);
    } else if (major == GSS_S_CONTINUE_NEEDED) {
      result.error = "the client's mechanism needs more than one round trip";
    } else {
      result.error = gssError(major, minor);
    }
    gss_release_name(&ignored, &client);
    gss_delete_sec_context(&ignored, &context, GSS_C_NO_BUFFER);
    return result;
  }

private:
  gss_cred_id_t _cred = GSS_C_NO_CREDENTIAL;
};

/** Params: keytab (the keys of the service; the default of Kerberos without it, KRB5_KTNAME), principal (optional: that
 * of the service, HTTP/web.example.com@EXAMPLE.COM; any of the keytab without it), realm (optional: only the users of
 * this realm, named without it; else the whole principal, alice@EXAMPLE.COM), users (optional: a table of users that
 * must have the name, and gives its roles; else a user without roles), keepConnection (true: an HTTP/1.1 connection
 * keeps its user for its next requests, as browsers expect).
 *
 * `Authorization: Negotiate TOKEN`: the ticket of the client for the service, checked on the thread pool (the keytab
 * and the replay cache are files). A ticket that is wrong gets 401; a request without one goes on, to the next plugins.
 */
class KerberosAuth : public HttpPlugin {
public:
  KerberosAuth(HttpServerNode &node, const ConfigValue &entry) : _log(node.logger()) {
    const std::string keytab = entry.has("keytab") ? configPath(entry["keytab"]) : std::string();
    try {
      _credential =
          std::make_shared<Credential>(keytab, entry.has("principal") ? entry["principal"].asString() : std::string());
    } catch (const std::invalid_argument &error) {
      throw ConfigError(entry.location(), std::string("KerberosAuth: ") + error.what());
    }
    if (entry.has("realm")) {
      _realm = entry["realm"].asString();
    }
    if (entry.has("users")) {
      _withUsers = true;
      for (const HttpUsers::User &user : node.users(entry["users"]).users()) {
        _users.emplace(user.name,
                       std::make_shared<http::Principal>(http::Principal{user.name, user.roles, "Negotiate"}));
      }
    }
    _keepConnection = !entry.has("keepConnection") || entry["keepConnection"].asBool();
  }

  std::string challenge() const override { return "Negotiate"; }

  void setup(http::ServerPlugin &router, size_t) override {
    std::shared_ptr<Loop> loop = router.getLoop();
    const Future<void> resolved = Promise<void>::Resolve(loop);
    auto cache = std::make_shared<Cache>(); // of this thread
    router.use("/", [this, loop, resolved, cache](std::shared_ptr<http::ServerConnection> connection) -> Future<void> {
      const std::string_view token = credentialsOf(connection->getRequest().getHeader("Authorization"), "Negotiate");
      if (token.empty()) {
        if (_keepConnection && connection->keptPrincipal()) {
          connection->getRequest().setPrincipal(connection->keptPrincipal());
        }
        return resolved;
      }
      std::string input;
      if (!crypto::base64Decode(token, input) || input.empty()) {
        unauthorized(*connection, "Negotiate");
        return resolved;
      }
      return worker(loop,
                    [credential = _credential, input = std::move(input)]() {
                      Credential::Accepted accepted = credential->accept(input);
                      // The threads of the pool never end: MIT may use OpenSSL for its ciphers
                      OPENSSL_thread_stop();
                      return accepted;
                    })
          .then([this, connection, cache](Credential::Accepted accepted) {
            const std::string reply =
                accepted.token.empty() ? std::string("Negotiate") : "Negotiate " + crypto::base64Encode(accepted.token);
            if (!accepted.error.empty()) {
              NN_LOG_INFO(_log, "a Negotiate ticket is refused: {}", accepted.error);
              connection->keepPrincipal(nullptr);
              unauthorized(*connection, reply);
              return;
            }
            std::shared_ptr<const http::Principal> principal = principalOf(accepted.name, *cache);
            if (principal == nullptr) {
              // Kerberos knows the user, this server doesn't: the plugins with roles answer
              NN_LOG_INFO(_log, "{} is not a user here", accepted.name);
              connection->keepPrincipal(nullptr);
              return;
            }
            if (!accepted.token.empty()) {
              connection->getResponse().setHeader("WWW-Authenticate", reply); // the client authenticates the server
            }
            connection->getRequest().setPrincipal(principal);
            if (_keepConnection) {
              connection->keepPrincipal(std::move(principal));
            }
          });
    });
  }

private:
  using Cache = std::unordered_map<std::string, std::shared_ptr<const http::Principal>>;
  static constexpr size_t MaxCached = 10000;

  /// The user of a principal of Kerberos, nullptr if it is not one here
  std::shared_ptr<const http::Principal> principalOf(const std::string &principal, Cache &cache) const {
    std::string_view name = principal;
    if (!_realm.empty()) {
      const size_t at = name.rfind('@');
      if (at == std::string_view::npos || name.substr(at + 1) != _realm) {
        return nullptr;
      }
      name = name.substr(0, at);
    }
    if (_withUsers) {
      const auto found = _users.find(name);
      return found == _users.end() ? nullptr : found->second;
    }
    // A user without roles: one Principal per name and thread
    auto cached = cache.find(std::string(name));
    if (cached == cache.end()) {
      if (cache.size() >= MaxCached) {
        cache.clear();
      }
      cached = cache
                   .emplace(std::string(name),
                            std::make_shared<http::Principal>(http::Principal{std::string(name), {}, "Negotiate"}))
                   .first;
    }
    return cached->second;
  }

  log::Logger *_log;
  std::shared_ptr<const Credential> _credential;
  std::string _realm;
  bool _withUsers = false;
  bool _keepConnection = true;
  std::unordered_map<std::string, std::shared_ptr<const http::Principal>, util::StringHash, std::equal_to<>> _users;
};

} // namespace

std::unique_ptr<HttpPlugin> createKerberosAuth(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<KerberosAuth>(node, entry);
}

#else

std::unique_ptr<HttpPlugin> createKerberosAuth(HttpServerNode &, const ConfigValue &entry) {
  throw ConfigError(entry.location(), "KerberosAuth needs nodenative built with GSSAPI (-DNNATIVE_GSSAPI=ON)");
}

#endif

} // namespace native::engine
