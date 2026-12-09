#pragma once

#include <string>
#include <vector>

#include "common/schema.h"
#include "common/value.h"
#include "engine/database.h"

namespace minidb {

// CSV and JSON import / export of result sets and tables.
//
// CSV: RFC 4180 style. The first line holds the column names; fields with a
// comma, quote or line break are quoted, quotes are doubled. NULL is an empty
// unquoted field (an empty TEXT value is written as "").
// JSON: an array of objects, one per row: [{"id": 1, "name": "Asha"}, ...].

std::string toCsv(const QueryResult& r);
std::string toJson(const QueryResult& r);

// Rows to insert into `schema`: `columns` receives the target column
// positions (from the CSV header / JSON keys), every row has one value per
// target column, converted to the column's type. Throws DbError with the line
// (CSV) or element (JSON) number on bad input.
struct ImportData {
    std::vector<size_t> columns;
    std::vector<Row> rows;
};
ImportData parseCsv(const std::string& text, const TableSchema& schema);
ImportData parseJsonRows(const std::string& text, const TableSchema& schema);

// INSERT statements (batches of `batch` rows) for imported data.
std::vector<std::string> insertStatements(const TableSchema& schema, const ImportData& data, size_t batch = 500);

}  // namespace minidb
