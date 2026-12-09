#include "sql/ast.h"

#include <algorithm>
#include <cctype>

namespace minidb {

const char* fkActionName(FkAction a) {
    switch (a) {
        case FkAction::Restrict: return "RESTRICT";
        case FkAction::Cascade: return "CASCADE";
        case FkAction::SetNull: return "SET NULL";
    }
    return "RESTRICT";
}

ExprPtr Expr::makeLiteral(Value v) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Literal;
    e->literal = std::move(v);
    return e;
}

ExprPtr Expr::makeColumn(std::string name, std::string table) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Column;
    e->column = std::move(name);
    e->table = std::move(table);
    return e;
}

ExprPtr Expr::clone() const {
    auto e = std::make_unique<Expr>();
    e->kind = kind;
    e->literal = literal;
    e->table = table;
    e->column = column;
    e->columnIndex = columnIndex;
    e->outerDepth = outerDepth;
    e->binop = binop;
    e->unop = unop;
    e->negated = negated;
    if (left) e->left = left->clone();
    if (right) e->right = right->clone();
    e->func = func;
    for (const ExprPtr& a : args) e->args.push_back(a ? a->clone() : nullptr);
    e->star = star;
    e->distinct = distinct;
    e->hasElse = hasElse;
    e->castType = castType;
    for (const ExprPtr& p : partitionBy) e->partitionBy.push_back(p->clone());
    for (const OrderSpec& o : windowOrder) e->windowOrder.push_back({o.expr->clone(), o.desc});
    e->subquery = subquery;
    e->paramIndex = paramIndex;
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
        case BinOp::Mod: return "%";
        case BinOp::Concat: return "||";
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

bool isAggregateFunction(const std::string& n) {
    return n == "count" || n == "sum" || n == "avg" || n == "min" || n == "max";
}

bool isWindowOnlyFunction(const std::string& n) {
    return n == "row_number" || n == "rank" || n == "dense_rank" || n == "ntile" || n == "lag" || n == "lead" ||
           n == "first_value" || n == "last_value" || n == "percent_rank" || n == "cume_dist";
}

namespace {

std::string upper(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return s;
}

using Printer = std::string (*)(const Expr&);

std::string joinArgs(const std::vector<ExprPtr>& args, Printer p) {
    std::string out;
    for (const ExprPtr& a : args) out += (out.empty() ? "" : ", ") + p(*a);
    return out;
}

std::string windowSpec(const Expr& e, Printer p) {
    std::string spec;
    if (!e.partitionBy.empty()) spec += "PARTITION BY " + joinArgs(e.partitionBy, p);
    if (!e.windowOrder.empty()) {
        spec += spec.empty() ? "ORDER BY " : " ORDER BY ";
        for (size_t i = 0; i < e.windowOrder.size(); ++i)
            spec += (i ? ", " : "") + p(*e.windowOrder[i].expr) + (e.windowOrder[i].desc ? " DESC" : "");
    }
    return " OVER (" + spec + ")";
}

// Forms shared by exprToString and exprLabel (everything but operators).
std::string commonForm(const Expr& e, Printer p) {
    switch (e.kind) {
        case ExprKind::Literal: return e.literal.toSqlLiteral();
        case ExprKind::Column: return e.table.empty() ? e.column : e.table + "." + e.column;
        case ExprKind::Param: return "$" + std::to_string(e.paramIndex + 1);
        case ExprKind::Function:
            if (e.func == "cast") return "CAST(" + p(*e.args[0]) + " AS " + dataTypeName(e.castType) + ")";
            return upper(e.func) + "(" + joinArgs(e.args, p) + ")";
        case ExprKind::Aggregate:
        case ExprKind::Window: {
            std::string s = upper(e.func) + "(" + (e.distinct ? "DISTINCT " : "") +
                            (e.star ? std::string("*") : joinArgs(e.args, p)) + ")";
            return e.kind == ExprKind::Window ? s + windowSpec(e, p) : s;
        }
        case ExprKind::Subquery: return "(subquery)";
        case ExprKind::Exists: return std::string(e.negated ? "NOT " : "") + "EXISTS (subquery)";
        case ExprKind::Case: {
            std::string s = "CASE";
            if (e.left) s += " " + p(*e.left);
            const size_t pairs = (e.args.size() - (e.hasElse ? 1 : 0)) / 2;
            for (size_t i = 0; i < pairs; ++i) s += " WHEN " + p(*e.args[2 * i]) + " THEN " + p(*e.args[2 * i + 1]);
            if (e.hasElse) s += " ELSE " + p(*e.args.back());
            return s + " END";
        }
        default: return "";
    }
}

int precedence(const Expr& e) {
    if (e.kind != ExprKind::Binary) return 10;
    switch (e.binop) {
        case BinOp::Or: return 1;
        case BinOp::And: return 2;
        case BinOp::Add:
        case BinOp::Sub:
        case BinOp::Concat: return 4;
        case BinOp::Mul:
        case BinOp::Div:
        case BinOp::Mod: return 5;
        default: return 3;
    }
}

std::string labelChild(const Expr& child, int parentPrec) {
    std::string s = exprLabel(child);
    return precedence(child) < parentPrec ? "(" + s + ")" : s;
}

}  // namespace

std::string exprToString(const Expr& e) {
    switch (e.kind) {
        case ExprKind::Unary:
            return e.unop == UnOp::Neg ? "-" + exprToString(*e.left) : "NOT " + exprToString(*e.left);
        case ExprKind::IsNull: return exprToString(*e.left) + (e.negated ? " IS NOT NULL" : " IS NULL");
        case ExprKind::Binary:
            return "(" + exprToString(*e.left) + " " + binOpSymbol(e.binop) + " " + exprToString(*e.right) + ")";
        case ExprKind::InList:
            return "(" + exprToString(*e.left) + (e.negated ? " NOT IN (" : " IN (") + joinArgs(e.args, exprToString) +
                   "))";
        case ExprKind::InSubquery:
            return "(" + exprToString(*e.left) + (e.negated ? " NOT IN" : " IN") + " (subquery))";
        case ExprKind::Like:
            return "(" + exprToString(*e.left) + (e.negated ? " NOT LIKE " : " LIKE ") + exprToString(*e.right) + ")";
        default: return commonForm(e, exprToString);
    }
}

std::string exprLabel(const Expr& e) {
    switch (e.kind) {
        case ExprKind::Unary:
            return e.unop == UnOp::Neg ? "-" + labelChild(*e.left, 6) : "NOT " + labelChild(*e.left, 3);
        case ExprKind::IsNull: return labelChild(*e.left, 4) + (e.negated ? " IS NOT NULL" : " IS NULL");
        case ExprKind::Binary: {
            const int p = precedence(e);
            // Left-associative: a right child of equal precedence needs parentheses.
            std::string r = exprLabel(*e.right);
            if (precedence(*e.right) <= p && e.right->kind == ExprKind::Binary) r = "(" + r + ")";
            return labelChild(*e.left, p) + " " + binOpSymbol(e.binop) + " " + r;
        }
        case ExprKind::InList:
            return labelChild(*e.left, 4) + (e.negated ? " NOT IN (" : " IN (") + joinArgs(e.args, exprLabel) + ")";
        case ExprKind::InSubquery: return labelChild(*e.left, 4) + (e.negated ? " NOT IN" : " IN") + " (subquery)";
        case ExprKind::Like:
            return labelChild(*e.left, 4) + (e.negated ? " NOT LIKE " : " LIKE ") + labelChild(*e.right, 4);
        default: return commonForm(e, exprLabel);
    }
}

std::string statementKind(const Statement& s) {
    if (const auto* sel = std::get_if<SelectStmt>(&s)) return sel->explain ? "EXPLAIN" : "SELECT";
    if (const auto* show = std::get_if<ShowTablesStmt>(&s); show && show->views) return "SHOW VIEWS";
    static const char* const names[] = {
        "CREATE TABLE", "DROP TABLE",      "CREATE INDEX", "DROP INDEX",     "INSERT",     "SELECT",
        "UPDATE",       "DELETE",          "SHOW TABLES",  "SHOW INDEXES",   "DESCRIBE",   "CREATE DATABASE",
        "DROP DATABASE", "USE",            "SHOW DATABASES", "BEGIN",        "COMMIT",     "ROLLBACK",
        "CHECKPOINT",   "CREATE VIEW",     "DROP VIEW",    "PREPARE",        "EXECUTE",    "DEALLOCATE",
        "ALTER TABLE",  "ANALYZE",         "SHOW STATS"};
    static_assert(sizeof(names) / sizeof(names[0]) == std::variant_size_v<Statement>, "update statement names");
    return names[s.index()];
}

std::string SelectItem::label() const {
    if (!alias.empty()) return alias;
    if (!expr) return table.empty() ? "*" : table + ".*";
    return exprLabel(*expr);
}

const char* joinTypeName(JoinType t) {
    switch (t) {
        case JoinType::Inner: return "INNER JOIN";
        case JoinType::Left: return "LEFT JOIN";
        case JoinType::Right: return "RIGHT JOIN";
        case JoinType::Full: return "FULL OUTER JOIN";
        case JoinType::Cross: return "CROSS JOIN";
    }
    return "JOIN";
}

}  // namespace minidb
