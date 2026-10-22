#include "sql/ast.h"

namespace minidb {

ExprPtr Expr::makeLiteral(Value v) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Literal;
    e->literal = std::move(v);
    return e;
}

ExprPtr Expr::makeColumn(std::string name) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Column;
    e->column = std::move(name);
    return e;
}

ExprPtr Expr::makeUnary(UnOp op, ExprPtr operand) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Unary;
    e->unop = op;
    e->left = std::move(operand);
    return e;
}

ExprPtr Expr::makeBinary(BinOp op, ExprPtr l, ExprPtr r) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Binary;
    e->binop = op;
    e->left = std::move(l);
    e->right = std::move(r);
    return e;
}

ExprPtr Expr::makeIsNull(ExprPtr operand, bool negated) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::IsNull;
    e->negated = negated;
    e->left = std::move(operand);
    return e;
}

const char* binOpSymbol(BinOp op) {
    switch (op) {
        case BinOp::Add: return "+";
        case BinOp::Sub: return "-";
        case BinOp::Mul: return "*";
        case BinOp::Div: return "/";
        case BinOp::Eq: return "=";
        case BinOp::Ne: return "!=";
        case BinOp::Lt: return "<";
        case BinOp::Le: return "<=";
        case BinOp::Gt: return ">";
        case BinOp::Ge: return ">=";
        case BinOp::And: return "AND";
        case BinOp::Or: return "OR";
    }
    return "?";
}

bool isComparison(BinOp op) {
    return op == BinOp::Eq || op == BinOp::Ne || op == BinOp::Lt || op == BinOp::Le || op == BinOp::Gt ||
           op == BinOp::Ge;
}

std::string exprToString(const Expr& e) {
    switch (e.kind) {
        case ExprKind::Literal: return e.literal.toSqlLiteral();
        case ExprKind::Column: return e.column;
        case ExprKind::Unary:
            return e.unop == UnOp::Neg ? "-" + exprToString(*e.left) : "NOT " + exprToString(*e.left);
        case ExprKind::IsNull: return exprToString(*e.left) + (e.negated ? " IS NOT NULL" : " IS NULL");
        case ExprKind::Binary:
            return "(" + exprToString(*e.left) + " " + binOpSymbol(e.binop) + " " + exprToString(*e.right) + ")";
    }
    return "?";
}

std::string statementKind(const Statement& s) {
    if (const auto* sel = std::get_if<SelectStmt>(&s)) return sel->explain ? "EXPLAIN" : "SELECT";
    static const char* const names[] = {"CREATE TABLE",    "DROP TABLE",    "CREATE INDEX", "DROP INDEX",
                                        "INSERT",          "SELECT",        "UPDATE",       "DELETE",
                                        "SHOW TABLES",     "SHOW INDEXES",  "DESCRIBE",     "CREATE DATABASE",
                                        "DROP DATABASE",   "USE",           "SHOW DATABASES"};
    static_assert(sizeof(names) / sizeof(names[0]) == std::variant_size_v<Statement>, "update statement names");
    return names[s.index()];
}

std::string SelectItem::label() const {
    const char* fn = "";
    switch (agg) {
        case AggFunc::None: return star ? "*" : column;
        case AggFunc::Count: fn = "COUNT"; break;
        case AggFunc::Sum: fn = "SUM"; break;
        case AggFunc::Avg: fn = "AVG"; break;
        case AggFunc::Min: fn = "MIN"; break;
        case AggFunc::Max: fn = "MAX"; break;
    }
    return std::string(fn) + "(" + (star ? "*" : column) + ")";
}

}  // namespace minidb
