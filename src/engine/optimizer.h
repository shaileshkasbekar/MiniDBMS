#pragma once

#include <functional>
#include <vector>

#include "common/schema.h"
#include "engine/catalog.h"
#include "engine/planner.h"
#include "sql/ast.h"

namespace minidb {

// Cost-based optimizer support: cardinality and selectivity estimates, and
// the cost constants used to compare access paths and join algorithms.
//
// Statistics come from ANALYZE (catalog STATS lines). Without them the
// optimizer still knows each table's exact row count and which columns are
// unique, and uses textbook default selectivities for the rest.

// What is known about one column of a relation.
struct ColumnEstimate {
    double distinct = -1;  // number of distinct non-NULL values (-1 = unknown)
    double nullFraction = -1;
    bool unique = false;   // PRIMARY KEY / UNIQUE
    bool hasRange = false; // numeric min / max known
    double min = 0, max = 0;
};

struct RelationEstimate {
    double rows = 0;
    bool analyzed = false;  // statistics from ANALYZE are available
    std::vector<ColumnEstimate> columns;
};

// A base table: row count from the heap, unique columns from the indexes,
// distinct counts and ranges from ANALYZE when present.
RelationEstimate estimateTable(const TableSchema& schema, uint64_t rowCount, const TableStats* stats,
                               const std::vector<bool>& uniqueColumns);
// A materialized relation (view, WITH query, subquery): exact numbers.
RelationEstimate estimateRows(const std::vector<Row>& rows, size_t width);

// Looks up the estimate of a bound column position (nullptr = unknown).
using ColumnLookup = std::function<const ColumnEstimate*(int column)>;

// Fraction of rows for which `pred` is TRUE. Columns of enclosing queries,
// literals and parameters count as constants.
double selectivity(const Expr& pred, const ColumnLookup& lookup);
// Expected number of rows an index access plan returns.
double estimateIndexRows(const AccessPlan& plan, const RelationEstimate& rel);

// Cost units: reading one row sequentially costs 1.
namespace cost {
constexpr double kSeqRow = 1.0;        // sequential heap read, per row
constexpr double kRandomRow = 4.0;     // heap read through an index, per row
constexpr double kIndexProbe = 3.0;    // one B+ tree descent
constexpr double kHashBuild = 1.5;     // insert one row into a hash table
constexpr double kHashProbe = 1.0;     // look one row up
constexpr double kPredicate = 1.0;     // evaluate a join condition for one pair of rows
constexpr double kSortRow = 0.5;       // per row and per log2(n) while sorting
constexpr double kOutputRow = 0.1;     // build one output row
constexpr double kHashMemoryRows = 2e6; // beyond this a hash table no longer fits in memory
}  // namespace cost

// How the executor joins inner joins.
const char* joinStrategyName(JoinStrategy s);  // "hash join", "sort-merge join", ...

}  // namespace minidb
