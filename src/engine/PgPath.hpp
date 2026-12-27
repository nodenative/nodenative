#pragma once

// A column of PgPublisher that a path names in a message (FieldPath): its type, and its value in the text of COPY.
// Internal: not installed with the headers.

#include "FieldPath.hpp"
#include "PgWire.hpp"

#include <cstdint>
#include <string>

namespace native::engine::pg {

/// columnType() of the field of the path, an array of them ("bigint[]") with []
std::string columnType(const FieldPath &path);
/// Appends the value that path names in the text of COPY, \N for NULL, as cast says (writeCast()): its text by
/// default. With [], a PostgreSQL array, {1,2}, or with Cast::Json a JSON array; a text column takes its text. record:
/// size bytes, its arrays included. array: room for the array before its escape for COPY.
void appendPath(
    std::string &out, const FieldPath &path, Cast cast, const void *record, uint64_t size, std::string &array);

} // namespace native::engine::pg
