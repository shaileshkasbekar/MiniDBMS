#pragma once

#include <string>
#include <vector>

#include "common/schema.h"
#include "common/value.h"
#include "sql/ast.h"

namespace minidb {

// The tables ("sources") visible in a query and where their columns sit in a
// row. A single-table query has one source. A JOIN puts the rows of all
// sources side by side, so the combined row is
//   [columns of source 0][columns of source 1]...
// and every column has one fixed position in it.
class Scope {
public:
    struct Source {
        std::string qualifier;  // alias if given, otherwise the table name
        std::string table;      // real table name
        size_t first = 0;       // position of its first column in the row
        size_t count = 0;       // number of columns
    };
    struct Col {
        std::string name;
        DataType type = DataType::Int;
        size_t source = 0;
    };

    static Scope forTable(const TableSchema& schema, const std::string& alias = "");

    // Appends a table. Throws if its qualifier is already used (for a self
    // join, each copy of the table needs its own alias).
    void addSource(const std::string& table, const std::string& alias, const std::vector<Column>& columns);

    // Position of "qualifier.column" (qualifier may be empty). Throws DbError
    // for an unknown table/alias, an unknown column, or an ambiguous name.
    size_t resolve(const std::string& qualifier, const std::string& column) const;

    const Source* findSource(const std::string& qualifier) const;  // nullptr if absent
    const std::vector<Source>& sources() const { return sources_; }
    const std::vector<Col>& columns() const { return columns_; }
    size_t width() const { return columns_.size(); }
    bool isDuplicateName(const std::string& column) const;  // exists in more than one source
    std::string qualifiedName(size_t position) const;        // "qualifier.column"

private:
    std::vector<Source> sources_;
    std::vector<Col> columns_;
};

// Resolves column names in `e` to positions in the scope's row.
// Throws DbError for unknown or ambiguous columns.
void bindExpr(Expr& e, const Scope& scope);
// Single-table form: qualified names may use the table's name.
void bindExpr(Expr& e, const TableSchema& schema);

bool containsColumnRef(const Expr& e);

// Evaluates a bound expression against a row. Booleans are INT 1 / 0.
// Uses SQL three-valued logic: comparisons involving NULL yield NULL.
Value evalExpr(const Expr& e, const Row& row);

// True only for a non-NULL, non-zero value (how WHERE treats a result).
bool isTrue(const Value& v);

}  // namespace minidb
