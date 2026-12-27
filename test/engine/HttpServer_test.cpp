#include "../TestCerts.hpp"
#include "../TestPlatform.hpp"
#include <native/crypto/Jwt.hpp>
#include <native/crypto/PBKDF2.hpp>
#include <native/crypto/utils.hpp>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/HttpServerNode.hpp>
#include <native/native.hpp>

#include "test_msgs.hpp"

#include <gtest/gtest.h>

#include <openssl/evp.h>
#include <openssl/pem.h>

#if NNATIVE_GSSAPI
#include <fcntl.h>
#include <gssapi/gssapi.h>
#include <gssapi/gssapi_ext.h>
#include <gssapi/gssapi_krb5.h>
#include <spawn.h> // the KDC
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>

using namespace native;
using namespace native::engine;

namespace {

/// A plugin of the tests: GET /hello/:name under its path
class Hello : public HttpPlugin {
public:
  Hello(HttpServerNode &, const ConfigValue &entry)
      : _greeting(entry.has("greeting") ? entry["greeting"].asString() : "hello") {}

  void setup(http::ServerPlugin &router, size_t thread) override {
    router.getSync("/hello/:name", [this, thread](std::shared_ptr<http::ServerConnection> c) {
      const http::Principal *user = c->getRequest().getPrincipal();
      c->getResponse().end(_greeting + " " + c->getRequest().getUriTemplateValues()["name"].getString() +
                           " on thread " + std::to_string(thread) +
                           (user ? " for " + user->name + " by " + user->scheme : std::string()));
    });
  }

private:
  std::string _greeting;
};

std::mutex jwksMutex;
std::string jwks; // served by the plugin Jwks

/// A plugin of the tests: GET /jwks, the keys of an issuer of tokens that the test changes
class Jwks : public HttpPlugin {
public:
  Jwks(HttpServerNode &, const ConfigValue &) {}

  void setup(http::ServerPlugin &router, size_t) override {
    router.getSync("/jwks", [](std::shared_ptr<http::ServerConnection> c) {
      std::lock_guard<std::mutex> lock(jwksMutex);
      c->getResponse().setHeader("Content-Type", "application/json");
      c->getResponse().end(jwks);
    });
  }
};

} // namespace

NN_REGISTER_HTTP_PLUGIN(Hello, "greeting")
NN_REGISTER_HTTP_PLUGIN(Jwks)

namespace {

const std::string Cert(testCert("cert.pem"));

class TempDir {
public:
  TempDir() : _dir("nnhttp"), _path(_dir.path()) {}
  const std::string &path() const { return _path; }
  void write(const std::string &name, const std::string &text) const {
    std::filesystem::create_directories(std::filesystem::path(_path + "/" + name).parent_path());
    std::ofstream(_path + "/" + name, std::ios::binary) << text;
  }

private:
  nntest::TempDir _dir;
  std::string _path;
};

/// A port that is free now, for TCP and UDP
int freePort() {
  for (int attempt = 0; attempt < 100; ++attempt) {
    const nntest::TestSocket tcp = nntest::TestSocket::tcpListener();
    const uint16_t port = tcp.port();
    if (tcp && nntest::TestSocket::udpBound(0, port)) {
      return port;
    }
  }
  throw std::runtime_error("no free port");
}

struct Reply {
  int status = 0;
  std::string body;
  std::string contentType;
  std::string contentEncoding;
  std::string cacheControl;
  std::string etag;
  std::string wwwAuthenticate;
};

/// Sends requests from a loop of the test's thread
class Client {
public:
  std::string certFile; // of the client
  std::string keyFile;
  std::string caFile = Cert;  // the authority of the server's certificate
  bool expectFailure = false; // of the connection
  Reply get(const std::string &url,
            http::HttpVersion version,
            std::vector<std::pair<std::string, std::string>> headers = {}) {
    return send("GET", url, version, std::move(headers));
  }
  Reply send(const std::string &method,
             const std::string &url,
             http::HttpVersion version,
             std::vector<std::pair<std::string, std::string>> headers = {},
             const std::string &body = {}) {
    std::shared_ptr<Loop> loop = Loop::Create();
    Reply reply;
    std::shared_ptr<http::ClientRequest> request = http::ClientRequest::Create(loop, method, url);
    request->setHttpVersion(version);
    request->setCaFile(caFile);
    request->setTimeout(10);
    if (!certFile.empty()) {
      request->setCertificate(certFile, keyFile);
    }
    for (const auto &[name, value] : headers) {
      request->setHeader(name, value);
    }
    request->end(body)
        .then([&reply](std::shared_ptr<http::ClientResponse> response) {
          reply.status = response->getStatusCode();
          reply.body = response->getBody();
          reply.contentType = response->getHeader("Content-Type");
          reply.contentEncoding = response->getHeader("Content-Encoding");
          reply.cacheControl = response->getHeader("Cache-Control");
          reply.etag = response->getHeader("ETag");
          reply.wwwAuthenticate = response->getHeader("WWW-Authenticate");
        })
        .error([this, &url](const FutureError &e) {
          if (!expectFailure) {
            ADD_FAILURE() << url << ": " << e.message();
          }
        });
    loop->run();
    return reply;
  }
};

const std::string Page = "<html>app</html>";
const std::string Browser = "text/html,application/xhtml+xml,*/*;q=0.8";

} // namespace

TEST(HttpServer, ServesPluginsOnEveryVersion) {
  TempDir ui;
  ui.write("index.html", Page);
  ui.write("app.js", "let app = 1;");
  ui.write("app.js.br", "brotli bytes");
  ui.write("docs/index.html", "docs");
  ui.write("a b.txt", "space");
  const std::string plain = "127.0.0.1:" + std::to_string(freePort());
  const std::string secure = "127.0.0.1:" + std::to_string(freePort()); // https and h3: TCP and UDP

  Engine engine;
  std::string config = R"(
nodes:
  - type: HttpServer
    name: web
    params:
      threads: 2
      listeners:
        - http: )" + plain +
                       R"(
        - https: )" + secure +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
)";
#endif
  config += R"(
      plugins:
        - type: Hello
          path: /api/:version
          greeting: hi
        - type: StaticFile
          root: )" +
            ui.path() + R"(
          spa: true
          cache: 1h
)";
  engine.configure(parseYaml(config, "test.yaml"));
  auto *node = dynamic_cast<HttpServerNode *>(engine.findNode("web"));
  ASSERT_NE(node, nullptr);
  EXPECT_FALSE(node->listening());
  engine.start();
  EXPECT_TRUE(node->listening());

  struct Version {
    std::string schema;
    http::HttpVersion version;
  };
  std::vector<Version> versions = {{"http", http::HttpVersion::Http1},
                                   {"http", http::HttpVersion::Http2},
                                   {"https", http::HttpVersion::Http1},
                                   {"https", http::HttpVersion::Auto}};
#if NNATIVE_HTTP3
  versions.push_back({"https", http::HttpVersion::Http3});
#endif
  Client client;
  for (const Version &version : versions) {
    const std::string base = version.schema + "://" + (version.schema == "http" ? plain : secure);
    SCOPED_TRACE(base + " version " + std::to_string(int(version.version)));

    Reply reply = client.get(base + "/api/v1/hello/ann", version.version);
    EXPECT_EQ(reply.status, 200);
    EXPECT_TRUE(reply.body.starts_with("hi ann on thread ")) << reply.body;

    reply = client.get(base + "/", version.version);
    EXPECT_EQ(reply.body, Page);
    EXPECT_EQ(reply.contentType, "text/html; charset=utf-8");
    EXPECT_EQ(reply.cacheControl, "no-cache");

    reply = client.get(base + "/app.js", version.version);
    EXPECT_EQ(reply.body, "let app = 1;");
    EXPECT_EQ(reply.contentType, "text/javascript; charset=utf-8");
    EXPECT_EQ(reply.contentEncoding, "");
    EXPECT_EQ(reply.cacheControl, "public, max-age=3600");
    const std::string etag = reply.etag;
    EXPECT_EQ(etag.size(), 18u);

    reply = client.get(base + "/app.js", version.version, {{"Accept-Encoding", "gzip, br"}});
    EXPECT_EQ(reply.body, "brotli bytes");
    EXPECT_EQ(reply.contentEncoding, "br");
    EXPECT_EQ(client.get(base + "/app.js", version.version, {{"Accept-Encoding", "br;q=0, gzip"}}).body,
              "let app = 1;");

    reply = client.get(base + "/app.js", version.version, {{"If-None-Match", etag}});
    EXPECT_EQ(reply.status, 304);
    EXPECT_EQ(reply.body, "");

    EXPECT_EQ(client.get(base + "/docs/", version.version).body, "docs");
    EXPECT_EQ(client.get(base + "/docs", version.version).body, "docs");
    EXPECT_EQ(client.get(base + "/a%20b.txt", version.version).body, "space");

    // A route of the application: the index, for a browser only
    reply = client.get(base + "/orders/42", version.version, {{"Accept", Browser}});
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.body, Page);
    EXPECT_EQ(client.get(base + "/orders/42", version.version).status, 404);
    EXPECT_EQ(client.get(base + "/missing.png", version.version, {{"Accept", Browser}}).status, 404);
    EXPECT_EQ(client.get(base + "/../secret", version.version).status, 404);
    EXPECT_EQ(client.get(base + "/%2e%2e/secret", version.version).status, 404);
    // Hello doesn't know it: the static files come next, without a file
    EXPECT_EQ(client.get(base + "/api/v1/nothing", version.version).status, 404);
  }

  engine.stop();
  EXPECT_FALSE(node->listening());
}

TEST(HttpServer, ConfigErrors) {
  TempDir ui;
  ui.write("app.js", "1");
  const auto error = [](const std::string &params) -> std::string {
    Engine engine;
    try {
      engine.configure(parseYaml("nodes:\n  - type: HttpServer\n    params: " + params, "test.yaml"));
    } catch (const ConfigError &e) {
      return e.what();
    }
    return "no error";
  };
  const auto contains = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos;
  };
  EXPECT_TRUE(contains(error("{}"), "needs listeners")) << error("{}");
  EXPECT_TRUE(contains(error("{listeners: [{ftp: ':21'}]}"), "unknown key ftp"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':0'}]}"), "port from 1 to 65535"));
  EXPECT_TRUE(contains(error("{listeners: [{http: 'nohost'}]}"), "host:port"));
  EXPECT_TRUE(contains(error("{listeners: [{https: ':8443'}]}"), "needs cert and key"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80', https: ':443'}]}"), "one protocol"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80', cert: a.pem}]}"), "use https"));
  EXPECT_TRUE(
      contains(error("{listeners: [{https: ':443', cert: a, key: b, clientCert: require}]}"), "needs clientCa"));
  EXPECT_TRUE(
      contains(error("{listeners: [{https: ':443', cert: a, key: b, clientCert: maybe}]}"), "request or require"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], threads: 0}"), "at least 1"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], port: 1}"), "unknown key port"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], plugins: [{type: Nope}]}"), "unknown HTTP plugin Nope"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], plugins: [{path: /}]}"), "with its type"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], plugins: [{type: Hello, x: 1}]}"), "unknown key x"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], plugins: [{type: Hello, path: api}]}"), "starts with '/'"));
  EXPECT_TRUE(
      contains(error("{listeners: [{http: ':80'}], plugins: [{type: Hello, path: '/(a)'}]}"), "capturing group"));
  EXPECT_TRUE(contains(error("{listeners: [{http: ':80'}], plugins: [{type: StaticFile}]}"), "needs root"));
  EXPECT_TRUE(
      contains(error("{listeners: [{http: ':80'}], plugins: [{type: StaticFile, root: /no/such/dir}]}"), "no folder"));
  EXPECT_TRUE(contains(
      error("{listeners: [{http: ':80'}], plugins: [{type: StaticFile, root: '" + ui.path() + "', spa: true}]}"),
      "needs index.html"));
  EXPECT_TRUE(contains(
      error("{listeners: [{http: ':80'}], plugins: [{type: StaticFile, root: '" + ui.path() + "', maxSize: 0}]}"),
      "larger than maxSize"));
}

TEST(HttpServer, PortInUse) {
  const int port = freePort();
  const std::string config =
      "nodes:\n  - type: HttpServer\n    params: {listeners: [{http: '127.0.0.1:" + std::to_string(port) + "'}]}";
  Engine first;
  first.configure(parseYaml(config, "test.yaml"));
  first.start();
  Engine second;
  second.configure(parseYaml(config, "test.yaml"));
  try {
    second.start();
    // SO_REUSEPORT (Linux): both listen, the kernel balances the connections
    second.stop();
  } catch (const std::exception &e) {
    EXPECT_NE(std::string(e.what()).find("HttpServer"), std::string::npos) << e.what();
  }
  first.stop();
}

TEST(HttpServer, BasicAndTokenAuth) {
  const std::string plain = "127.0.0.1:" + std::to_string(freePort());
  const std::string secure = "127.0.0.1:" + std::to_string(freePort());
  const std::string token = "token-of-bob";
  Engine engine;
  std::string config = R"(
tables:
  - name: staff
    rows:
      - { name: ann, roles: "admin, viewer", password: ')" +
                       crypto::hashPassword("pw-ann", 1000) + R"(' }
      - { name: bob, roles: viewer, password: ')" +
                       crypto::hashPassword("pw-bob", 1000) + R"(' }
      - { name: eve, roles: admin }
  - name: keys
    rows:
      - { hash: ')" + crypto::toHex(crypto::sha256(token)) +
                       R"(', name: bob }
nodes:
  - type: HttpServer
    name: web
    params:
      listeners:
        - http: )" + plain +
                       R"(
        - https: )" + secure +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
)";
#endif
  config += R"(
      plugins:
        - { type: BasicAuth, users: staff, realm: test }
        - { type: TokenAuth, tokens: keys, users: staff }
        - { type: Hello, path: /open }
        - { type: Hello, path: /admin, roles: [admin] }
        - { type: Hello, path: /users, roles: "*" }
)";
  engine.configure(parseYaml(config, "test.yaml"));
  engine.start();

  std::vector<std::pair<std::string, http::HttpVersion>> versions = {{"http://" + plain, http::HttpVersion::Http1},
                                                                     {"https://" + secure, http::HttpVersion::Auto}};
#if NNATIVE_HTTP3
  versions.push_back({"https://" + secure, http::HttpVersion::Http3});
#endif
  const auto basic = [](const std::string &user, const std::string &password) {
    return std::vector<std::pair<std::string, std::string>>{
        {"Authorization", "Basic " + crypto::base64Encode(user + ":" + password)}};
  };
  const std::vector<std::pair<std::string, std::string>> bearer = {{"Authorization", "Bearer " + token}};
  Client client;
  for (const auto &[base, version] : versions) {
    SCOPED_TRACE(base + " version " + std::to_string(int(version)));
    EXPECT_EQ(client.get(base + "/open/hello/x", version).status, 200);

    Reply reply = client.get(base + "/admin/hello/x", version);
    EXPECT_EQ(reply.status, 401);
    EXPECT_EQ(reply.wwwAuthenticate, "Basic realm=\"test\", charset=\"UTF-8\", Bearer");
    EXPECT_EQ(client.get(base + "/users/hello/x", version).status, 401);

    // Twice: checked on the thread pool, then remembered
    for (int i = 0; i < 2; ++i) {
      reply = client.get(base + "/admin/hello/x", version, basic("ann", "pw-ann"));
      EXPECT_EQ(reply.status, 200);
      EXPECT_TRUE(reply.body.starts_with("hello x")) << reply.body;
    }
    reply = client.get(base + "/admin/hello/x", version, basic("ann", "wrong"));
    EXPECT_EQ(reply.status, 401);
    EXPECT_EQ(reply.wwwAuthenticate, "Basic realm=\"test\", charset=\"UTF-8\"");
    EXPECT_EQ(client.get(base + "/open/hello/x", version, basic("nobody", "pw-ann")).status, 401);
    EXPECT_EQ(client.get(base + "/open/hello/x", version, basic("eve", "")).status, 401);
    EXPECT_EQ(client.get(base + "/open/hello/x", version, {{"Authorization", "Basic !!"}}).status, 401);
    EXPECT_EQ(client.get(base + "/admin/hello/x", version, basic("bob", "pw-bob")).status, 403);
    EXPECT_EQ(client.get(base + "/users/hello/x", version, basic("bob", "pw-bob")).status, 200);

    EXPECT_EQ(client.get(base + "/admin/hello/x", version, bearer).status, 403);
    EXPECT_EQ(client.get(base + "/users/hello/x", version, bearer).status, 200);
    reply = client.get(base + "/users/hello/x", version, {{"Authorization", "Bearer wrong"}});
    EXPECT_EQ(reply.status, 401);
    EXPECT_EQ(reply.wwwAuthenticate, "Bearer error=\"invalid_token\"");
  }
  engine.stop();
}

TEST(HttpServer, AuthConfigErrors) {
  const auto error = [](const std::string &tables, const std::string &plugin) -> std::string {
    Engine engine;
    try {
      engine.configure(parseYaml("tables: " + tables +
                                     "\nnodes:\n  - type: HttpServer\n    params: {listeners: "
                                     "[{http: ':80'}], plugins: [" +
                                     plugin + "]}",
                                 "test.yaml"));
    } catch (const ConfigError &e) {
      return e.what();
    }
    return "no error";
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos ? "" : text;
  };
  EXPECT_EQ(has(error("[]", "{type: BasicAuth}"), "no table users"), "");
  EXPECT_EQ(has(error("[{name: users, rows: [{roles: a}]}]", "{type: BasicAuth}"), "no column name"), "");
  EXPECT_EQ(has(error("[{name: users, rows: [{name: a}, {name: a}]}]", "{type: BasicAuth}"), "user a twice"), "");
  EXPECT_EQ(
      has(error("[{name: users, rows: [{name: a}]}]", "{type: BasicAuth}"), "no user of the table has a password"), "");
  EXPECT_EQ(has(error("[]", "{type: TokenAuth}"), "needs tokens"), "");
  EXPECT_EQ(has(error("[{name: t, rows: [{hash: abc, name: a}]}]", "{type: TokenAuth, tokens: t}"), "not a SHA-256"),
            "");
  EXPECT_EQ(has(error("[{name: t, rows: [{hash: abc}]}]", "{type: TokenAuth, tokens: t}"), "columns hash and name"),
            "");
  EXPECT_EQ(has(error("[{name: t, rows: [{hash: '" + std::string(64, 'a') +
                          "', name: x}]}, {name: users, rows: "
                          "[{name: a}]}]",
                      "{type: TokenAuth, tokens: t, users: users}"),
                "has no user"),
            "");
  EXPECT_EQ(has(error("[]", "{type: Hello, roles: []}"), "roles:"), "");
}

TEST(HttpServer, SslAuth) {
  const std::string secure = "127.0.0.1:" + std::to_string(freePort());
  const std::string required = "127.0.0.1:" + std::to_string(freePort());
  Engine engine;
  std::string config = R"(
tables:
  - { name: staff, rows: [{ name: ann, roles: admin }] }
nodes:
  - type: HttpServer
    name: web
    params:
      listeners:
        - https: )" + secure +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
          clientCa: )" +
                       testCert("client-ca.pem") + R"(
        - https: )" + required +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
          clientCa: )" +
                       testCert("client-ca.pem") + R"(
          clientCert: require
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
          clientCa: )" +
            testCert("client-ca.pem") + R"(
)";
#endif
  config += R"(
      plugins:
        - { type: SslAuth, users: staff }
        - { type: Hello, path: /admin, roles: [admin] }
  - type: HttpServer
    name: emails
    params:
      listeners:
        - https: )" +
            std::string("127.0.0.1:") + std::to_string(freePort()) + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
          clientCa: )" +
            testCert("client-ca.pem") + R"(
      plugins:
        - { type: SslAuth, name: email }
        - { type: Hello, roles: "*" }
)";
  engine.configure(parseYaml(config, "test.yaml"));
  engine.start();
  const std::string emails =
      "https://" + dynamic_cast<HttpServerNode *>(engine.findNode("emails"))->listeners()[0].host + ":" +
      std::to_string(dynamic_cast<HttpServerNode *>(engine.findNode("emails"))->listeners()[0].port);

  std::vector<http::HttpVersion> versions = {http::HttpVersion::Http1, http::HttpVersion::Http2};
#if NNATIVE_HTTP3
  versions.push_back(http::HttpVersion::Http3);
#endif
  for (const http::HttpVersion version : versions) {
    SCOPED_TRACE("version " + std::to_string(int(version)));
    Client anonymous;
    EXPECT_EQ(anonymous.get("https://" + secure + "/admin/hello/x", version).status, 401);

    Client ann;
    ann.certFile = testCert("client-cert.pem");
    ann.keyFile = testCert("client-key.pem");
    Reply reply = ann.get("https://" + secure + "/admin/hello/x", version);
    EXPECT_EQ(reply.status, 200);
    EXPECT_TRUE(reply.body.ends_with(" for ann by Certificate")) << reply.body;
    if (version != http::HttpVersion::Http3) {
      EXPECT_TRUE(ann.get(emails + "/hello/x", version).body.ends_with(" for ann@example.com by Certificate"));
      EXPECT_EQ(ann.get("https://" + required + "/admin/hello/x", version).status, 200);
      anonymous.expectFailure = true;
      EXPECT_EQ(anonymous.get("https://" + required + "/admin/hello/x", version).status, 0);
    }

    // Signed by another authority: the handshake fails
    Client untrusted;
    untrusted.certFile = testCert("untrusted-cert.pem");
    untrusted.keyFile = testCert("untrusted-key.pem");
    untrusted.expectFailure = true;
    EXPECT_EQ(untrusted.get("https://" + secure + "/admin/hello/x", version).status, 0);

    // Signed by the authority, but expired: the handshake fails too
    Client expired;
    expired.certFile = testCert("expired-client-cert.pem");
    expired.keyFile = testCert("expired-client-key.pem");
    expired.expectFailure = true;
    EXPECT_EQ(expired.get("https://" + secure + "/admin/hello/x", version).status, 0);
  }
  engine.stop();

  Engine noCa;
  EXPECT_THROW(noCa.configure(parseYaml(R"(
nodes:
  - type: HttpServer
    params:
      listeners: [{https: ':8443', cert: a.pem, key: b.pem}]
      plugins: [{type: SslAuth}]
)",
                                        "test.yaml")),
               ConfigError);
}

// A server whose certificate is expired, or not valid yet: the clients refuse it, in every version. The same
// certificate within its dates is accepted.
TEST(HttpServer, ServerCertificateDates) {
  struct Case {
    std::string cert, key;
    int status; // 0: the handshake fails
  };
  for (const Case &test : {Case{testCert("cert.pem"), testCert("key.pem"), 200},
                           Case{testCert("expired-cert.pem"), testCert("expired-key.pem"), 0},
                           Case{testCert("future-cert.pem"), testCert("future-key.pem"), 0}}) {
    SCOPED_TRACE(test.cert);
    const std::string secure = "127.0.0.1:" + std::to_string(freePort());
    const std::string &cert = test.cert, &key = test.key;
    Engine engine;
    std::string config = R"(
nodes:
  - type: HttpServer
    name: web
    params:
      listeners:
        - https: )" + secure +
                         R"(
          cert: )" + cert +
                         R"(
          key: )" + key + R"(
)";
#if NNATIVE_HTTP3
    config += R"(
        - h3: )" +
              secure + R"(
          cert: )" +
              cert + R"(
          key: )" +
              key + R"(
)";
#endif
    config += R"(
      plugins:
        - { type: Hello, path: /open }
)";
    engine.configure(parseYaml(config, "test.yaml"));
    engine.start();
    std::vector<http::HttpVersion> versions = {http::HttpVersion::Http1, http::HttpVersion::Http2};
#if NNATIVE_HTTP3
    versions.push_back(http::HttpVersion::Http3);
#endif
    for (const http::HttpVersion version : versions) {
      SCOPED_TRACE("version " + std::to_string(int(version)));
      Client client;
      client.caFile = cert; // trusted: only the dates differ
      client.expectFailure = test.status == 0;
      EXPECT_EQ(client.get("https://" + secure + "/open/hello/x", version).status, test.status);
    }
    engine.stop();
  }
}

namespace {

/// A new private key in PEM: "P-256", "ED25519"
std::string newKey(const std::string &type) {
  EVP_PKEY *pkey = type.starts_with("P-") ? EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", type.c_str())
                                          : EVP_PKEY_Q_keygen(nullptr, nullptr, type.c_str());
  BIO *bio = BIO_new(BIO_s_mem());
  PEM_write_bio_PrivateKey(bio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
  char *data = nullptr;
  const long size = BIO_get_mem_data(bio, &data);
  std::string pem(data, size_t(size));
  BIO_free(bio);
  EVP_PKEY_free(pkey);
  return pem;
}

void setJwks(const std::vector<std::string> &keys) {
  std::string json = R"({"keys": [)";
  for (const std::string &key : keys) {
    json += (json.back() == '[' ? "" : ",") + key;
  }
  std::lock_guard<std::mutex> lock(jwksMutex);
  jwks = json + "]}";
}

} // namespace

TEST(HttpServer, OAuth) {
  const std::string keyA = newKey("P-256");
  const std::string keyB = newKey("ED25519");
  const std::string other = newKey("P-256");
  const std::string jwkA = crypto::publicJwk(keyA, "ES256", "a");
  setJwks({jwkA});
  TempDir dir;
  {
    std::lock_guard<std::mutex> lock(jwksMutex);
    dir.write("jwks.json", jwks);
  }
  const int64_t now =
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const std::string exp = R"("exp":)" + std::to_string(now + 300);
  const std::string issuer = R"("iss":"https://issuer.test")";
  const auto sign = [](const std::string &key, const std::string &kid, const std::string &claims,
                       const std::string &alg = "ES256") { return crypto::signJwt("{" + claims + "}", key, alg, kid); };
  const auto bearer = [](const std::string &token) {
    return std::vector<std::pair<std::string, std::string>>{{"Authorization", "Bearer " + token}};
  };

  const std::string plain = "127.0.0.1:" + std::to_string(freePort());
  const std::string secure = "127.0.0.1:" + std::to_string(freePort());
  const std::string keys = "127.0.0.1:" + std::to_string(freePort());
  const std::string fetched = "127.0.0.1:" + std::to_string(freePort());
  std::string config = R"(
tables:
  - { name: staff, rows: [{ name: ann@example.com, roles: admin }] }
nodes:
  - type: HttpServer
    name: issuer
    params:
      listeners: [{ http: ')" +
                       keys + R"(' }]
      plugins: [{ type: Jwks }]
  - type: HttpServer
    name: web
    params:
      listeners:
        - http: )" + plain +
                       R"(
        - https: )" + secure +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
)";
#endif
  config += R"(
      plugins:
        - type: OAuth
          issuer: https://issuer.test
          audience: web
          jwks: )" +
            dir.path() + R"(/jwks.json
          rolesClaim: realm_access.roles
        - { type: Hello, path: /admin, roles: [admin] }
        - { type: Hello, path: /users, roles: "*" }
  - type: HttpServer
    name: fetched
    params:
      listeners: [{ http: ')" +
            fetched + R"(' }]
      plugins:
        - { type: OAuth, issuer: https://issuer.test, jwks: 'http://)" +
            keys + R"(/jwks', name: email, users: staff }
        - { type: Hello, path: /admin, roles: [admin] }
)";
  Engine engine;
  engine.configure(parseYaml(config, "test.yaml"));
  engine.start();

  const std::string admin =
      sign(keyA, "a", issuer + R"(,"aud":["web","other"],"sub":"ann","realm_access":{"roles":["admin"]},)" + exp);
  std::vector<std::pair<std::string, http::HttpVersion>> versions = {{"http://" + plain, http::HttpVersion::Http1},
                                                                     {"https://" + secure, http::HttpVersion::Auto}};
#if NNATIVE_HTTP3
  versions.emplace_back("https://" + secure, http::HttpVersion::Http3);
#endif
  Client client;
  for (const auto &[base, version] : versions) {
    SCOPED_TRACE(base + " " + std::to_string(int(version)));
    for (int i = 0; i < 2; ++i) { // checked, then remembered
      const Reply reply = client.get(base + "/admin/hello/x", version, bearer(admin));
      EXPECT_EQ(reply.status, 200);
      EXPECT_TRUE(reply.body.ends_with(" for ann by Bearer")) << reply.body;
    }
  }

  const std::string web = "http://" + plain;
  const auto rejected = [&](const std::string &token, const std::string &why) {
    SCOPED_TRACE(why);
    const Reply reply = client.get(web + "/users/hello/x", http::HttpVersion::Http1, bearer(token));
    EXPECT_EQ(reply.status, 401);
    EXPECT_EQ(reply.wwwAuthenticate, "Bearer error=\"invalid_token\", error_description=\"" + why + "\"");
  };
  const std::string audience = R"(,"aud":"web",)";
  rejected(sign(keyA, "a", issuer + audience + R"("sub":"ann","exp":)" + std::to_string(now - 120)),
           "the token expired");
  rejected(sign(keyA, "a", issuer + audience + R"("sub":"ann","nbf":)" + std::to_string(now + 300) + "," + exp),
           "the token is not valid yet");
  rejected(sign(keyA, "a", R"("iss":"https://other.test")" + audience + R"("sub":"ann",)" + exp),
           "the token is of another issuer");
  rejected(sign(keyA, "a", issuer + R"(,"aud":"api","sub":"ann",)" + exp), "the token is for another audience");
  rejected(sign(keyA, "a", issuer + audience + exp), "the token has no sub");
  rejected(sign(keyA, "a", issuer + audience + R"("sub":"ann")"), "the token has no exp");
  rejected(sign(other, "a", issuer + audience + R"("sub":"ann",)" + exp), "the signature of the JWT is wrong");
  rejected(sign(other, "z", issuer + audience + R"("sub":"ann",)" + exp), "no key z for ES256");
  rejected(crypto::base64Encode(R"({"alg":"none"})", true, false) + "." +
               crypto::base64Encode("{" + issuer + audience + R"("sub":"ann",)" + exp + "}", true, false) + ".",
           "the algorithm none is refused");
  rejected(sign(keyA, "a", issuer + audience + R"("sub":"ann","exp":-1e300)"), "the token expired");
  EXPECT_EQ(client.get(web + "/users/hello/x", http::HttpVersion::Http1,
                       bearer(sign(keyA, "a", issuer + audience + R"("sub":"ann","exp":1e300)")))
                .status,
            200);

  // A user without the role, and requests without a JWT: for the next plugins, here the check of the roles
  const std::string viewer = sign(keyA, "a", issuer + audience + R"("sub":"bob",)" + exp);
  EXPECT_EQ(client.get(web + "/admin/hello/x", http::HttpVersion::Http1, bearer(viewer)).status, 403);
  EXPECT_TRUE(client.get(web + "/users/hello/x", http::HttpVersion::Http1, bearer(viewer))
                  .body.ends_with(" for bob by Bearer"));
  for (const auto &headers : {bearer("abc"), std::vector<std::pair<std::string, std::string>>{}}) {
    const Reply reply = client.get(web + "/users/hello/x", http::HttpVersion::Http1, headers);
    EXPECT_EQ(reply.status, 401);
    EXPECT_EQ(reply.wwwAuthenticate, "Bearer");
  }

  // Keys of a URL, and users of a table
  const std::string other_web = "http://" + fetched;
  const std::string ann = sign(keyA, "a", issuer + R"(,"email":"ann@example.com",)" + exp);
  Reply reply = client.get(other_web + "/admin/hello/x", http::HttpVersion::Http1, bearer(ann));
  EXPECT_EQ(reply.status, 200);
  EXPECT_TRUE(reply.body.ends_with(" for ann@example.com by Bearer")) << reply.body;
  EXPECT_EQ(client
                .get(other_web + "/admin/hello/x", http::HttpVersion::Http1,
                     bearer(sign(keyA, "a", issuer + R"(,"email":"bob@example.com",)" + exp)))
                .wwwAuthenticate,
            "Bearer error=\"invalid_token\", error_description=\"unknown user\"");
  // A new key of the issuer: a token of it reads the keys again
  setJwks({jwkA, crypto::publicJwk(keyB, "EdDSA", "b")});
  reply = client.get(other_web + "/admin/hello/x", http::HttpVersion::Http1,
                     bearer(sign(keyB, "b", issuer + R"(,"email":"ann@example.com",)" + exp, "EdDSA")));
  EXPECT_EQ(reply.status, 200) << reply.wwwAuthenticate;
  // ... but not again for the next unknown key at once
  EXPECT_EQ(client
                .get(other_web + "/admin/hello/x", http::HttpVersion::Http1,
                     bearer(sign(other, "c", issuer + R"(,"email":"ann@example.com",)" + exp)))
                .wwwAuthenticate,
            "Bearer error=\"invalid_token\", error_description=\"no key c for ES256\"");
  engine.stop();
}

TEST(HttpServer, OAuthStopsItsRequests) {
  // A server that never answers: the kernel accepts the connections, nobody reads them
  nntest::TestSocket silent = nntest::TestSocket::tcpListener();
  ASSERT_TRUE(silent);

  Engine engine;
  engine.configure(parseYaml(R"(
nodes:
  - type: HttpServer
    params:
      threads: 2
      listeners: [{ http: '127.0.0.1:)" +
                                 std::to_string(freePort()) + R"(' }]
      plugins:
        - { type: OAuth, issuer: https://issuer.test, jwks: 'http://127.0.0.1:)" +
                                 std::to_string(silent.port()) + R"(/jwks' }
)",
                             "test.yaml"));
  engine.start();
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto start = std::chrono::steady_clock::now();
  engine.stop(); // the requests for the keys wait 10 s otherwise
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
  silent.close();
}

TEST(HttpServer, OAuthConfigErrors) {
  TempDir dir;
  dir.write("empty.json", R"({"keys": []})");
  dir.write("wrong.json", R"({"keys": 1})");
  const auto error = [](const std::string &plugin) -> std::string {
    Engine engine;
    try {
      engine.configure(
          parseYaml("nodes:\n  - type: HttpServer\n    params: {listeners: [{http: ':80'}], plugins: [" + plugin + "]}",
                    "test.yaml"));
    } catch (const ConfigError &e) {
      return e.what();
    }
    return "no error";
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos ? "" : text;
  };
  const std::string files = dir.path();
  EXPECT_EQ(has(error("{type: OAuth, jwks: a.json}"), "needs issuer"), "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x}"), "needs jwks"), "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x, jwks: " + files + "/none.json}"), "cannot read"), "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x, jwks: " + files + "/empty.json}"), "no key that signs"), "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x, jwks: " + files + "/wrong.json}"), "an array keys"), "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x, jwks: " + files + "/empty.json, jwksCa: ca.pem}"), "jwksCa is for"),
            "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x, jwks: 'https://a/b', users: nothing}"), "nothing"), "");
  EXPECT_EQ(has(error("{type: OAuth, issuer: x, jwks: 'https://a/b', scope: x}"), "scope"), "");
  EXPECT_EQ(error("{type: OAuth, issuer: x, jwks: 'https://a/b', refresh: 5m, leeway: 10s}"), "no error");
}

namespace {

/// Records the Orders it gets, and the threads that call it
class OrderRecorder : public NodeBase {
public:
  OrderRecorder(Engine &engine, const NodeConfig &config) : NodeBase(engine, config) {
    subscribeMsg<test_msgs::OrderMsg, MainSymbol, &OrderRecorder::onOrder>("Orders");
  }
  void onOrder(SymbolId symbol, const test_msgs::OrderMsg &order) {
    std::lock_guard<std::mutex> lock(mutex);
    orders.emplace_back(symbol, order.orderId, order.qty);
    threads.insert(std::this_thread::get_id());
  }

  std::mutex mutex;
  std::vector<std::tuple<SymbolId, uint64_t, uint32_t>> orders;
  std::set<std::thread::id> threads;
};

struct ListingItem {
  uint32_t venue;
  uint32_t lot;
  NN_FIELDS(ListingItem, venue, lot)
};

/// A symbol with a parent and an array
struct StockSym {
  MainSymbol h;
  NN_VSYM("test.Stock", 1, (ListingItem, listings))
  uint32_t currency;
  uint32_t _pad0;
  NN_FIELDS(StockSym, h, currency)
};

/// Without NN_FIELDS: no JSON
struct BareSym {
  NN_SYM("test.Bare", 1)
  uint64_t key;
  uint64_t hash() const { return key; }
  bool operator==(const BareSym &) const = default;
};

/// Names the symbol it hedges with
struct HedgeMsg {
  NN_MSG("test.Hedge", 1)
  MainSymbol::Id with;
  int64_t qty;
  NN_FIELDS(HedgeMsg, with, qty)
};

/// A symbol that names another
struct LegSym {
  NN_SYM("test.Leg", 1)
  MainSymbol h;
  MainSymbol::Id of;
  NN_FIELDS(LegSym, h, of)
};

Registry &messagesRegistry() {
  static Registry registry = [] {
    Registry r;
    r.addSymbol<StockSym>();
    r.addSymbol<BareSym>();
    r.addSymbol<LegSym>();
    r.addMessage<HedgeMsg>();
    r.addMessage<test_msgs::OrderMsg>();
    r.addMessage<test_msgs::BookMsg>();
    r.addMessage<test_msgs::QuoteMsg>();
    r.addNode("OrderRecorder", nodeFactory<OrderRecorder>());
    return r;
  }();
  return registry;
}

} // namespace

TEST(HttpServer, MsgPublisherAndLvc) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(R"(
tables:
  - { name: stocks, rows: [{ name: AAPL }, { name: MSFT }, { name: "BRK B" }] }
symbols:
  - { type: main, capacity: 16, table: stocks }
nodes:
  - type: LVC
    name: latest
    params: { symbols: main, messages: [Quotes] }
  - type: OrderRecorder
    name: recorder
    thread: web
  - type: HttpServer
    name: web
    thread: web
    params:
      threads: 3
      listeners: [{ http: ')" + address +
                                 R"(' }]
      plugins:
        - type: MsgPublisher
          path: /publish
          symbols: main
          messages:
            Quotes: md.Quote
            Orders: trading.Order
            Book: { type: md.Book, capacities: [4, 2] }
        - { type: Lvc, path: /latest, messages: [Quotes], symbols: main }
)",
                             "test.yaml"));
  engine.start();
  const std::string base = "http://" + address;
  const auto post = [&](const std::string &path, const std::string &body) {
    return Client().send("POST", base + path, http::HttpVersion::Http1, {{"Content-Type", "application/json"}}, body);
  };
  const auto get = [&](const std::string &path) { return Client().get(base + path, http::HttpVersion::Http1); };

  // Every thread takes requests: all are published on the server's first thread
  for (int i = 0; i < 9; ++i) {
    const Reply reply = post("/publish/Orders/MSFT", R"({"orderId": )" + std::to_string(i) + R"(, "qty": 5})");
    EXPECT_EQ(reply.status, 200) << reply.body;
    EXPECT_EQ(reply.body, "{\"published\":1}\n");
    EXPECT_EQ(reply.contentType, "application/json");
  }
  EXPECT_EQ(post("/publish/Orders", R"([{"orderId": 100}, {"orderId": 101, "qty": 2}])").body, "{\"published\":2}\n");
  auto &recorder = dynamic_cast<OrderRecorder &>(*engine.findNode("recorder"));
  {
    std::lock_guard<std::mutex> lock(recorder.mutex);
    ASSERT_EQ(recorder.orders.size(), 11u);
    EXPECT_EQ(recorder.threads.size(), 1u);
    EXPECT_EQ(recorder.orders[0], std::make_tuple(SymbolId(1), uint64_t(0), uint32_t(5)));
    EXPECT_EQ(recorder.orders[10], std::make_tuple(UndefinedSymbol, uint64_t(101), uint32_t(2)));
  }
  EXPECT_EQ(post("/publish/Book/AAPL", R"({"instrumentId": 1, "levels": [{"price": 10, "qty": 1}]})").status, 200);

  // Through the LVC node: the latest quote of each symbol
  EXPECT_EQ(post("/publish/Quotes/AAPL", R"({"price": 100})").status, 200);
  EXPECT_EQ(post("/publish/Quotes/AAPL", R"({"price": 101})").status, 200);
  EXPECT_EQ(post("/publish/Quotes/BRK%20B", R"({"price": 7})").status, 200);
  Reply reply = get("/latest/Quotes/AAPL");
  EXPECT_EQ(reply.status, 200);
  EXPECT_EQ(reply.body, R"({"symbol":"AAPL","version":2,"message":{"time":"1970-01-01T00:00:00Z","price":101}})"
                        "\n");
  reply = get("/latest/Quotes");
  EXPECT_EQ(reply.body, R"([{"symbol":"AAPL","version":2,"message":{"time":"1970-01-01T00:00:00Z","price":101}},)"
                        R"({"symbol":"BRK B","version":1,"message":{"time":"1970-01-01T00:00:00Z","price":7}}])"
                        "\n");
  EXPECT_EQ(get("/latest/Quotes/MSFT").status, 404);
  EXPECT_EQ(get("/latest/Quotes/IBM").status, 404);
  EXPECT_EQ(get("/latest/Orders/AAPL").body, "{\"error\":\"no message Orders here\"}\n");

  // What is refused, and nothing of it published
  const auto refused = [&](const std::string &path, const std::string &body, int status, const std::string &error) {
    SCOPED_TRACE(path + " " + body);
    const Reply answer = post(path, body);
    EXPECT_EQ(answer.status, status);
    EXPECT_NE(answer.body.find(error), std::string::npos) << answer.body;
  };
  refused("/publish/Trades/AAPL", "{}", 404, "no message Trades here");
  refused("/publish/Orders/IBM", "{}", 404, "unknown symbol IBM");
  refused("/publish/Orders/AAPL", "[1", 400, "the body is the JSON of a message");
  refused("/publish/Orders/AAPL", "7", 400, "the body is the JSON of a message");
  refused("/publish/Orders/AAPL", R"({"orderId": 1, "size": 2})", 400, "size");
  refused("/publish/Orders/AAPL", R"([{"orderId": 1}, {"qty": -1}])", 400, "[1] ");
  {
    std::lock_guard<std::mutex> lock(recorder.mutex);
    EXPECT_EQ(recorder.orders.size(), 11u);
  }
  engine.stop();
}

// The symbol ID fields of messages and symbols are the names of their symbols, both ways
TEST(HttpServer, SymbolIdsAsText) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(R"(
tables:
  - { name: stocks, rows: [{ name: AAPL }, { name: MSFT }] }
symbols:
  - { type: main, capacity: 8, table: stocks }
  - { type: test.Leg, capacity: 8 }
nodes:
  - { type: LVC, name: latest, params: { symbols: main, messages: [Hedges] } }
  - { type: ConflatedDisruptor, name: toWeb, params: { symbols: main, messages: [Hedges] } }
  - type: HttpServer
    name: web
    thread: web
    params:
      listeners: [{ http: ')" + address +
                                 R"(' }]
      plugins:
        - { type: MsgPublisher, path: /publish, symbols: main, messages: { Hedges: test.Hedge } }
        - { type: Lvc, path: /latest, messages: [Hedges], symbols: main }
        - { type: Symbols, path: /symbols, symbols: test.Leg, operations: [create, get] }
        - { type: MsgSubscriber, path: /stream, disruptor: toWeb, symbols: main, poll: 1ms }
)",
                             "test.yaml"));
  engine.start();
  const std::string base = "http://" + address;
  const auto post = [&](const std::string &path, const std::string &body) {
    return Client().send("POST", base + path, http::HttpVersion::Http1, {{"Content-Type", "application/json"}}, body);
  };
  const auto get = [&](const std::string &path) { return Client().get(base + path, http::HttpVersion::Http1); };

  EXPECT_EQ(post("/publish/Hedges/AAPL", R"({"with": "MSFT", "qty": 5})").body, "{\"published\":1}\n");
  EXPECT_EQ(get("/latest/Hedges/AAPL").body, R"({"symbol":"AAPL","version":1,"message":{"with":"MSFT","qty":5}})"
                                             "\n");
  Reply reply;
  for (int i = 0; i < 50 && reply.body.find("\"seq\":1,") == std::string::npos; ++i) {
    reply = get("/stream/poll?after=0&timeout=1");
  }
  EXPECT_EQ(reply.body, R"({"seq":1,"events":[{"seq":1,"message":"Hedges","symbol":"AAPL","data":{"with":"MSFT",)"
                        R"("qty":5}}]})"
                        "\n");
  reply = post("/publish/Hedges/AAPL", R"({"with": "IBM", "qty": 6})");
  EXPECT_EQ(reply.status, 400);
  EXPECT_EQ(reply.body, "{\"error\":\"with: no symbol IBM in the table main\"}\n");

  EXPECT_EQ(post("/symbols/test.Leg/symbols", R"({"h": {"name": "L1"}, "of": "AAPL"})").body,
            "{\"id\":0,\"created\":true}\n");
  EXPECT_EQ(engine.getSymbolTable<LegSym>().at(0).of.id, 0u);
  EXPECT_EQ(get("/symbols/test.Leg/symbols/L1").body, R"({"id":0,"symbol":{"h":{"name":"L1"},"of":"AAPL"}})"
                                                      "\n");
  engine.stop();
}

// Messages of a symbol type: the JSON of symbols, added to a table by a SymbolSubscriber
TEST(HttpServer, MessagesOfSymbols) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(R"(
tables:
  - { name: stocks, rows: [{ name: AAPL }] }
symbols:
  - { type: main, capacity: 8, table: stocks }
  - { type: test.Leg, capacity: 8 }
threads: [{ name: web }]
nodes:
  - { type: SymbolSubscriber, name: legs, params: { symbols: test.Leg, message: Legs } }
  - type: HttpServer
    name: web
    thread: web
    params:
      listeners: [{ http: ')" + address +
                                 R"(' }]
      plugins:
        - { type: MsgPublisher, path: /publish, symbols: main, messages: { Legs: test.Leg } }
)",
                             "test.yaml"));
  engine.start();
  const auto post = [&](const std::string &body) {
    return Client().send("POST", "http://" + address + "/publish/Legs/AAPL", http::HttpVersion::Http1,
                         {{"Content-Type", "application/json"}}, body);
  };
  EXPECT_EQ(post(R"({"h": {"name": "L1"}, "of": "AAPL"})").body, "{\"published\":1}\n");
  SymbolTable<LegSym> legs = engine.getSymbolTable<LegSym>();
  ASSERT_EQ(legs.size(), 1u);
  EXPECT_EQ(legs.at(0).h.nameView(), "L1");
  EXPECT_EQ(legs.at(0).of.id, 0u);
  engine.stop();
}

TEST(HttpServer, TablePlugin) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine;
  std::string config = R"(
tables:
  - name: venues
    rows:
      - { code: XNYS, name: NYSE, country: US, lot: 100 }
      - { code: XLON, name: "LSE \"main\"", country: GB }
      - { code: XNAS, name: Nasdaq, country: US, lot: 1 }
nodes:
  - type: HttpServer
    params:
      listeners: [{ http: ')" +
                       address + R"(' }]
      plugins:
        - type: Table
          path: /ref
          queries:
            venues: venues
            byCountry: { table: venues, key: [country], columns: [code, lot] }
            one: { table: venues, key: [country, code], columns: name }
)";
#if NNATIVE_DUCKDB
  config += R"(
            lots: { sql: "SELECT code FROM venues WHERE lot >= $1 ORDER BY code", params: [min] }
)";
#endif
  engine.configure(parseYaml(config, "test.yaml"));
  engine.start();
  const std::string base = "http://" + address + "/ref/";
  const auto get = [&](const std::string &path) { return Client().get(base + path, http::HttpVersion::Http1); };

  Reply reply = get("venues");
  EXPECT_EQ(reply.status, 200);
  EXPECT_EQ(reply.contentType, "application/json");
  EXPECT_EQ(reply.body, R"([{"code":"XNYS","name":"NYSE","country":"US","lot":100},)"
                        R"({"code":"XLON","name":"LSE \"main\"","country":"GB","lot":null},)"
                        R"({"code":"XNAS","name":"Nasdaq","country":"US","lot":1}])"
                        "\n");
  EXPECT_EQ(get("byCountry?country=US").body, R"([{"code":"XNYS","lot":100},{"code":"XNAS","lot":1}])"
                                              "\n");
  EXPECT_EQ(get("byCountry?country=FR").body, "[]\n");
  EXPECT_EQ(get("one?code=XLON&country=GB").body, R"([{"name":"LSE \"main\""}])"
                                                  "\n");
  reply = get("byCountry");
  EXPECT_EQ(reply.status, 400);
  EXPECT_EQ(reply.body, "{\"error\":\"the query byCountry needs the parameter country\"}\n");
  EXPECT_EQ(get("drop%20table").status, 404);
#if NNATIVE_DUCKDB
  EXPECT_EQ(get("lots?min=50").body, R"([{"code":"XNYS"}])"
                                     "\n");
  EXPECT_EQ(get("lots?min=0").body, R"([{"code":"XNAS"},{"code":"XNYS"}])"
                                    "\n");
  // A value, never SQL
  reply = get("lots?min=0%20OR%201%3D1");
  EXPECT_EQ(reply.status, 400);
  EXPECT_NE(reply.body.find("0 OR 1=1"), std::string::npos) << reply.body;
#endif
  engine.stop();
}

TEST(HttpServer, DataPluginErrors) {
  const auto error = [](const std::string &node, const std::string &plugin) -> std::string {
    Engine engine(messagesRegistry());
    try {
      engine.configure(parseYaml("tables: [{name: t, rows: [{a: 1}]}]\nsymbols: [{type: main, capacity: 4}]\n"
                                 "nodes:\n  - type: HttpServer\n" +
                                     node + "    params: {listeners: [{http: ':80'}], plugins: [" + plugin + "]}",
                                 "test.yaml"));
      engine.start();
      engine.stop();
    } catch (const std::exception &e) {
      return e.what();
    }
    return "no error";
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos ? "" : text;
  };
  const std::string web = "    thread: web\n";
  EXPECT_EQ(has(error("", "{type: MsgPublisher, messages: {Orders: trading.Order}}"), "give the node a thread"), "");
  EXPECT_EQ(has(error(web, "{type: MsgPublisher}"), "needs messages"), "");
  EXPECT_EQ(has(error(web, "{type: MsgPublisher, messages: {Orders: trading.Nope}}"), "unknown message type"), "");
  EXPECT_EQ(has(error(web, "{type: MsgPublisher, messages: {Book: md.Book}}"), "give 2 capacities"), "");
  EXPECT_EQ(
      has(error(web, "{type: MsgPublisher, messages: {Orders: trading.Order}, symbols: nope}"), "unknown symbol type"),
      "");
  EXPECT_EQ(has(error(web, "{type: Lvc, symbols: main}"), "needs messages"), "");
  EXPECT_EQ(has(error(web, "{type: Lvc, messages: [Quotes]}"), "needs symbols"), "");
  EXPECT_EQ(has(error(web, "{type: Lvc, messages: [Quotes], symbols: main}"), "Quotes"), "");
  EXPECT_EQ(has(error(web, "{type: Table}"), "needs queries"), "");
  EXPECT_EQ(has(error(web, "{type: Table, queries: {a: nope}}"), "no table nope"), "");
  EXPECT_EQ(has(error(web, "{type: Table, queries: {a: {table: t, key: [b]}}}"), "no column b"), "");
  EXPECT_EQ(has(error(web, "{type: Table, queries: {a: {table: t, where: x}}}"), "unknown key where"), "");
  EXPECT_EQ(has(error(web, "{type: Table, queries: {a: 1}}"), "a query is a table"), "");
  EXPECT_EQ(has(error(web, "{type: Table, queries: {a: [1]}}"), "a query is a table"), "");
#if !NNATIVE_DUCKDB
  EXPECT_EQ(has(error(web, "{type: Table, queries: {a: {sql: 'SELECT 1'}}}"), "needs nodenative built with DuckDB"),
            "");
#endif
}

namespace {

/// A request of HTTP/1.1 on a socket of its own, to read a streamed response as it comes
class RawStream {
public:
  RawStream(int port, const std::string &path, const std::string &headers = {})
      : _socket(nntest::TestSocket::tcp(uint16_t(port))) {
    if (!_socket) {
      throw std::runtime_error("connect failed");
    }
    request(path, headers);
  }

  /// Another request on the connection; forgets what was received
  void request(const std::string &path, const std::string &headers = {}) {
    _received.clear();
    const std::string text = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" + headers + "\r\n";
    _socket.send(text);
  }

  /// Reads until text has come, false after 5 s
  bool waitFor(const std::string &text) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (_received.find(text) == std::string::npos) {
      if (std::chrono::steady_clock::now() > end) {
        return false;
      }
      if (_socket.readable(50)) {
        char buffer[4096];
        const ssize_t size = _socket.receive(buffer, sizeof(buffer));
        if (size <= 0) {
          return false;
        }
        _received.append(buffer, size_t(size));
      }
    }
    return true;
  }
  const std::string &received() const { return _received; }

private:
  nntest::TestSocket _socket;
  std::string _received;
};

struct SocketReply {
  std::vector<std::string> messages;
  uint16_t code = 0;
  std::string reason;
};

/// A WebSocket from a loop of the test's thread: sends the messages, closes after count messages came, or waits for
/// the server to close
SocketReply webSocket(const std::string &url, http::HttpVersion version, std::vector<std::string> send, size_t count) {
  std::shared_ptr<Loop> loop = Loop::Create();
  SocketReply reply;
  std::shared_ptr<http::WebSocket> socket;
  http::WebSocketClientOptions options;
  options.version = version;
  options.caFile = Cert;
  http::WebSocket::Connect(loop, url, options)
      .then([&](std::shared_ptr<http::WebSocket> connected) {
        socket = connected;
        socket->onMessage([&](std::string_view text, bool) {
          reply.messages.emplace_back(text);
          if (reply.messages.size() == count) {
            socket->close();
          }
        });
        socket->onClose([&](uint16_t code, std::string_view reason) {
          reply.code = code;
          reply.reason = reason;
        });
        for (const std::string &message : send) {
          socket->send(message);
        }
      })
      .error([&url](const FutureError &e) { ADD_FAILURE() << url << ": " << e.message(); });
  loop->run();
  return reply;
}

} // namespace

TEST(HttpServer, MsgSubscriber) {
  const int port = freePort();
  const std::string plain = "127.0.0.1:" + std::to_string(port);
  const std::string secure = "127.0.0.1:" + std::to_string(freePort());
  std::string config = R"(
tables:
  - { name: stocks, rows: [{ name: AAPL }, { name: MSFT }] }
symbols:
  - { type: main, capacity: 16, table: stocks }
nodes:
  - type: ConflatedDisruptor
    name: toWeb
    params: { symbols: main, messages: [Quotes, Orders] }
  - type: HttpServer
    name: web
    thread: web
    params:
      threads: 2
      listeners:
        - http: )" + plain +
                       R"(
        - https: )" + secure +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
)";
#endif
  config += R"(
      plugins:
        - type: MsgPublisher
          path: /publish
          symbols: main
          messages: { Quotes: md.Quote, Orders: trading.Order }
        - { type: MsgSubscriber, path: /stream, disruptor: toWeb, symbols: main, poll: 1ms, history: 100 }
)";
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(config, "test.yaml"));
  engine.start();
  const std::string base = "http://" + plain;
  const auto post = [&](const std::string &path, const std::string &body) {
    EXPECT_EQ(Client().send("POST", base + path, http::HttpVersion::Http1, {}, body).status, 200);
  };
  const auto get = [&](const std::string &path, std::vector<std::pair<std::string, std::string>> headers = {}) {
    return Client().get(base + path, http::HttpVersion::Http1, std::move(headers));
  };
  post("/publish/Quotes/AAPL", R"({"price": 1})");
  post("/publish/Quotes/MSFT", R"({"price": 2})");
  post("/publish/Orders/AAPL", R"({"orderId": 9})");
  const std::string quote1 =
      R"({"seq":1,"message":"Quotes","symbol":"AAPL","data":{"time":"1970-01-01T00:00:00Z","price":1}})";
  const std::string quote2 =
      R"({"seq":2,"message":"Quotes","symbol":"MSFT","data":{"time":"1970-01-01T00:00:00Z","price":2}})";
  const std::string order3 = R"({"seq":3,"message":"Orders","symbol":"AAPL","data":{"orderId":9,"price":0,"qty":0}})";

  // Long polling: answers once there are messages after the number
  Reply reply;
  for (int i = 0; i < 50 && reply.body.find("\"seq\":3,") == std::string::npos; ++i) {
    reply = get("/stream/poll?after=0&timeout=1");
  }
  EXPECT_EQ(reply.status, 200);
  EXPECT_EQ(reply.body, "{\"seq\":3,\"events\":[" + quote1 + "," + quote2 + "," + order3 + "]}\n");
  EXPECT_EQ(get("/stream/poll?after=1&messages=Quotes").body, "{\"seq\":3,\"events\":[" + quote2 + "]}\n");
  EXPECT_EQ(get("/stream/poll?after=99").body, "{\"seq\":3,\"lost\":true,\"events\":[]}\n");
  EXPECT_EQ(get("/stream/poll?after=3&timeout=0").body, "{\"seq\":3,\"events\":[]}\n");

  // Streams that end after limit messages, on every version: the number of the last message, then what came after
  std::vector<std::pair<std::string, http::HttpVersion>> versions = {{"http://" + plain, http::HttpVersion::Http1},
                                                                     {"https://" + secure, http::HttpVersion::Http2}};
#if NNATIVE_HTTP3
  versions.emplace_back("https://" + secure, http::HttpVersion::Http3);
#endif
  for (const auto &[url, version] : versions) {
    SCOPED_TRACE(url + " " + std::to_string(int(version)));
    Client client;
    reply = client.get(url + "/stream?after=0&limit=3", version);
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.contentType, "application/x-ndjson");
    EXPECT_EQ(reply.cacheControl, "no-store");
    EXPECT_EQ(reply.body, "{\"seq\":3}\n" + quote1 + "\n" + quote2 + "\n" + order3 + "\n");
    EXPECT_EQ(client.get(url + "/stream?after=0&limit=1&symbols=MSFT", version).body, "{\"seq\":3}\n" + quote2 + "\n");
    reply = client.get(url + "/stream?limit=2&messages=Quotes,Orders", version,
                       {{"Accept", "text/event-stream"}, {"Last-Event-ID", "1"}});
    EXPECT_EQ(reply.contentType, "text/event-stream");
    EXPECT_EQ(reply.body,
              ": 3\n\nid: 2\nevent: Quotes\ndata: " + quote2 + "\n\nid: 3\nevent: Orders\ndata: " + order3 + "\n\n");
    // A WebSocket: a message per line, closed after limit
    const std::string ws = (version == http::HttpVersion::Http1 ? "ws" : "wss") + url.substr(url.find(':'));
    const SocketReply socket = webSocket(ws + "/stream?after=0&limit=3", version, {}, SIZE_MAX);
    EXPECT_EQ(socket.messages, std::vector<std::string>({"{\"seq\":3}", quote1, quote2, order3}));
    EXPECT_EQ(socket.code, http::WebSocket::Normal);
    EXPECT_EQ(socket.reason, "limit");
  }

  // Live: a stream and a long poll get the next messages
  RawStream lines(port, "/stream?symbols=MSFT");
  RawStream events(port, "/stream", "Accept: text/event-stream\r\nLast-Event-ID: 3\r\n");
  RawStream waiting(port, "/stream/poll?after=3");
  ASSERT_TRUE(lines.waitFor("{\"seq\":3}\n"));
  ASSERT_TRUE(events.waitFor(": 3\n\n"));
  post("/publish/Quotes/AAPL", R"({"price": 4})");
  post("/publish/Quotes/MSFT", R"({"price": 5})");
  EXPECT_TRUE(waiting.waitFor(R"("events":[{"seq":4,"message":"Quotes","symbol":"AAPL")")) << waiting.received();
  EXPECT_TRUE(lines.waitFor(R"({"seq":5,"message":"Quotes","symbol":"MSFT","data":{"time":"1970-01-01T00:00:00Z",)"
                            R"("price":5}})"
                            "\n"))
      << lines.received();
  EXPECT_EQ(lines.received().find("\"seq\":4,"), std::string::npos);
  EXPECT_TRUE(events.waitFor("id: 5\nevent: Quotes\n")) << events.received();
  EXPECT_NE(events.received().find("id: 4\nevent: Quotes\n"), std::string::npos);

  // Wrong requests
  const auto refused = [&](const std::string &path, int status, const std::string &error) {
    SCOPED_TRACE(path);
    reply = get(path);
    EXPECT_EQ(reply.status, status);
    EXPECT_NE(reply.body.find(error), std::string::npos) << reply.body;
  };
  refused("/stream?messages=Trades", 404, "no message Trades here");
  refused("/stream?symbols=IBM", 404, "unknown symbol IBM");
  refused("/stream?after=x", 400, "after is the number of a message");
  refused("/stream?limit=0", 400, "limit is a number of messages");
  refused("/stream/poll?timeout=61", 400, "timeout is seconds");
  refused("/publish", 404, "open a WebSocket here");

  // Publishes from WebSockets on every version, each message answered in order
  for (const auto &[url, version] : versions) {
    SCOPED_TRACE(url + " " + std::to_string(int(version)));
    const std::string ws = (version == http::HttpVersion::Http1 ? "ws" : "wss") + url.substr(url.find(':'));
    const SocketReply socket = webSocket(
        ws + "/publish", version,
        {R"({"id":1,"message":"Quotes","symbol":"AAPL","data":{"price":6}})",
         R"({"id":"b","message":"Quotes","symbol":"MSFT","data":[{"price":7},{"price":8}]})",
         R"({"message":"Trades","data":{}})", "nope", R"({"id":[1],"message":"Quotes","symbol":"IBM","data":{}})",
         R"({"id":2,"message":"Quotes","data":{"price":"x"}})"},
        6);
    ASSERT_EQ(socket.messages.size(), 6u);
    EXPECT_EQ(socket.messages[0], R"({"id":1,"published":1})");
    EXPECT_EQ(socket.messages[1], R"({"id":"b","published":2})");
    EXPECT_EQ(socket.messages[2], R"({"error":"no message Trades here","status":404})");
    EXPECT_EQ(socket.messages[3],
              R"({"error":"a message is a JSON object: {\"message\": ..., \"data\": ...}","status":400})");
    EXPECT_EQ(socket.messages[4], R"({"id":[1],"error":"unknown symbol IBM","status":404})");
    EXPECT_TRUE(socket.messages[5].starts_with(R"({"id":2,"error":")")) << socket.messages[5];
    EXPECT_EQ(socket.code, http::WebSocket::Normal);
  }
  reply = {};
  for (int i = 0; i < 50 && reply.body.find("\"price\":8}") == std::string::npos; ++i) {
    reply = get("/stream/poll?after=5&messages=Quotes&symbols=MSFT&timeout=1");
  }
  EXPECT_NE(reply.body.find("\"price\":8}"), std::string::npos) << reply.body;

  // Open streams and WebSockets don't keep the server from stopping
  RawStream socket(port, "/stream",
                   "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                   "Sec-WebSocket-Version: 13\r\n");
  ASSERT_TRUE(socket.waitFor("101 Switching Protocols")) << socket.received();
  ASSERT_TRUE(socket.waitFor("{\"seq\":")) << socket.received();
  const auto start = std::chrono::steady_clock::now();
  engine.stop();
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
}

TEST(HttpServer, MsgSubscriberErrors) {
  const auto error = [](const std::string &nodes, const std::string &plugins) -> std::string {
    Engine engine(messagesRegistry());
    try {
      engine.configure(parseYaml("symbols: [{type: main, capacity: 4}]\nnodes:\n" + nodes +
                                     "  - type: HttpServer\n    thread: web\n    params: {listeners: [{http: "
                                     "'127.0.0.1:" +
                                     std::to_string(freePort()) + "'}], plugins: [" + plugins + "]}",
                                 "test.yaml"));
      engine.start();
      engine.stop();
    } catch (const std::exception &e) {
      return e.what();
    }
    return "no error";
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos ? "" : text;
  };
  const std::string ring = "  - {type: Disruptor, name: ring, params: {capacity: 8, messages: [Quotes]}}\n";
  EXPECT_EQ(has(error("", "{type: MsgSubscriber}"), "needs disruptor"), "");
  EXPECT_EQ(has(error("", "{type: MsgSubscriber, disruptor: nope}"), "nope"), "");
  EXPECT_EQ(has(error(ring, "{type: MsgPublisher, messages: {Quotes: md.Quote}}, {type: MsgSubscriber, disruptor: "
                            "ring}"),
                "node HttpServer reads disruptor ring on thread web, which publishes into it"),
            "");
  EXPECT_EQ(has(error(ring, "{type: MsgSubscriber, disruptor: ring, poll: 0s}"), "poll"), "");
}

TEST(HttpServer, SymbolsPlugin) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(R"(
tables:
  - { name: stocks, rows: [{ name: AAPL }, { name: MSFT }] }
symbols:
  - { type: main, capacity: 3, table: stocks }
  - { type: test.Stock, capacity: 4, maxDims: [2] }
nodes:
  - type: HttpServer
    params:
      threads: 2
      listeners: [{ http: ')" + address +
                                 R"(' }]
      plugins:
        - { type: Symbols, path: /symbols, symbols: [main, test.Stock], maxList: 2 }
        - { type: Symbols, path: /admin, symbols: test.Stock, operations: [create] }
        - { type: Symbols, path: /names, symbols: main, operations: create }
)",
                             "test.yaml"));
  engine.start();
  const std::string base = "http://" + address;
  const auto post = [&](const std::string &path, const std::string &body) {
    return Client().send("POST", base + path, http::HttpVersion::Http1, {{"Content-Type", "application/json"}}, body);
  };
  const auto get = [&](const std::string &path) { return Client().get(base + path, http::HttpVersion::Http1); };
  const auto expect = [](const Reply &reply, int status, const std::string &body) {
    EXPECT_EQ(reply.status, status) << reply.body;
    EXPECT_EQ(reply.body, body + "\n");
  };

  // info
  Reply reply = get("/symbols");
  EXPECT_EQ(reply.contentType, "application/json");
  expect(reply, 200,
         R"([{"type":"main","version":1,"parents":[],"identity":"main","size":2,"capacity":3,"arrays":{}},)"
         R"({"type":"test.Stock","version":1,"parents":["main"],"identity":"main","size":0,"capacity":4,)"
         R"("arrays":{"listings":2}}])");
  expect(get("/symbols/test.Stock"), 200,
         R"({"type":"test.Stock","version":1,"parents":["main"],"identity":"main","size":0,"capacity":4,)"
         R"("arrays":{"listings":2}})");
  expect(get("/symbols/nope"), 404, R"({"error":"no symbol table nope here"})");

  // list, get, find
  expect(get("/symbols/main/symbols"), 200,
         R"({"size":2,"symbols":[{"id":0,"symbol":{"name":"AAPL"}},{"id":1,"symbol":{"name":"MSFT"}}]})");
  expect(get("/symbols/main/symbols?limit=1"), 200,
         R"({"size":2,"symbols":[{"id":0,"symbol":{"name":"AAPL"}}],"next":1})");
  expect(get("/symbols/main/symbols?from=1&limit=5"), 200,
         R"({"size":2,"symbols":[{"id":1,"symbol":{"name":"MSFT"}}]})");
  expect(get("/symbols/main/symbols?from=7"), 200, R"({"size":2,"symbols":[]})");
  expect(get("/symbols/main/symbols?limit=x"), 400, R"({"error":"from and limit are numbers"})");
  expect(get("/symbols/main/symbols/MSFT"), 200, R"({"id":1,"symbol":{"name":"MSFT"}})");
  expect(get("/symbols/main/ids/0"), 200, R"({"id":0,"symbol":{"name":"AAPL"}})");
  expect(get("/symbols/main/symbols/IBM"), 404, R"({"error":"no symbol IBM in main"})");
  expect(get("/symbols/main/ids/2"), 404, R"({"error":"no symbol 2 in main"})");
  expect(get("/symbols/main/ids/x"), 404, R"({"error":"no symbol x in main"})");
  expect(post("/symbols/main/find", R"({"name": "MSFT"})"), 200, R"({"id":1})");
  expect(post("/symbols/main/find", R"([{"name": "IBM"}, {"name": "AAPL"}])"), 200, R"([{"id":null},{"id":0}])");
  expect(post("/symbols/main/find", R"({"name": "IBM"})"), 404, R"({"error":"no such symbol in main"})");
  EXPECT_EQ(post("/symbols/main/symbols", R"({"name": "IBM"})").status, 404); // create is not on
  EXPECT_EQ(get("/admin/test.Stock").status, 404);                            // info is not on

  // create: with the arrays, once
  expect(post("/admin/test.Stock/symbols",
              R"([{"h": {"name": "AAPL"}, "currency": 840, "listings": [{"venue": 3, "lot": 100}]}, )"
              R"({"h": {"name": "AAPL"}, "currency": 1}])"),
         200, R"([{"id":0,"created":true},{"id":0,"created":false}])");
  expect(get("/symbols/test.Stock/symbols/AAPL"), 200,
         R"({"id":0,"symbol":{"h":{"name":"AAPL"},"currency":840,"listings":[{"venue":3,"lot":100}]}})");
  expect(post("/admin/test.Stock/symbols", R"({"h": {"name": "MSFT"}})"), 200, R"({"id":1,"created":true})");
  expect(post("/symbols/test.Stock/find", R"({"h": {"name": "MSFT"}, "currency": 5})"), 200, R"({"id":1})");

  // Room for one more: all or none
  expect(post("/names/main/symbols", R"([{"name": "IBM"}, {"name": "ORCL"}])"), 507,
         R"({"error":"the symbol table main has room for 1 symbols, not 2"})");
  expect(post("/names/main/symbols", R"([{"name": "MSFT"}, {"name": "IBM"}, {"name": "IBM"}])"), 200,
         R"([{"id":1,"created":false},{"id":2,"created":true},{"id":2,"created":false}])");
  expect(post("/names/main/symbols", R"({"name": "ORCL"})"), 507,
         R"({"error":"the symbol table main has room for 0 symbols, not 1"})");
  expect(get("/symbols/main/symbols?from=1"), 200,
         R"({"size":3,"symbols":[{"id":1,"symbol":{"name":"MSFT"}},{"id":2,"symbol":{"name":"IBM"}}]})");

  // Bodies that are not symbols add none
  expect(post("/names/main/symbols", "7"), 400, R"({"error":"the body is the JSON of a symbol, or an array of them"})");
  expect(post("/names/main/symbols", "[1]"), 400,
         R"({"error":"the body is the JSON of a symbol, or an array of them"})");
  reply = post("/admin/test.Stock/symbols", R"([{"h": {"name": "X"}}, {"h": {"name": "Y"}, "size": 1}])");
  EXPECT_EQ(reply.status, 400);
  EXPECT_NE(reply.body.find("[1] "), std::string::npos) << reply.body;
  EXPECT_NE(reply.body.find("size"), std::string::npos) << reply.body;
  expect(post("/admin/test.Stock/symbols", R"({"h": {"name": "Z"}, "listings": [{}, {}, {}]})"), 400,
         R"({"error":"listings: 3 elements, the capacity is 2"})");
  expect(get("/symbols/test.Stock/symbols"), 200,
         R"({"size":2,"symbols":[{"id":0,"symbol":{"h":{"name":"AAPL"},"currency":840,"listings":[{"venue":3,)"
         R"("lot":100}]}},{"id":1,"symbol":{"h":{"name":"MSFT"},"currency":0,"listings":[]}}]})");
  engine.stop();
}

// create fills the levels whose fields the JSON names, once: a symbol given by its name leaves the levels below to fill
TEST(HttpServer, SymbolsPluginFillsTheLevelsItNames) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(R"(
symbols: [{ type: test.Stock, capacity: 8, maxDims: [2] }]
nodes:
  - type: HttpServer
    params:
      listeners: [{ http: ')" + address +
                                 R"(' }]
      plugins: [{ type: Symbols, path: /admin, symbols: test.Stock, operations: [create, get] }]
)",
                             "test.yaml"));
  engine.start();
  const auto post = [&](const std::string &body) {
    return Client().send("POST", "http://" + address + "/admin/test.Stock/symbols", http::HttpVersion::Http1,
                         {{"Content-Type", "application/json"}}, body);
  };
  const auto currencyOf = [&](const char *name) {
    const Reply reply =
        Client().get("http://" + address + "/admin/test.Stock/symbols/" + name, http::HttpVersion::Http1);
    const size_t at = reply.body.find("\"currency\":");
    return at == std::string::npos ? std::string("none")
                                   : reply.body.substr(at + 11, reply.body.find(',', at) - at - 11);
  };
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  const auto stock = [](const char *name, uint32_t currency) {
    StockSym key{};
    key.h = MainSymbol::of(name);
    key.currency = currency;
    return key;
  };

  // By its name: a node fills the stock's fields later
  EXPECT_EQ(post(R"({"h": {"name": "MSFT"}})").body, "{\"id\":0,\"created\":true}\n");
  EXPECT_FALSE(stocks.filled(0));
  EXPECT_EQ(stocks.store().filled(0), sizeof(MainSymbol));
  EXPECT_EQ(stocks.getIndex(stock("MSFT", 978)), 0u);
  EXPECT_EQ(currencyOf("MSFT"), "978");

  // A symbol that is there gets the levels it names, once
  EXPECT_EQ(post(R"({"h": {"name": "IBM"}})").body, "{\"id\":1,\"created\":true}\n");
  EXPECT_EQ(post(R"({"h": {"name": "IBM"}, "currency": 392})").body, "{\"id\":1,\"created\":false}\n");
  EXPECT_TRUE(stocks.filled(1));
  EXPECT_EQ(currencyOf("IBM"), "392");
  EXPECT_EQ(post(R"({"h": {"name": "IBM"}, "currency": 1})").body, "{\"id\":1,\"created\":false}\n");
  EXPECT_EQ(stocks.getIndex(stock("IBM", 2)), 1u);
  EXPECT_EQ(currencyOf("IBM"), "392") << "the first values stay";

  // Its arrays are fields of the stock's level: naming them fills it
  EXPECT_EQ(post(R"({"h": {"name": "ORCL"}, "listings": [{"venue": 1, "lot": 2}]})").body,
            "{\"id\":2,\"created\":true}\n");
  EXPECT_TRUE(stocks.filled(2));
  EXPECT_EQ(stocks.at(2).listings().size(), 1u);
  engine.stop();
}

// A node fills the stock fields of symbols added by name while the plugin lists them: the plugin copies the fields
// filled, without a data race (TSan on Linux, which sees memcpy), and shows the others 0
TEST(HttpServer, SymbolsReadWhileFilled) {
  const std::string address = "127.0.0.1:" + std::to_string(freePort());
  Engine engine(messagesRegistry());
  engine.configure(parseYaml(R"(
symbols:
  - { type: test.Stock, capacity: 64, maxDims: [2] }
nodes:
  - type: HttpServer
    params:
      listeners: [{ http: ')" + address +
                                 R"(' }]
      plugins:
        - { type: Symbols, path: /symbols, symbols: test.Stock, maxList: 64 }
)",
                             "test.yaml"));
  engine.start();
  constexpr int Count = 64;
  SymbolTable<MainSymbol> names = engine.getSymbolTable<MainSymbol>();
  SymbolTable<StockSym> stocks = engine.getSymbolTable<StockSym>();
  for (int i = 0; i < Count; ++i) {
    names.getIndex(MainSymbol::of("S" + std::to_string(i)));
  }
  const auto list = [&] {
    const Reply reply = Client().get("http://" + address + "/symbols/test.Stock/symbols", http::HttpVersion::Http1);
    EXPECT_EQ(reply.status, 200) << reply.body;
    return reply.body;
  };
  const auto count = [](const std::string &body, std::string_view text) {
    int n = 0;
    for (size_t at = body.find(text); at != std::string::npos; at = body.find(text, at + 1)) {
      ++n;
    }
    return n;
  };
  // Relaxed: nothing orders the requests with the fills, as with a node that doesn't wait for the server, but the
  // filled size that the plugin loads. A read of the slot beyond it is then a race that TSan sees.
  std::atomic<bool> go{false}, filled{false}, done{false};
  std::thread node([&] {
    while (!go.load(std::memory_order_relaxed)) {
      std::this_thread::yield();
    }
    for (int i = 0; i < Count; ++i) {
      StockSym stock{};
      stock.h = MainSymbol::of("S" + std::to_string(i));
      stock.currency = 840;
      stocks.getIndex(stock);
    }
    filled.store(true, std::memory_order_relaxed);
    while (!done.load(std::memory_order_relaxed)) {
      std::this_thread::yield();
    }
  });
  EXPECT_EQ(count(list(), R"("currency":0)"), Count) << "not filled: 0";
  go.store(true, std::memory_order_relaxed);
  while (!filled.load(std::memory_order_relaxed)) {
    std::this_thread::yield();
  }
  const std::string body = list();
  done.store(true, std::memory_order_relaxed);
  node.join();
  EXPECT_EQ(count(body, R"("currency":840)"), Count) << body;
  EXPECT_EQ(count(body, R"("listings":[])"), Count) << "the arrays too";
  engine.stop();
}

TEST(HttpServer, SymbolsPluginErrors) {
  const auto error = [](const std::string &plugin) -> std::string {
    Engine engine(messagesRegistry());
    try {
      engine.configure(parseYaml("symbols: [{type: main, capacity: 4}, {type: test.Bare, capacity: 4}]\nnodes:\n"
                                 "  - type: HttpServer\n    params: {listeners: [{http: ':80'}], plugins: [" +
                                     plugin + "]}",
                                 "test.yaml"));
    } catch (const std::exception &e) {
      return e.what();
    }
    return "no error";
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos ? "" : text;
  };
  EXPECT_EQ(has(error("{type: Symbols}"), "needs symbols"), "");
  EXPECT_EQ(has(error("{type: Symbols, symbols: nope}"), "unknown symbol type nope"), "");
  EXPECT_EQ(has(error("{type: Symbols, symbols: test.Stock}"), "no symbol table test.Stock"), "");
  EXPECT_EQ(has(error("{type: Symbols, symbols: test.Bare}"), "has no NN_FIELDS"), "");
  EXPECT_EQ(has(error("{type: Symbols, symbols: [main, main]}"), "there twice"), "");
  EXPECT_EQ(has(error("{type: Symbols, symbols: main, operations: [get, delete]}"), "unknown operation delete"), "");
  EXPECT_EQ(has(error("{type: Symbols, symbols: main, maxList: 0}"), "at least 1"), "");
  EXPECT_EQ(error("{type: Symbols, symbols: main, operations: [info, create], maxList: 10}"), "no error");
}

#if NNATIVE_GSSAPI

namespace {

extern "C" char **environ;

/// A realm of Kerberos for a test: a KDC of MIT on a free port, its database in a folder of its own, a keytab for the
/// service HTTP/localhost and one for each user. The library finds it through the environment.
class KdcRealm {
public:
  static constexpr const char *Name = "NN.TEST";

  explicit KdcRealm(const std::vector<std::string> &users) {
    const std::string sbin = NNATIVE_KRB5_SBIN;
    if (!std::filesystem::exists(sbin + "/krb5kdc") || !std::filesystem::exists(sbin + "/kadmin.local")) {
      skipped = "no KDC of MIT Kerberos in " + sbin;
      return;
    }
    dir = std::filesystem::temp_directory_path() /
          ("nn-kdc-" + std::to_string(::getpid()) + "-" + std::to_string(freePort()));
    std::filesystem::create_directories(dir);
    _port = freePort();
    const std::string port = std::to_string(_port);
    std::ofstream(dir / "krb5.conf") << "[libdefaults]\n default_realm = " << Name
                                     << "\n dns_lookup_kdc = false\n dns_lookup_realm = false\n"
                                        " dns_canonicalize_hostname = false\n qualify_shortname = \"\"\n rdns = false\n"
                                        " udp_preference_limit = 1\n[realms]\n "
                                     << Name << " = {\n  kdc = 127.0.0.1:" << port
                                     << "\n }\n[domain_realm]\n localhost = " << Name << "\n";
    std::ofstream(dir / "kdc.conf") << "[realms]\n " << Name
                                    << " = {\n  database_name = " << (dir / "principal").string()
                                    << "\n  key_stash_file = " << (dir / "stash").string()
                                    << "\n  kdc_listen = 127.0.0.1:" << port
                                    << "\n  kdc_tcp_listen = 127.0.0.1:" << port
                                    << "\n }\n[logging]\n kdc = FILE:" << (dir / "kdc.log").string() << "\n";
    setenv("KRB5_CONFIG", (dir / "krb5.conf").c_str(), 1);
    setenv("KRB5_KDC_PROFILE", (dir / "kdc.conf").c_str(), 1);
    setenv("KRB5RCACHEDIR", dir.c_str(), 1);
    setenv("KRB5CCNAME", ("FILE:" + (dir / "default.cc").string()).c_str(), 1);

    run({sbin + "/kdb5_util", "-r", Name, "create", "-s", "-P", "master-of-the-test"});
    run({sbin + "/kadmin.local", "-r", Name, "-q", "addprinc -randkey HTTP/localhost"});
    run({sbin + "/kadmin.local", "-r", Name, "-q", "ktadd -k " + keytab("HTTP") + " HTTP/localhost"});
    for (const std::string &user : users) {
      run({sbin + "/kadmin.local", "-r", Name, "-q", "addprinc -randkey " + user});
      run({sbin + "/kadmin.local", "-r", Name, "-q", "ktadd -k " + keytab(user) + " " + user});
    }
    const std::string kdc = sbin + "/krb5kdc";
    std::vector<char *> argv = {const_cast<char *>(kdc.c_str()), const_cast<char *>("-n"), nullptr};
    if (posix_spawn(&_kdc, kdc.c_str(), nullptr, nullptr, argv.data(), environ) != 0) {
      throw std::runtime_error("can't start " + kdc);
    }
    // Ready when it accepts connections
    for (int i = 0; i < 100 && !accepts(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  ~KdcRealm() {
    if (_kdc > 0) {
      ::kill(_kdc, SIGTERM);
      ::waitpid(_kdc, nullptr, 0);
    }
    for (const char *name : {"KRB5_CONFIG", "KRB5_KDC_PROFILE", "KRB5RCACHEDIR", "KRB5CCNAME"}) {
      unsetenv(name);
    }
    if (!dir.empty()) {
      std::error_code ignored;
      std::filesystem::remove_all(dir, ignored);
    }
  }

  std::string keytab(const std::string &principal) const { return (dir / (principal + ".keytab")).string(); }

  std::string skipped; // why there is no realm
  std::filesystem::path dir;

private:
  void run(const std::vector<std::string> &args) const {
    std::vector<char *> argv;
    for (const std::string &arg : args) {
      argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    const std::string log = (dir / "setup.log").string();
    posix_spawn_file_actions_addopen(&actions, 1, log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&actions, 1, 2);
    pid_t pid = 0;
    int status = -1;
    if (posix_spawn(&pid, argv[0], &actions, nullptr, argv.data(), environ) == 0) {
      ::waitpid(pid, &status, 0);
    }
    posix_spawn_file_actions_destroy(&actions);
    if (status != 0) {
      std::ifstream file(log);
      throw std::runtime_error(args[0] + " failed: " + std::string(std::istreambuf_iterator<char>(file), {}));
    }
  }

  bool accepts() const {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(uint16_t(_port));
    const bool connected = ::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    ::close(fd);
    return connected;
  }

  int _port = 0;
  pid_t _kdc = 0;
};

/// The client's side of SPNEGO, as a browser: the token of a user for HTTP@localhost, then the server's answer
class Initiator {
public:
  Initiator(const KdcRealm &realm, const std::string &user) {
    OM_uint32 minor = 0;
    const std::string principal = user + "@" + KdcRealm::Name;
    gss_buffer_desc text{principal.size(), const_cast<char *>(principal.data())};
    gss_name_t name = GSS_C_NO_NAME;
    gss_import_name(&minor, &text, GSS_KRB5_NT_PRINCIPAL_NAME, &name);
    const std::string keytab = realm.keytab(user);
    const std::string ccache = "FILE:" + (realm.dir / (user + ".cc")).string();
    gss_key_value_element_desc elements[] = {{"client_keytab", keytab.c_str()}, {"ccache", ccache.c_str()}};
    gss_key_value_set_desc store{2, elements};
    OM_uint32 major = gss_acquire_cred_from(&minor, name, GSS_C_INDEFINITE, GSS_C_NO_OID_SET, GSS_C_INITIATE, &store,
                                            &_cred, nullptr, nullptr);
    gss_release_name(&minor, &name);
    EXPECT_FALSE(GSS_ERROR(major)) << "credential of " << user;
    const std::string service = "HTTP@localhost";
    text = {service.size(), const_cast<char *>(service.data())};
    gss_import_name(&minor, &text, GSS_C_NT_HOSTBASED_SERVICE, &_target);
    major = step(GSS_C_NO_BUFFER);
    EXPECT_EQ(major, OM_uint32(GSS_S_CONTINUE_NEEDED)) << "the first token of " << user;
  }
  ~Initiator() {
    OM_uint32 minor = 0;
    gss_delete_sec_context(&minor, &_context, GSS_C_NO_BUFFER);
    gss_release_name(&minor, &_target);
    gss_release_cred(&minor, &_cred);
  }

  /// Authorization: Negotiate TOKEN
  std::vector<std::pair<std::string, std::string>> header() const {
    return {{"Authorization", "Negotiate " + crypto::base64Encode(_token)}};
  }
  /// The server's WWW-Authenticate: Negotiate TOKEN proves that it has the key of the service
  bool serverIsAuthentic(const std::string &wwwAuthenticate) {
    std::string token;
    if (!wwwAuthenticate.starts_with("Negotiate ") || !crypto::base64Decode(wwwAuthenticate.substr(10), token)) {
      return false;
    }
    gss_buffer_desc input{token.size(), token.data()};
    return step(&input) == GSS_S_COMPLETE;
  }

private:
  OM_uint32 step(gss_buffer_t input) {
    OM_uint32 minor = 0;
    gss_OID_desc spnego{6, const_cast<char *>("\x2b\x06\x01\x05\x05\x02")};
    gss_buffer_desc output = GSS_C_EMPTY_BUFFER;
    const OM_uint32 major = gss_init_sec_context(&minor, _cred, &_context, _target, &spnego, GSS_C_MUTUAL_FLAG, 0,
                                                 GSS_C_NO_CHANNEL_BINDINGS, input, nullptr, &output, nullptr, nullptr);
    if (output.length > 0) {
      _token.assign(static_cast<const char *>(output.value), output.length);
    }
    gss_release_buffer(&minor, &output);
    return major;
  }

  gss_cred_id_t _cred = GSS_C_NO_CREDENTIAL;
  gss_name_t _target = GSS_C_NO_NAME;
  gss_ctx_id_t _context = GSS_C_NO_CONTEXT;
  std::string _token;
};

} // namespace

TEST(HttpServer, KerberosAuth) {
  KdcRealm realm({"alice", "bob"});
  if (!realm.skipped.empty()) {
    GTEST_SKIP() << realm.skipped;
  }
  const int plainPort = freePort();
  const std::string plain = "127.0.0.1:" + std::to_string(plainPort);
  const std::string secure = "127.0.0.1:" + std::to_string(freePort());
  Engine engine;
  std::string config = R"(
tables:
  - { name: staff, rows: [{ name: alice, roles: admin }, { name: carol, roles: admin }] }
nodes:
  - type: HttpServer
    params:
      listeners:
        - http: )" + plain +
                       R"(
        - https: )" + secure +
                       R"(
          cert: )" + testCert("cert.pem") +
                       R"(
          key: )" + testCert("key.pem") +
                       R"(
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: )" +
            testCert("cert.pem") + R"(
          key: )" +
            testCert("key.pem") + R"(
)";
#endif
  config += R"(
      plugins:
        - { type: KerberosAuth, keytab: ')" +
            realm.keytab("HTTP") +
            R"(', realm: NN.TEST, users: staff }
        - { type: Hello, path: /open }
        - { type: Hello, path: /admin, roles: [admin] }
)";
  engine.configure(parseYaml(config, "test.yaml"));
  engine.start();

  std::vector<std::pair<std::string, http::HttpVersion>> versions = {{"http://" + plain, http::HttpVersion::Http1},
                                                                     {"https://" + secure, http::HttpVersion::Auto}};
#if NNATIVE_HTTP3
  versions.push_back({"https://" + secure, http::HttpVersion::Http3});
#endif
  Client client;
  for (const auto &[base, version] : versions) {
    SCOPED_TRACE(base + " version " + std::to_string(int(version)));
    Reply reply = client.get(base + "/admin/hello/x", version);
    EXPECT_EQ(reply.status, 401);
    EXPECT_EQ(reply.wwwAuthenticate, "Negotiate");

    // A ticket of alice for HTTP/localhost, and the server proves that it has the key
    Initiator alice(realm, "alice");
    reply = client.get(base + "/admin/hello/x", version, alice.header());
    EXPECT_EQ(reply.status, 200);
    EXPECT_NE(reply.body.find("for alice by Negotiate"), std::string::npos) << reply.body;
    EXPECT_TRUE(alice.serverIsAuthentic(reply.wwwAuthenticate)) << reply.wwwAuthenticate;
    // The same token again is a replay
    EXPECT_EQ(client.get(base + "/admin/hello/x", version, alice.header()).status, 401);

    // Kerberos knows bob, the table of users doesn't
    Initiator bob(realm, "bob");
    reply = client.get(base + "/admin/hello/x", version, bob.header());
    EXPECT_EQ(reply.status, 401);
    reply = client.get(base + "/open/hello/x", version, Initiator(realm, "bob").header());
    EXPECT_EQ(reply.status, 200);
    EXPECT_EQ(reply.body.find(" for "), std::string::npos) << reply.body;

    EXPECT_EQ(client.get(base + "/admin/hello/x", version, {{"Authorization", "Negotiate !!"}}).status, 401);
    EXPECT_EQ(client.get(base + "/admin/hello/x", version, {{"Authorization", "Negotiate YWJjZA=="}}).status, 401);
  }

  // HTTP/1.1: the connection keeps its user, as browsers expect of Negotiate
  Initiator alice(realm, "alice");
  RawStream connection(plainPort, "/admin/hello/a", alice.header()[0].first + ": " + alice.header()[0].second + "\r\n");
  EXPECT_TRUE(connection.waitFor("for alice by Negotiate")) << connection.received();
  connection.request("/admin/hello/b");
  EXPECT_TRUE(connection.waitFor("hello b on thread 0 for alice by Negotiate")) << connection.received();
  connection.request("/admin/hello/c", "Authorization: Negotiate YWJjZA==\r\n"); // a wrong ticket forgets the user
  EXPECT_TRUE(connection.waitFor("401")) << connection.received();
  RawStream other(plainPort, "/admin/hello/d");
  EXPECT_TRUE(other.waitFor("401")) << other.received();
  engine.stop();
}

TEST(HttpServer, KerberosAuthConfigErrors) {
  KdcRealm realm({});
  if (!realm.skipped.empty()) {
    GTEST_SKIP() << realm.skipped;
  }
  const auto error = [](const std::string &plugin) -> std::string {
    Engine engine;
    try {
      engine.configure(parseYaml("tables: [{name: staff, rows: [{name: alice}]}]\nnodes:\n  - type: HttpServer\n"
                                 "    params: {listeners: [{http: ':80'}], plugins: [" +
                                     plugin + "]}",
                                 "test.yaml"));
    } catch (const std::exception &e) {
      return e.what();
    }
    return "no error";
  };
  const auto has = [](const std::string &text, const std::string &part) {
    return text.find(part) != std::string::npos ? "" : text;
  };
  const std::string keytab = realm.keytab("HTTP");
  EXPECT_EQ(has(error("{type: KerberosAuth, keytab: /nothing/here.keytab}"), "no key of the service"), "");
  EXPECT_EQ(has(error("{type: KerberosAuth, keytab: '" + keytab + "', principal: 'HTTP/other@NN.TEST'}"),
                "no key of the service"),
            "");
  EXPECT_EQ(has(error("{type: KerberosAuth, keytab: '" + keytab + "', users: nope}"), "nope"), "");
  EXPECT_EQ(has(error("{type: KerberosAuth, keytab: '" + keytab + "', keep: true}"), "keep"), "");
  EXPECT_EQ(error("{type: KerberosAuth, keytab: '" + keytab +
                  "', principal: 'HTTP/localhost@NN.TEST', realm: NN.TEST, users: staff, keepConnection: false}"),
            "no error");
}

#else

TEST(HttpServer, KerberosAuthNeedsGssapi) {
  Engine engine;
  try {
    engine.configure(parseYaml("nodes:\n  - type: HttpServer\n    params: {listeners: [{http: ':80'}], plugins: "
                               "[{type: KerberosAuth}]}",
                               "test.yaml"));
    ADD_FAILURE() << "no error";
  } catch (const std::exception &e) {
    EXPECT_NE(std::string(e.what()).find("-DNNATIVE_GSSAPI=ON"), std::string::npos) << e.what();
  }
}

#endif
