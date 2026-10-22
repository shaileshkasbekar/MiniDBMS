#pragma once

#include <string>

#include "engine/database.h"

namespace minidb {

// Renders a result set as an ASCII table, e.g.
//   +----+-------+
//   | id | name  |
//   +----+-------+
//   |  1 | Alice |
//   +----+-------+
std::string formatTable(const QueryResult& result);

}  // namespace minidb
