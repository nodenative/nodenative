// The HTTP plugins of nodenative, registered by the Registry's constructor: a static library would drop the files
// of registrations that nothing references.

#include "native/engine/HttpServerNode.hpp"

namespace native::engine {

std::unique_ptr<HttpPlugin> createStaticFile(HttpServerNode &node, const ConfigValue &entry); // HttpStaticFile.cpp

void addBuiltinHttpPlugins(Registry &registry) {
  registry.addHttpPlugin("StaticFile", &createStaticFile, {"root", "index", "spa", "cache", "maxSize"});
}

} // namespace native::engine
