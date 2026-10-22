#pragma once

#include <optional>
#include <string>
#include <vector>

#include "common/schema.h"
#include "index/btree.h"
#include "sql/ast.h"

namespace minidb {

struct IndexCandidate {
    std::string name;
    int column = -1;
    bool unique = false;
};

// How the executor will find candidate rows for a WHERE clause.
struct AccessPlan {
    bool useIndex = false;
    std::string indexName;
    int column = -1;
    bool unique = false;
    std::optional<KeyBound> lo;
    std::optional<KeyBound> hi;

    bool isPointLookup() const {
        return useIndex && lo && hi && lo->key == hi->key && lo->inclusive && hi->inclusive;
    }
};

// Rule-based planner. It looks at the top-level AND-ed conditions of the
// WHERE clause for "column <op> integer-constant" on an indexed column and
// picks the most selective one:
//   equality on a unique index > equality > two-sided range > one-sided range.
// Anything else falls back to a full table scan. The full WHERE clause is
// always re-checked on every candidate row, so the plan only affects speed.
AccessPlan choosePlan(const Expr* where, const std::vector<IndexCandidate>& indexes);

std::string describeAccess(const AccessPlan& plan, const TableSchema& schema);

}  // namespace minidb
