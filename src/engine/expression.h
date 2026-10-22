#pragma once

#include "common/schema.h"
#include "common/value.h"
#include "sql/ast.h"

namespace minidb {

// Resolves column names in `e` to column positions in `schema`.
// Throws DbError for unknown columns.
void bindExpr(Expr& e, const TableSchema& schema);

bool containsColumnRef(const Expr& e);

// Evaluates a bound expression against a row. Booleans are INT 1 / 0.
// Uses SQL three-valued logic: comparisons involving NULL yield NULL.
Value evalExpr(const Expr& e, const Row& row);

// True only for a non-NULL, non-zero value (how WHERE treats a result).
bool isTrue(const Value& v);

}  // namespace minidb
