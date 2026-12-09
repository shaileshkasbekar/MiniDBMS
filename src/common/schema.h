#pragma once

#include <string>
#include <vector>

#include "common/value.h"

namespace minidb {

struct Column {
    std::string name;
    DataType type = DataType::Int;
    bool primaryKey = false;
    bool notNull = false;
    bool unique = false;
    bool hasDefault = false;
    Value defaultValue;  // DEFAULT <literal>; used by INSERT and ALTER TABLE ADD COLUMN
};

// What happens to child rows when a referenced parent row is deleted.
enum class FkAction { Restrict, Cascade, SetNull };
const char* fkActionName(FkAction a);

// FOREIGN KEY (column) REFERENCES refTable (refColumn).
struct ForeignKey {
    std::string name;
    std::string column;
    std::string refTable;
    std::string refColumn;
    FkAction onDelete = FkAction::Restrict;
};

struct TableSchema {
    std::string name;
    std::vector<Column> columns;
    std::vector<ForeignKey> foreignKeys;

    int findColumn(const std::string& columnName) const {
        for (size_t i = 0; i < columns.size(); ++i)
            if (columns[i].name == columnName) return static_cast<int>(i);
        return -1;
    }
};

// A B+ tree index over one or more columns.
//
// A single INT column is stored with its value as the 64-bit key (supports
// equality and range scans). Any other key (TEXT, DOUBLE or several columns)
// is stored by a 64-bit hash of its values: it supports equality lookups and
// UNIQUE checks, and every match is re-checked against the real row values,
// so hash collisions never produce wrong results.
struct IndexInfo {
    std::string name;
    std::string table;
    std::string column;                // first key column
    bool unique = false;
    std::vector<std::string> columns;  // all key columns (empty in old catalogs = {column})

    std::vector<std::string> keyColumns() const { return columns.empty() ? std::vector<std::string>{column} : columns; }
};

}  // namespace minidb
