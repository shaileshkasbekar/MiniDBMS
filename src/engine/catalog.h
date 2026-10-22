#pragma once

#include <map>
#include <string>

#include "common/schema.h"

namespace minidb {

// The catalog stores metadata about tables and indexes in a small text file
// (catalog.dat) inside the data directory. Example:
//
//   MINIDB_CATALOG 1
//   TABLE users 2
//   COLUMN id INT 1 1 0
//   COLUMN name TEXT 0 0 0
//   INDEX pk_users users id 1
class Catalog {
public:
    void load(const std::string& path);  // a missing file means an empty catalog
    void save() const;                   // writes to a temp file, then renames

    std::map<std::string, TableSchema> tables;
    std::map<std::string, IndexInfo> indexes;

private:
    std::string path_;
};

}  // namespace minidb
