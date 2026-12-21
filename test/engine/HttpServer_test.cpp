#include <native/crypto/PBKDF2.hpp>
#include <native/crypto/utils.hpp>
#include <native/engine/ConfigFile.hpp>
#include <native/engine/Engine.hpp>
#include <native/engine/HttpServerNode.hpp>
#include <native/native.hpp>

#include <gtest/gtest.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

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

} // namespace

NN_REGISTER_HTTP_PLUGIN(Hello, "greeting")

namespace {

const std::string Cert("test/fixtures/cert.pem");

class TempDir {
public:
  TempDir() {
    std::string pattern = testing::TempDir();
    if (!pattern.ends_with('/')) {
      pattern += '/';
    }
    pattern += "nnhttp-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back(0);
    if (::mkdtemp(buffer.data()) == nullptr) {
      throw std::runtime_error("mkdtemp failed");
    }
    _path = buffer.data();
  }
  ~TempDir() { std::system(("rm -rf '" + _path + "'").c_str()); }
  const std::string &path() const { return _path; }
  void write(const std::string &name, const std::string &text) const {
    std::filesystem::create_directories(std::filesystem::path(_path + "/" + name).parent_path());
    std::ofstream(_path + "/" + name, std::ios::binary) << text;
  }

private:
  std::string _path;
};

/// A port that is free now, for TCP and UDP
int freePort() {
  for (int attempt = 0; attempt < 100; ++attempt) {
    const int tcp = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    ::bind(tcp, reinterpret_cast<sockaddr *>(&address), sizeof(address));
    ::getsockname(tcp, reinterpret_cast<sockaddr *>(&address), &length);
    const int udp = ::socket(AF_INET, SOCK_DGRAM, 0);
    const bool udpFree = ::bind(udp, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0;
    ::close(udp);
    ::close(tcp);
    if (udpFree) {
      return ntohs(address.sin_port);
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
  bool expectFailure = false; // of the connection
  Reply get(const std::string &url,
            http::HttpVersion version,
            std::vector<std::pair<std::string, std::string>> headers = {}) {
    std::shared_ptr<Loop> loop = Loop::Create();
    Reply reply;
    std::shared_ptr<http::ClientRequest> request = http::ClientRequest::Create(loop, "GET", url);
    request->setHttpVersion(version);
    request->setCaFile(Cert);
    request->setTimeout(10);
    if (!certFile.empty()) {
      request->setCertificate(certFile, keyFile);
    }
    for (const auto &[name, value] : headers) {
      request->setHeader(name, value);
    }
    request->end()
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
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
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
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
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
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
          clientCa: test/fixtures/client-ca.pem
        - https: )" + required +
                       R"(
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
          clientCa: test/fixtures/client-ca.pem
          clientCert: require
)";
#if NNATIVE_HTTP3
  config += R"(
        - h3: )" +
            secure + R"(
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
          clientCa: test/fixtures/client-ca.pem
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
          cert: test/fixtures/cert.pem
          key: test/fixtures/key.pem
          clientCa: test/fixtures/client-ca.pem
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
    ann.certFile = "test/fixtures/client-cert.pem";
    ann.keyFile = "test/fixtures/client-key.pem";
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
    untrusted.certFile = "test/fixtures/untrusted-cert.pem";
    untrusted.keyFile = "test/fixtures/untrusted-key.pem";
    untrusted.expectFailure = true;
    EXPECT_EQ(untrusted.get("https://" + secure + "/admin/hello/x", version).status, 0);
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
