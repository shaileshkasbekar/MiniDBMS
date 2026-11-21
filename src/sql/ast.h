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

// ------------------------------------------------------------- expressions

enum class ExprKind { Literal, Column, Unary, Binary, IsNull };
enum class BinOp { Add, Sub, Mul, Div, Eq, Ne, Lt, Le, Gt, Ge, And, Or };
enum class UnOp { Neg, Not };

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

struct Expr {
    ExprKind kind = ExprKind::Literal;
    Value literal;            // Literal
    std::string table;        // Column: optional qualifier (table name or alias), "" if none
    std::string column;       // Column
    int columnIndex = -1;     // Column: resolved by bindExpr()
    BinOp binop = BinOp::Eq;  // Binary
    UnOp unop = UnOp::Not;    // Unary
    bool negated = false;     // IsNull: true for IS NOT NULL
    ExprPtr left;             // Binary left side, Unary/IsNull operand
    ExprPtr right;            // Binary right side

    static ExprPtr makeLiteral(Value v);
    static ExprPtr makeColumn(std::string name, std::string table = "");
    ExprPtr clone() const;  // deep copy
    static ExprPtr makeUnary(UnOp op, ExprPtr operand);
    static ExprPtr makeBinary(BinOp op, ExprPtr l, ExprPtr r);
    static ExprPtr makeIsNull(ExprPtr operand, bool negated);
};

const char* binOpSymbol(BinOp op);
bool isComparison(BinOp op);
std::string exprToString(const Expr& e);

// -------------------------------------------------------------- statements

struct CreateTableStmt {
    std::string table;
    std::vector<Column> columns;
    bool ifNotExists = false;
};

struct DropTableStmt {
    std::string table;
    bool ifExists = false;
};

struct CreateIndexStmt {
    std::string name;
    std::string table;
    std::string column;
    bool unique = false;
};

struct DropIndexStmt {
    std::string name;
};

struct InsertStmt {
    std::string table;
    std::vector<std::string> columns;  // empty = all columns in table order
    std::vector<std::vector<ExprPtr>> rows;
};

enum class AggFunc { None, Count, Sum, Avg, Min, Max };

struct SelectItem {
    AggFunc agg = AggFunc::None;
    bool star = false;   // SELECT *, t.* or COUNT(*)
    std::string table;   // optional qualifier: t.col, t.* or COUNT(t.col)
    std::string column;  // plain column or aggregate argument
    std::string alias;   // AS name ("" if none)
    std::string label() const;  // the alias, or the item as written
};

struct OrderItem {
    std::string table;   // optional qualifier
    std::string column;  // column name, or an alias from the select list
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
};

struct SelectStmt {
    std::string table;               // first table in FROM
    std::string alias;               // its alias ("" if none)
    std::vector<JoinClause> joins;   // further tables, joined left to right
    std::vector<SelectItem> items;
    ExprPtr where;
    std::vector<OrderItem> orderBy;
    std::optional<int64_t> limit;
    bool explain = false;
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

struct ShowTablesStmt {};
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

using Statement = std::variant<CreateTableStmt, DropTableStmt, CreateIndexStmt, DropIndexStmt, InsertStmt,
                               SelectStmt, UpdateStmt, DeleteStmt, ShowTablesStmt, ShowIndexesStmt, DescribeStmt,
                               CreateDatabaseStmt, DropDatabaseStmt, UseDatabaseStmt, ShowDatabasesStmt>;

// Display name of a statement type, e.g. "CREATE TABLE", "SELECT", "USE".
std::string statementKind(const Statement& s);

}  // namespace minidb
