#pragma once

#include <string>
#include <unordered_set>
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
        bool typeKnown = true;  // false for columns of subqueries whose values were all NULL
    };

    static Scope forTable(const TableSchema& schema, const std::string& alias = "");

    // Appends a table. Throws if its qualifier is already used (for a self
    // join, each copy of the table needs its own alias).
    void addSource(const std::string& table, const std::string& alias, const std::vector<Column>& columns);
    void addSource(const std::string& table, const std::string& alias, const std::vector<Col>& columns);

    // Position of "qualifier.column" (qualifier may be empty). Throws DbError
    // for an unknown table/alias, an unknown column, or an ambiguous name.
    size_t resolve(const std::string& qualifier, const std::string& column) const;
    // Like resolve(), but returns false (instead of throwing) when the name
    // simply does not exist here, so an enclosing query can be tried.
    bool tryResolve(const std::string& qualifier, const std::string& column, size_t& pos) const;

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

// Name resolution context: this query's scope plus the scopes of the
// queries it is nested in (for correlated subqueries).
struct BindContext {
    const Scope* scope = nullptr;
    const BindContext* outer = nullptr;
    mutable bool usedOuter = false;  // set when a column resolved to an enclosing query
};

class SubqueryRunner;

// Evaluation context: the current row, the rows of enclosing queries and the
// executor that runs subqueries.
struct EvalContext {
    const Row* row = nullptr;
    const BindContext* bind = nullptr;  // names of `row`'s query (lets subqueries see its columns)
    const EvalContext* outer = nullptr;
    SubqueryRunner* runner = nullptr;
};

// The result of a subquery, with a hash set for fast IN checks.
struct SubqueryResult {
    std::vector<Row> rows;
    size_t columns = 0;
    std::unordered_set<std::string> keys;  // keys of the non-NULL first-column values
    bool hasNull = false;
};

class SubqueryRunner {
public:
    virtual ~SubqueryRunner() = default;
    virtual const SubqueryResult& runSubquery(const Expr& e, const EvalContext& ctx) = 0;
};

// Resolves column names in `e` to positions in the scope's row.
// Throws DbError for unknown or ambiguous columns. Subqueries are bound when
// they run; aggregates and window functions are rejected unless allowed.
void bindExpr(Expr& e, const BindContext& ctx);
void bindExpr(Expr& e, const Scope& scope);
// Single-table form: qualified names may use the table's name.
void bindExpr(Expr& e, const TableSchema& schema);

bool containsColumnRef(const Expr& e);
bool containsAggregate(const Expr& e);  // not looking inside subqueries
bool containsWindow(const Expr& e);
bool containsSubquery(const Expr& e);
// Structural equality of two bound expressions (GROUP BY matching).
bool sameExpr(const Expr& a, const Expr& b);

// Evaluates a bound expression against a row. Booleans are INT 1 / 0.
// Uses SQL three-valued logic: comparisons involving NULL yield NULL.
Value evalExpr(const Expr& e, const EvalContext& ctx);
Value evalExpr(const Expr& e, const Row& row);

// True only for a non-NULL, non-zero value (how WHERE treats a result).
bool isTrue(const Value& v);

// Hash key for grouping, DISTINCT, IN and hash joins. Values that are equal
// in SQL get the same key (INT 3 and DOUBLE 3.0). Returns false for NULL.
bool valueKey(const Value& v, std::string& key);
// Key of a whole row; NULLs are grouped together (GROUP BY / DISTINCT rules).
std::string rowKey(const Row& row);
// Ordering used by ORDER BY: NULLs first, then compare().
int compareForSort(const Value& a, const Value& b);

// SQL LIKE with % and _ (case-sensitive).
bool likeMatch(const std::string& text, const std::string& pattern);

}  // namespace minidb
