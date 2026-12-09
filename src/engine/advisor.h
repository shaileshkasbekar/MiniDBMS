#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "engine/database.h"

namespace minidb {

// One executed statement, as remembered by the query profiler.
struct QueryLogEntry {
    std::string sql;            // the request text
    size_t statementIndex = 0;  // which statement of `sql`
    std::string kind;           // SELECT, UPDATE, ...
    std::string database;
    double ms = 0;
    uint64_t rowsExamined = 0;
    uint64_t rowsReturned = 0;
    std::string accessPath;
    bool ok = true;
    std::string error;
    int64_t atMs = 0;  // wall clock, milliseconds since the epoch
};

struct IndexRecommendation {
    std::string table;
    std::string column;
    std::string reason;      // "filter (WHERE price > ...)" / "join key"
    std::string sql;         // CREATE INDEX ...
    int queries = 0;         // statements that would have used it
    uint64_t rowsExamined = 0;  // rows those statements read
    uint64_t tableRows = 0;
};

// Index advisor: looks at the logged statements of `db` that read tables
// without a usable index, finds the columns their WHERE / ON conditions
// compare (column = constant, ranges, join keys) and suggests an index for
// each column of a table with at least `minRows` rows that no index starts
// with. Most expensive first.
std::vector<IndexRecommendation> recommendIndexes(Database& db, const std::vector<QueryLogEntry>& log,
                                                  uint64_t minRows = 50);

}  // namespace minidb
