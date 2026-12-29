// The table format kdb: a table of q read at the load, whose message the table keeps (doc/engine/tables.md#kdb)

#pragma once

#include "KdbIpc.hpp"
#include "native/engine/Table.hpp"

#include <memory>
#include <string>

namespace native::engine::kdb {

/// The table of a table of q, or of a keyed table: the columns of its keys, then of its values. message holds the
/// bytes of answer: a column whose cells are those of the message keeps it and reads them in place (the texts, and
/// longs, floats, timespans and booleans without a null). Null: every column copies its cells. Throws
/// std::invalid_argument for another object, or a column that no column of a table takes, with its row.
Table toTable(std::string name, const Object &answer, const std::shared_ptr<const void> &message);

} // namespace native::engine::kdb
