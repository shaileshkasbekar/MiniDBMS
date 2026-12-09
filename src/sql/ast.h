#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "common/schema.h"
#include "common/value.h"

namespace minidb {

struct SelectStmt;

// ------------------------------------------------------------- expressions

enum class ExprKind {
    Literal,
    Column,
    Unary,
    Binary,
    IsNull,
    Function,    // scalar function: UPPER(x), COALESCE(a, b), CAST(x AS INT) ...
    Aggregate,   // COUNT / SUM / AVG / MIN / MAX (one value per group)
    Window,      // ROW_NUMBER() OVER (...), SUM(x) OVER (...) ...
    Subquery,    // (SELECT ...) used as a value
    Exists,      // EXISTS (SELECT ...)
    InList,      // x [NOT] IN (a, b, c)
    InSubquery,  // x [NOT] IN (SELECT ...)
    Case,        // CASE [x] WHEN ... THEN ... [ELSE ...] END
    Like,        // x [NOT] LIKE pattern
    Param        // ? or $n in a prepared statement
};
enum class BinOp { Add, Sub, Mul, Div, Mod, Concat, Eq, Ne, Lt, Le, Gt, Ge, And, Or };
enum class UnOp { Neg, Not };

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct OrderSpec {
    ExprPtr expr;
    bool desc = false;
};

struct Expr {
    ExprKind kind = ExprKind::Literal;
    Value literal;            // Literal
    std::string table;        // Column: optional qualifier (table name or alias), "" if none
    std::string column;       // Column
    int columnIndex = -1;     // Column: resolved by bindExpr()
    int outerDepth = 0;       // Column: 0 = this query's row, k = k-th enclosing query (correlated subquery)
    BinOp binop = BinOp::Eq;  // Binary
    UnOp unop = UnOp::Not;    // Unary
    bool negated = false;     // IsNull / InList / InSubquery / Like / Exists: NOT form
    ExprPtr left;             // Binary left side; Unary/IsNull/In/Like operand; Case operand
    ExprPtr right;            // Binary right side; Like pattern

    std::string func;               // Function / Aggregate / Window: lower-case name
    std::vector<ExprPtr> args;      // call arguments; IN list; CASE when/then pairs (+ else)
    bool star = false;              // COUNT(*)
    bool distinct = false;          // COUNT(DISTINCT x)
    bool hasElse = false;           // Case: last arg is the ELSE value
    DataType castType = DataType::Int;  // Function "cast"
    std::vector<ExprPtr> partitionBy;   // Window
    std::vector<OrderSpec> windowOrder; // Window
    std::shared_ptr<SelectStmt> subquery;  // Subquery / Exists / InSubquery
    int paramIndex = -1;            // Param: 0-based

    static ExprPtr makeLiteral(Value v);
    static ExprPtr makeColumn(std::string name, std::string table = "");
    ExprPtr clone() const;  // deep copy (a subquery's statement is shared)
    static ExprPtr makeUnary(UnOp op, ExprPtr operand);
    static ExprPtr makeBinary(BinOp op, ExprPtr l, ExprPtr r);
    static ExprPtr makeIsNull(ExprPtr operand, bool negated);
};

const char* binOpSymbol(BinOp op);
bool isComparison(BinOp op);
// Fully parenthesised form (used by EXPLAIN and the tests).
std::string exprToString(const Expr& e);
// Readable form used for result column names: "price * qty", "COUNT(*)".
std::string exprLabel(const Expr& e);
bool isAggregateFunction(const std::string& lowerName);
bool isWindowOnlyFunction(const std::string& lowerName);  // row_number, rank, ...

// -------------------------------------------------------------- statements

struct ForeignKeyDef {
    std::string column;
    std::string refTable;
    std::string refColumn;  // "" = the parent's primary key
    FkAction onDelete = FkAction::Restrict;
};

struct CreateTableStmt {
    std::string table;
    std::vector<Column> columns;
    std::vector<ForeignKeyDef> foreignKeys;
    std::vector<std::vector<std::string>> uniqueGroups;  // UNIQUE (a, b)
    bool ifNotExists = false;
};

struct DropTableStmt {
    std::string table;
    bool ifExists = false;
};

struct CreateIndexStmt {
    std::string name;
    std::string table;
    std::string column;                // first column (kept for older code)
    std::vector<std::string> columns;  // all key columns, in order
    bool unique = false;
};

struct DropIndexStmt {
    std::string name;
};

struct InsertStmt {
    std::string table;
    std::vector<std::string> columns;  // empty = all columns in table order
    std::vector<std::vector<ExprPtr>> rows;
    std::shared_ptr<SelectStmt> select;  // INSERT ... SELECT
};

enum class AggFunc { None, Count, Sum, Avg, Min, Max };

// One entry of the select list. `expr` holds the general expression; the
// remaining fields describe simple items (column, t.*, aggregate of a column)
// the way older code and tests read them.
struct SelectItem {
    ExprPtr expr;        // null for * and t.*
    AggFunc agg = AggFunc::None;
    bool star = false;   // SELECT *, t.* or COUNT(*)
    std::string table;   // optional qualifier: t.col, t.* or COUNT(t.col)
    std::string column;  // plain column or aggregate argument
    std::string alias;   // AS name ("" if none)
    std::string label() const;  // the alias, or the item as written
};

struct OrderItem {
    ExprPtr expr;        // what to sort by
    std::string table;   // qualifier when expr is a plain column
    std::string column;  // column name when expr is a plain column
    int position = 0;    // ORDER BY 2: the 2nd output column (1-based)
    bool desc = false;
};

enum class JoinType { Inner, Left, Right, Full, Cross };
const char* joinTypeName(JoinType t);  // "INNER JOIN", "LEFT JOIN", ...

// One "<type> JOIN table [AS alias] [ON condition]" of a SELECT.
struct JoinClause {
    JoinType type = JoinType::Inner;
    std::string table;
    std::string alias;  // "" if none
    ExprPtr on;         // null for CROSS JOIN
    std::shared_ptr<SelectStmt> subquery;  // JOIN (SELECT ...) alias
};

struct CommonTableExpr {
    std::string name;
    std::vector<std::string> columns;  // optional column names
    std::shared_ptr<SelectStmt> query;
};

enum class SetOpType { Union, Intersect, Except };
struct SetOperation {
    SetOpType type = SetOpType::Union;
    bool all = false;
    std::shared_ptr<SelectStmt> query;
};

struct SelectStmt {
    std::vector<CommonTableExpr> ctes;  // WITH ...
    bool recursive = false;             // WITH RECURSIVE
    bool distinct = false;
    std::vector<SelectItem> items;
    bool hasFrom = true;
    std::string table;               // first table in FROM
    std::string alias;               // its alias ("" if none)
    std::shared_ptr<SelectStmt> fromSubquery;  // FROM (SELECT ...) alias
    std::vector<JoinClause> joins;   // further tables, joined left to right
    ExprPtr where;
    std::vector<ExprPtr> groupBy;
    ExprPtr having;
    std::vector<SetOperation> setOps;  // UNION / INTERSECT / EXCEPT parts after this one
    std::vector<OrderItem> orderBy;    // with setOps: applies to the combined result
    std::optional<int64_t> limit;
    std::optional<int64_t> offset;
    bool explain = false;
    bool analyze = false;              // EXPLAIN ANALYZE: run and report actual numbers
};

struct Assignment {
    std::string column;
    ExprPtr value;
};

struct UpdateStmt {
    std::string table;
    std::vector<Assignment> assignments;
    ExprPtr where;
};

struct DeleteStmt {
    std::string table;
    ExprPtr where;
};

struct ShowTablesStmt {
    bool views = false;  // SHOW VIEWS
};
struct ShowIndexesStmt {};
struct DescribeStmt {
    std::string table;
};

// Database-level statements (handled by Workspace, not by Database).
struct CreateDatabaseStmt {
    std::string name;
    bool ifNotExists = false;
};
struct DropDatabaseStmt {
    std::string name;
    bool ifExists = false;
};
struct UseDatabaseStmt {
    std::string name;
};
struct ShowDatabasesStmt {};

// Transaction control.
struct BeginStmt {};
struct CommitStmt {};
struct RollbackStmt {};
struct CheckpointStmt {};

// Views and prepared statements keep their SQL text.
struct CreateViewStmt {
    std::string name;
    std::string sql;  // the SELECT, as written
    bool orReplace = false;
};
struct DropViewStmt {
    std::string name;
    bool ifExists = false;
};
struct PrepareStmt {
    std::string name;
    std::string sql;
};
struct ExecuteStmt {
    std::string name;
    std::vector<ExprPtr> params;
};
struct DeallocateStmt {
    std::string name;
};

enum class AlterAction { AddColumn, DropColumn, RenameColumn, RenameTable, AddForeignKey };
struct AlterTableStmt {
    std::string table;
    AlterAction action = AlterAction::AddColumn;
    Column column;            // AddColumn
    std::string name;         // DropColumn / RenameColumn: column; RenameTable: new table name
    std::string newName;      // RenameColumn
    ForeignKeyDef foreignKey; // AddForeignKey
};

struct AnalyzeStmt {
    std::string table;  // "" = every table
};

struct ShowStatsStmt {
    std::string table;  // "" = every table
};

using Statement =
    std::variant<CreateTableStmt, DropTableStmt, CreateIndexStmt, DropIndexStmt, InsertStmt, SelectStmt, UpdateStmt,
                 DeleteStmt, ShowTablesStmt, ShowIndexesStmt, DescribeStmt, CreateDatabaseStmt, DropDatabaseStmt,
                 UseDatabaseStmt, ShowDatabasesStmt, BeginStmt, CommitStmt, RollbackStmt, CheckpointStmt,
                 CreateViewStmt, DropViewStmt, PrepareStmt, ExecuteStmt, DeallocateStmt, AlterTableStmt, AnalyzeStmt,
                 ShowStatsStmt>;

// Display name of a statement type, e.g. "CREATE TABLE", "SELECT", "USE".
std::string statementKind(const Statement& s);

}  // namespace minidb
