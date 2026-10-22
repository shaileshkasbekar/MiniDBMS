#pragma once

#include <string>
#include <vector>

#include "common/schema.h"
#include "common/value.h"

namespace minidb {

// Binary row format:
//   [null bitmap: ceil(n/8) bytes]
//   then for each non-NULL column, in order:
//     INT    -> 8 bytes (int64, little endian)
//     DOUBLE -> 8 bytes (IEEE 754)
//     TEXT   -> 2-byte length + bytes
// Values must already match the column types (see coercion in the executor).
std::string serializeRow(const Row& row, const std::vector<Column>& columns);
Row deserializeRow(const char* data, size_t length, const std::vector<Column>& columns);

}  // namespace minidb
