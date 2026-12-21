// The HTTP plugin StaticFile: the files of a folder, e.g. a single page application (SPA)

#include "native/engine/HttpServerNode.hpp"
#include "native/http.hpp"
#include "native/http/ServerPlugin.hpp"
#include "native/log.hpp"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace native::engine {

namespace {

std::string_view contentType(std::string_view path) {
  static const std::pair<std::string_view, std::string_view> types[] = {
      {".html", "text/html; charset=utf-8"},
      {".htm", "text/html; charset=utf-8"},
      {".js", "text/javascript; charset=utf-8"},
      {".mjs", "text/javascript; charset=utf-8"},
      {".css", "text/css; charset=utf-8"},
      {".json", "application/json"},
      {".map", "application/json"},
      {".webmanifest", "application/manifest+json"},
      {".txt", "text/plain; charset=utf-8"},
      {".csv", "text/csv; charset=utf-8"},
      {".xml", "application/xml"},
      {".svg", "image/svg+xml"},
      {".png", "image/png"},
      {".jpg", "image/jpeg"},
      {".jpeg", "image/jpeg"},
      {".gif", "image/gif"},
      {".webp", "image/webp"},
      {".avif", "image/avif"},
      {".ico", "image/x-icon"},
      {".woff", "font/woff"},
      {".woff2", "font/woff2"},
      {".ttf", "font/ttf"},
      {".otf", "font/otf"},
      {".wasm", "application/wasm"},
      {".pdf", "application/pdf"},
      {".mp4", "video/mp4"},
      {".webm", "video/webm"},
      {".mp3", "audio/mpeg"},
  };
  const size_t slash = path.rfind('/');
  const size_t dot = path.rfind('.');
  if (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash)) {
    const std::string_view extension = path.substr(dot);
    for (const auto &[known, type] : types) {
      if (extension.size() == known.size() && std::equal(extension.begin(), extension.end(), known.begin(),
                                                         [](char a, char b) { return std::tolower(a) == b; })) {
        return type;
      }
    }
  }
  return "application/octet-stream";
}

/// A strong validator of the content: FNV-1a, 64 bits
std::string etagOf(std::string_view content, std::string_view suffix) {
  uint64_t hash = 14695981039346656037ull;
  for (const char c : content) {
    hash = (hash ^ uint8_t(c)) * 1099511628211ull;
  }
  char text[17];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
  return "\"" + std::string(text) + std::string(suffix) + "\"";
}

/// The client accepts the content coding: in Accept-Encoding, without q=0
bool accepts(std::string_view acceptEncoding, std::string_view coding) {
  while (!acceptEncoding.empty()) {
    const size_t comma = acceptEncoding.find(',');
    std::string_view item = acceptEncoding.substr(0, comma);
    acceptEncoding = comma == std::string_view::npos ? std::string_view() : acceptEncoding.substr(comma + 1);
    const size_t semicolon = item.find(';');
    std::string_view name = item.substr(0, semicolon);
    while (!name.empty() && name.front() == ' ') {
      name.remove_prefix(1);
    }
    while (!name.empty() && name.back() == ' ') {
      name.remove_suffix(1);
    }
    if (name != coding && name != "*") {
      continue;
    }
    std::string_view rest = semicolon == std::string_view::npos ? std::string_view() : item.substr(semicolon + 1);
    const size_t q = rest.find("q=");
    if (q != std::string_view::npos) {
      rest = rest.substr(q + 2);
      // q=0, q=0.0, q=0.000: refused
      if (!rest.empty() && rest.front() == '0' && rest.find_first_of("123456789") == std::string_view::npos) {
        continue;
      }
    }
    return true;
  }
  return false;
}

struct StringHash {
  using is_transparent = void;
  size_t operator()(std::string_view text) const { return std::hash<std::string_view>()(text); }
};

/// Params: root (the folder), index (index.html), spa (false: a request that accepts text/html, as a browser's
/// navigation does, for a path of no file and without '.' in its last segment, gets the index of the root), cache (the
/// max-age of the files but the index: no-cache without it), maxSize (of all the files, 256 MiB). The files are read
/// once, when the node is created: a request doesn't wait for the disk. file.br and file.gz next to a file are sent
/// instead of it to the clients that accept them.
class StaticFile : public HttpPlugin {
public:
  StaticFile(HttpServerNode &node, const ConfigValue &entry) : _log(node.logger()) {
    if (!entry.has("root")) {
      throw ConfigError(entry.location(), "a StaticFile needs root: the folder of the files");
    }
    const std::string root = configPath(entry["root"]);
    if (entry.has("index")) {
      _index = entry["index"].asString();
    }
    _spa = entry.has("spa") && entry["spa"].asBool();
    if (entry.has("cache")) {
      const int64_t seconds = std::chrono::duration_cast<std::chrono::seconds>(entry["cache"].asDuration()).count();
      _cacheControl = "public, max-age=" + std::to_string(std::max<int64_t>(seconds, 0));
    }
    const uint64_t maxSize = entry.has("maxSize") ? entry["maxSize"].asUnsigned() : uint64_t(256) << 20;

    std::error_code error;
    if (!std::filesystem::is_directory(root, error)) {
      throw ConfigError(entry["root"].location(), "no folder " + root);
    }
    uint64_t total = 0;
    for (std::filesystem::recursive_directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
      if (!it->is_regular_file(error)) {
        continue;
      }
      std::ifstream file(it->path(), std::ios::binary);
      std::ostringstream content;
      content << file.rdbuf();
      if (!file) {
        throw ConfigError(entry["root"].location(), "cannot read " + it->path().string());
      }
      total += content.view().size();
      if (total > maxSize) {
        throw ConfigError(entry["root"].location(),
                          "the files of " + root + " are larger than maxSize, " + std::to_string(maxSize) + " bytes");
      }
      const std::string path = "/" + std::filesystem::relative(it->path(), root).generic_string();
      File loaded;
      loaded.content = content.str();
      _files.emplace(path, std::move(loaded));
    }
    if (error) {
      throw ConfigError(entry["root"].location(), "cannot read " + root + ": " + error.message());
    }

    for (auto &[path, file] : _files) {
      file.type = contentType(path);
      file.etag = etagOf(file.content, "");
      file.cacheControl = isIndex(path) ? "no-cache" : _cacheControl;
      for (const auto &[suffix, coding] : {std::pair{".br", "br"}, std::pair{".gz", "gzip"}}) {
        const auto compressed = _files.find(path + suffix);
        if (compressed != _files.end()) {
          file.encodings.push_back({coding, &compressed->second.content, etagOf(compressed->second.content, suffix)});
        }
      }
    }
    if (_spa && !_files.contains("/" + _index)) {
      throw ConfigError(entry.location(), "spa: true needs " + _index + " in " + root);
    }
    NN_LOG_INFO(_log, "StaticFile {}: {} files, {} bytes", root, _files.size(), total);
  }

  void setup(http::ServerPlugin &router, size_t) override {
    router.use("/", std::make_shared<Router>(router.getLoop(), *this));
  }

private:
  struct Encoding {
    std::string_view coding;
    const std::string *content;
    std::string etag;
  };
  struct File {
    std::string content;
    std::string etag;
    std::string_view type;
    std::string cacheControl;
    std::vector<Encoding> encodings;
  };

  bool isIndex(std::string_view path) const {
    return path.size() > _index.size() && path.ends_with(_index) && path[path.size() - _index.size() - 1] == '/';
  }

  const File *find(std::string_view path) const {
    const auto found = _files.find(path);
    return found == _files.end() ? nullptr : &found->second;
  }

  /// The file of a request path, nullptr if none. page: the request is for a page (it accepts text/html)
  const File *resolve(std::string_view path, const bool page) const {
    if (path.find('%') != std::string_view::npos) {
      return resolveDecoded(http::decodeUrl(std::string(path), false), page);
    }
    return resolveDecoded(path, page);
  }

  const File *resolveDecoded(std::string_view path, const bool page) const {
    if (path.empty() || path.back() == '/') {
      // A folder: its index
      return find(std::string(path) + _index);
    }
    if (const File *file = find(path)) {
      return file;
    }
    if (const File *index = find(std::string(path) + "/" + _index)) {
      return index;
    }
    const std::string_view last = path.substr(path.rfind('/') + 1);
    if (_spa && page && last.find('.') == std::string_view::npos) {
      // A route of the application
      return find("/" + _index);
    }
    return nullptr;
  }

  /// Serves the paths under its mount
  class Router : public http::ServerPlugin {
  public:
    Router(std::shared_ptr<Loop> loop, const StaticFile &files) : ServerPlugin(std::move(loop)), _files(files) {}

    Future<void> execute(std::string_view path, std::shared_ptr<http::ServerConnection> connection) override {
      http::ServerRequest &request = connection->getRequest();
      const unsigned method = request.getMethod();
      if (method != HTTP_GET && method != HTTP_HEAD) {
        return resolved();
      }
      const File *file = _files.resolve(path, request.getHeader("Accept").find("text/html") != std::string::npos);
      if (file == nullptr) {
        return resolved();
      }
      const std::string *content = &file->content;
      const std::string *etag = &file->etag;
      http::ServerResponse &response = connection->getResponse();
      if (!file->encodings.empty()) {
        response.setHeader("Vary", "Accept-Encoding");
        const std::string &acceptEncoding = request.getHeader("Accept-Encoding");
        for (const Encoding &encoding : file->encodings) {
          if (accepts(acceptEncoding, encoding.coding)) {
            response.setHeader("Content-Encoding", std::string(encoding.coding));
            content = encoding.content;
            etag = &encoding.etag;
            break;
          }
        }
      }
      response.setHeader("ETag", *etag);
      response.setHeader("Cache-Control", file->cacheControl.empty() ? "no-cache" : file->cacheControl);
      const std::string &ifNoneMatch = request.getHeader("If-None-Match");
      if (!ifNoneMatch.empty() && ifNoneMatch.find(*etag) != std::string::npos) {
        response.setStatus(304);
        response.end();
        return resolved();
      }
      response.setHeader("Content-Type", std::string(file->type));
      response.end(*content);
      return resolved();
    }

  private:
    const StaticFile &_files;
  };

  log::Logger *_log;
  std::string _index = "index.html";
  bool _spa = false;
  std::string _cacheControl;
  std::unordered_map<std::string, File, StringHash, std::equal_to<>> _files;
};

} // namespace

std::unique_ptr<HttpPlugin> createStaticFile(HttpServerNode &node, const ConfigValue &entry) {
  return std::make_unique<StaticFile>(node, entry);
}

} // namespace native::engine
