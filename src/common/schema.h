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
};

struct TableSchema {
    std::string name;
    std::vector<Column> columns;

    int findColumn(const std::string& columnName) const {
        for (size_t i = 0; i < columns.size(); ++i)
            if (columns[i].name == columnName) return static_cast<int>(i);
        return -1;
    }
};

struct IndexInfo {
    std::string name;
    std::string table;
    std::string column;
    bool unique = false;
};

}  // namespace minidb
