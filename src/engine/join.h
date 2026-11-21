#pragma once

#include <string>
#include <vector>

#include "common/value.h"
#include "engine/expression.h"
#include "sql/ast.h"

namespace minidb {

// How one join step is executed.
struct JoinMethod {
    bool hash = false;   // hash join on an equality; otherwise nested loop
    size_t leftKey = 0;  // hash join: key position in the left (accumulated) row
    size_t rightKey = 0; // hash join: key position in the combined row (>= leftWidth)
    std::string describe() const;
};

// Picks the join algorithm. If the AND-ed parts of `on` contain
// "left_column = right_column" (one side from the tables joined so far, the
// other from the new table), a hash join on that pair is used; otherwise a
// nested-loop join. `on` must already be bound against `scope`, whose first
// `leftWidth` columns belong to the tables joined so far.
// Throws if the key columns can never be compared (TEXT vs. number).
JoinMethod chooseJoinMethod(const Expr* on, size_t leftWidth, const Scope& scope);

// Joins `left` rows (each leftWidth values) with `right` rows (each
// rightWidth values). Output rows are left values followed by right values.
//   INNER : pairs for which `on` is TRUE
//   LEFT  : + every unmatched left row, right side NULL
//   RIGHT : + every unmatched right row, left side NULL
//   FULL  : + both of the above
//   CROSS : every pair (`on` is null)
std::vector<Row> joinRows(const std::vector<Row>& left, size_t leftWidth, const std::vector<Row>& right,
                          size_t rightWidth, JoinType type, const Expr* on, const JoinMethod& method);

}  // namespace minidb
