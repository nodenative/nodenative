#include "PgPath.hpp"

#include "native/engine/Record.hpp"

namespace native::engine::pg {

std::string columnType(const FieldPath &path) {
  return std::string(columnType(path.field())) + (path.many() ? "[]" : "");
}

void appendPath(
    std::string &out, const FieldPath &path, Cast cast, const void *record, uint64_t size, std::string &array) {
  if (!path.many()) {
    path.walk(
        record, size,
        [&](const std::byte *p) {
          if (p == nullptr) {
            out += "\\N";
          } else {
            appendCopyCast(out, path.field(), p, cast, path.names());
          }
        },
        [](uint32_t) {});
    return;
  }
  bool started = false; // a NULL before the array makes the value NULL
  array.clear();
  path.walk(
      record, size,
      [&](const std::byte *p) {
        if (!started) {
          return;
        }
        if (array.size() > 1) {
          array += ',';
        }
        if (p == nullptr) {
          array += nullElement(cast);
        } else {
          appendElement(array, path.field(), p, cast, path.names());
        }
      },
      [&](uint32_t) {
        started = true;
        array = cast == Cast::Json ? "[" : "{";
      });
  if (!started) {
    out += "\\N";
    return;
  }
  array += cast == Cast::Json ? ']' : '}';
  appendCopyText(out, array);
}

} // namespace native::engine::pg
