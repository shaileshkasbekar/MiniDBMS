#pragma once

#include <map>
#include <string>
#include <vector>

#include "common/schema.h"

namespace minidb {

// Optimizer statistics of one column, collected by ANALYZE.
struct ColumnStats {
    uint64_t distinct = 0;  // number of distinct non-NULL values
    uint64_t nulls = 0;
    Value min, max;         // NULL when the column has no values
};

struct TableStats {
    uint64_t rowCount = 0;
    std::map<std::string, ColumnStats> columns;
};

// The catalog stores metadata about tables and indexes in a small text file
// (catalog.dat) inside the data directory. Example:
//
//   MINIDB_CATALOG 1
//   TABLE users 2
//   COLUMN id INT 1 1 0
//   COLUMN name TEXT 0 0 0 DEFAULT 543a616e6f6e
//   FK fk_users_dept dept_id departments dept_id RESTRICT
//   INDEX pk_users users id 1
//   INDEX idx_name_age users name 0 COLUMNS name,age
//   VIEW adults <hex-encoded SQL>
//   STATS users 120
//   COLSTATS users id 120 0 <hex min> <hex max>
//
// Lines added after version 1.0 (DEFAULT, FK, COLUMNS, VIEW, STATS) are
// optional, so catalogs written by older versions load unchanged.
class Catalog {
public:
    void load(const std::string& path);  // a missing file means an empty catalog
    void save() const;                   // writes to a temp file, then renames

    std::map<std::string, TableSchema> tables;
    std::map<std::string, IndexInfo> indexes;
    std::map<std::string, std::string> views;  // name -> SELECT text
    std::map<std::string, TableStats> stats;   // table -> statistics

private:
    std::string path_;
};

// Hex encoding used for free text in the catalog.
std::string hexEncode(const std::string& s);
std::string hexDecode(const std::string& s);
// Typed value <-> catalog token ("I:42", "D:2.5", "T:abc", "N:"), hex-encoded.
std::string encodeValue(const Value& v);
Value decodeValue(const std::string& token);

}  // namespace minidb
