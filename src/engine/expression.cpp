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

void bindExpr(Expr& e, const TableSchema& schema) {
    if (e.kind == ExprKind::Column) {
        e.columnIndex = schema.findColumn(e.column);
        if (e.columnIndex < 0) throw DbError("Unknown column '" + e.column + "' in table '" + schema.name + "'");
    }
    if (e.left) bindExpr(*e.left, schema);
    if (e.right) bindExpr(*e.right, schema);
}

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
