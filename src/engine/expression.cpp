#include "engine/expression.h"

namespace minidb {

namespace {

Value boolValue(bool b) { return Value::Int(b ? 1 : 0); }

// -1 = NULL (unknown), 0 = false, 1 = true
int truth(const Value& v) {
    if (v.isNull()) return -1;
    if (v.isInt()) return v.asInt() != 0 ? 1 : 0;
    if (v.isDouble()) return v.asDouble() != 0.0 ? 1 : 0;
    throw DbError("TEXT value cannot be used as a condition");
}

Value arithmetic(BinOp op, const Value& a, const Value& b) {
    if (a.isNull() || b.isNull()) return Value::Null();
    if (!a.isNumeric() || !b.isNumeric())
        throw DbError(std::string("Operator '") + binOpSymbol(op) + "' needs numeric operands, got " + a.typeName() +
                      " and " + b.typeName());
    if (a.isInt() && b.isInt()) {
        const int64_t x = a.asInt(), y = b.asInt();
        switch (op) {
            case BinOp::Add: return Value::Int(x + y);
            case BinOp::Sub: return Value::Int(x - y);
            case BinOp::Mul: return Value::Int(x * y);
            case BinOp::Div:
                if (y == 0) throw DbError("Division by zero");
                return Value::Int(x / y);  // integer division, like PostgreSQL/SQLite
            default: break;
        }
    }
    const double x = a.asDouble(), y = b.asDouble();
    switch (op) {
        case BinOp::Add: return Value::Double(x + y);
        case BinOp::Sub: return Value::Double(x - y);
        case BinOp::Mul: return Value::Double(x * y);
        case BinOp::Div:
            if (y == 0.0) throw DbError("Division by zero");
            return Value::Double(x / y);
        default: break;
    }
    throw DbError("internal error: bad arithmetic operator");
}

}  // namespace

// ------------------------------------------------------------------- Scope

Scope Scope::forTable(const TableSchema& schema, const std::string& alias) {
    Scope s;
    s.addSource(schema.name, alias, schema.columns);
    return s;
}

void Scope::addSource(const std::string& table, const std::string& alias, const std::vector<Column>& columns) {
    const std::string qualifier = alias.empty() ? table : alias;
    if (findSource(qualifier))
        throw DbError("Table or alias '" + qualifier +
                      "' is used twice in FROM. Give each copy its own alias, e.g. " + table + " a JOIN " + table + " b");
    Source src{qualifier, table, columns_.size(), columns.size()};
    for (const Column& c : columns) columns_.push_back({c.name, c.type, sources_.size()});
    sources_.push_back(src);
}

const Scope::Source* Scope::findSource(const std::string& qualifier) const {
    for (const Source& s : sources_)
        if (s.qualifier == qualifier) return &s;
    return nullptr;
}

size_t Scope::resolve(const std::string& qualifier, const std::string& column) const {
    if (!qualifier.empty()) {
        const Source* src = findSource(qualifier);
        if (!src) {
            for (const Source& s : sources_)
                if (s.table == qualifier)
                    throw DbError("Unknown table or alias '" + qualifier + "': table '" + s.table + "' has the alias '" +
                                  s.qualifier + "' in this query, so write " + s.qualifier + "." + column);
            throw DbError("Unknown table or alias '" + qualifier + "' in '" + qualifier + "." + column + "'");
        }
        for (size_t i = src->first; i < src->first + src->count; ++i)
            if (columns_[i].name == column) return i;
        throw DbError("Unknown column '" + qualifier + "." + column + "': table '" + src->table + "' has no column '" +
                      column + "'");
    }

    std::vector<size_t> matches;
    for (size_t i = 0; i < columns_.size(); ++i)
        if (columns_[i].name == column) matches.push_back(i);
    if (matches.size() == 1) return matches[0];
    if (matches.empty()) {
        if (sources_.size() == 1)
            throw DbError("Unknown column '" + column + "' in table '" + sources_[0].table + "'");
        throw DbError("Unknown column '" + column + "' (not found in any table of this query)");
    }
    std::string where, example;
    for (size_t i : matches) {
        const std::string& q = sources_[columns_[i].source].qualifier;
        where += (where.empty() ? "" : " and ") + q;
        example += (example.empty() ? "" : " or ") + q + "." + column;
    }
    throw DbError("Column '" + column + "' is ambiguous: it exists in " + where + ". Write " + example);
}

bool Scope::isDuplicateName(const std::string& column) const {
    size_t n = 0;
    for (const Col& c : columns_) n += c.name == column ? 1 : 0;
    return n > 1;
}

std::string Scope::qualifiedName(size_t position) const {
    const Col& c = columns_.at(position);
    return sources_[c.source].qualifier + "." + c.name;
}

// ---------------------------------------------------------------- binding

void bindExpr(Expr& e, const Scope& scope) {
    if (e.kind == ExprKind::Column) e.columnIndex = static_cast<int>(scope.resolve(e.table, e.column));
    if (e.left) bindExpr(*e.left, scope);
    if (e.right) bindExpr(*e.right, scope);
}

void bindExpr(Expr& e, const TableSchema& schema) { bindExpr(e, Scope::forTable(schema)); }

bool containsColumnRef(const Expr& e) {
    if (e.kind == ExprKind::Column) return true;
    return (e.left && containsColumnRef(*e.left)) || (e.right && containsColumnRef(*e.right));
}

Value evalExpr(const Expr& e, const Row& row) {
    switch (e.kind) {
        case ExprKind::Literal: return e.literal;

        case ExprKind::Column:
            if (e.columnIndex < 0 || static_cast<size_t>(e.columnIndex) >= row.size())
                throw DbError("internal error: unbound column '" + e.column + "'");
            return row[static_cast<size_t>(e.columnIndex)];

        case ExprKind::IsNull: {
            const bool null = evalExpr(*e.left, row).isNull();
            return boolValue(e.negated ? !null : null);
        }

        case ExprKind::Unary: {
            Value v = evalExpr(*e.left, row);
            if (e.unop == UnOp::Not) {
                int t = truth(v);
                return t < 0 ? Value::Null() : boolValue(t == 0);
            }
            if (v.isNull()) return v;
            if (v.isInt()) return Value::Int(-v.asInt());
            if (v.isDouble()) return Value::Double(-v.asDouble());
            throw DbError("Unary '-' needs a numeric operand");
        }

        case ExprKind::Binary: {
            if (e.binop == BinOp::And) {
                int l = truth(evalExpr(*e.left, row));
                if (l == 0) return boolValue(false);
                int r = truth(evalExpr(*e.right, row));
                if (r == 0) return boolValue(false);
                return (l < 0 || r < 0) ? Value::Null() : boolValue(true);
            }
            if (e.binop == BinOp::Or) {
                int l = truth(evalExpr(*e.left, row));
                if (l == 1) return boolValue(true);
                int r = truth(evalExpr(*e.right, row));
                if (r == 1) return boolValue(true);
                return (l < 0 || r < 0) ? Value::Null() : boolValue(false);
            }
            Value l = evalExpr(*e.left, row);
            Value r = evalExpr(*e.right, row);
            if (isComparison(e.binop)) {
                if (l.isNull() || r.isNull()) return Value::Null();
                const int c = l.compare(r);
                switch (e.binop) {
                    case BinOp::Eq: return boolValue(c == 0);
                    case BinOp::Ne: return boolValue(c != 0);
                    case BinOp::Lt: return boolValue(c < 0);
                    case BinOp::Le: return boolValue(c <= 0);
                    case BinOp::Gt: return boolValue(c > 0);
                    case BinOp::Ge: return boolValue(c >= 0);
                    default: break;
                }
            }
            return arithmetic(e.binop, l, r);
        }
    }
    return Value::Null();
}

bool isTrue(const Value& v) { return truth(v) == 1; }

}  // namespace minidb
