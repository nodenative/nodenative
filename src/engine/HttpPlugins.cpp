// The HTTP plugins of nodenative, registered by the Registry's constructor: a static library would drop the files
// of registrations that nothing references.

#include "native/engine/HttpServerNode.hpp"

namespace native::engine {

std::unique_ptr<HttpPlugin> createStaticFile(HttpServerNode &node, const ConfigValue &entry); // HttpStaticFile.cpp
std::unique_ptr<HttpPlugin> createBasicAuth(HttpServerNode &node, const ConfigValue &entry);  // HttpAuth.cpp
std::unique_ptr<HttpPlugin> createTokenAuth(HttpServerNode &node, const ConfigValue &entry);  // HttpAuth.cpp
std::unique_ptr<HttpPlugin> createSslAuth(HttpServerNode &node, const ConfigValue &entry);    // HttpAuth.cpp
std::unique_ptr<HttpPlugin> createOAuth(HttpServerNode &node, const ConfigValue &entry);      // HttpOAuth.cpp
std::unique_ptr<HttpPlugin> createKerberosAuth(HttpServerNode &node, const ConfigValue &entry); // HttpKerberos.cpp
std::unique_ptr<HttpPlugin> createMsgPublisher(HttpServerNode &node, const ConfigValue &entry); // HttpMessages.cpp
std::unique_ptr<HttpPlugin> createLvc(HttpServerNode &node, const ConfigValue &entry);          // HttpMessages.cpp
std::unique_ptr<HttpPlugin> createTable(HttpServerNode &node, const ConfigValue &entry);        // HttpTable.cpp
std::unique_ptr<HttpPlugin> createMsgSubscriber(HttpServerNode &node, const ConfigValue &entry); // HttpStream.cpp
std::unique_ptr<HttpPlugin> createSymbols(HttpServerNode &node, const ConfigValue &entry);       // HttpSymbols.cpp

void addBuiltinHttpPlugins(Registry &registry) {
  registry.addHttpPlugin("StaticFile", &createStaticFile, {"root", "index", "spa", "cache", "maxSize"});
  registry.addHttpPlugin("BasicAuth", &createBasicAuth, {"users", "realm"});
  registry.addHttpPlugin("TokenAuth", &createTokenAuth, {"tokens", "users", "header"});
  registry.addHttpPlugin("SslAuth", &createSslAuth, {"users", "name"});
  registry.addHttpPlugin("OAuth", &createOAuth,
                         {"issuer", "audience", "jwks", "jwksCa", "refresh", "leeway", "name", "rolesClaim", "users"});
  registry.addHttpPlugin("KerberosAuth", &createKerberosAuth,
                         {"keytab", "principal", "realm", "users", "keepConnection"});
  registry.addHttpPlugin("MsgPublisher", &createMsgPublisher, {"messages", "symbols"});
  registry.addHttpPlugin("Lvc", &createLvc, {"messages", "symbols"});
  registry.addHttpPlugin("Table", &createTable, {"queries"});
  registry.addHttpPlugin("MsgSubscriber", &createMsgSubscriber,
                         {"disruptor", "messages", "symbols", "poll", "history", "heartbeat", "maxClientBuffer"});
  registry.addHttpPlugin("Symbols", &createSymbols, {"symbols", "operations", "maxList"});
}

} // namespace native::engine
