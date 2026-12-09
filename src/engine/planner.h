#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/schema.h"
#include "index/btree.h"
#include "sql/ast.h"

namespace minidb {

// Join algorithms. Auto lets the cost-based optimizer choose; the others force
// one algorithm wherever it can be used (benchmarks and tests).
enum class JoinStrategy { Auto, NestedLoop, Hash, SortMerge, IndexNestedLoop };

struct IndexCandidate {
    std::string name;
    int column = -1;           // first key column
    bool unique = false;
    std::vector<int> columns;  // all key columns (empty = {column})
    bool hashed = false;       // TEXT / DOUBLE / multi-column key stored as a 64-bit hash
};

// Key of a hashed index entry: a 64-bit hash of the key values. Values that
// are equal in SQL (INT 3, DOUBLE 3.0) hash the same. Lookups re-check the
// real values, so collisions only cost time.
int64_t indexHashKey(const std::vector<Value>& values);

// How the executor will find candidate rows for a WHERE clause.
struct AccessPlan {
    bool useIndex = false;
    std::string indexName;
    int column = -1;
    bool unique = false;
    std::optional<KeyBound> lo;
    std::optional<KeyBound> hi;
    bool hashed = false;
    std::vector<std::pair<int, std::string>> terms;  // hashed lookups: column, SQL literal it equals

    bool isPointLookup() const {
        return useIndex && lo && hi && lo->key == hi->key && lo->inclusive && hi->inclusive;
    }
};

// Rule-based planner. It looks at the top-level AND-ed conditions of the
// WHERE clause for "column <op> integer-constant" on an indexed column and
// picks the most selective one:
//   equality on a unique index > equality > two-sided range > one-sided range.
// A hashed index (TEXT or several columns) is used for equality on all of
// its key columns. Anything else falls back to a full table scan. The full WHERE clause is
// always re-checked on every candidate row, so the plan only affects speed.
AccessPlan choosePlan(const Expr* where, const std::vector<IndexCandidate>& indexes);

std::string describeAccess(const AccessPlan& plan, const TableSchema& schema);

}  // namespace minidb
