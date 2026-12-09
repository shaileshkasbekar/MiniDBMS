#include "engine/expression.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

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
    if (op == BinOp::Concat) return Value::Text(a.toString() + b.toString());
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
            case BinOp::Mod:
                if (y == 0) throw DbError("Division by zero");
                return Value::Int(x % y);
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
        case BinOp::Mod:
            if (y == 0.0) throw DbError("Division by zero");
            return Value::Double(std::fmod(x, y));
        default: break;
    }
    throw DbError("internal error: bad arithmetic operator");
}

bool equalValues(const Value& a, const Value& b) { return a.compare(b) == 0; }

double numberArg(const Value& v, const std::string& fn) {
    if (!v.isNumeric()) throw DbError(fn + "() needs a numeric argument, got " + std::string(v.typeName()));
    return v.asDouble();
}

void needArgs(const Expr& e, size_t lo, size_t hi) {
    if (e.args.size() < lo || e.args.size() > hi) {
        std::string want = lo == hi ? std::to_string(lo) : std::to_string(lo) + " to " + std::to_string(hi);
        throw DbError(e.func + "() takes " + want + " argument(s), got " + std::to_string(e.args.size()));
    }
}

Value castValue(const Value& v, DataType t) {
    if (v.isNull()) return v;
    switch (t) {
        case DataType::Int:
            if (v.isInt()) return v;
            if (v.isDouble()) return Value::Int(static_cast<int64_t>(v.asDouble()));
            try {
                size_t used = 0;
                const std::string& s = v.asText();
                int64_t n = std::stoll(s, &used);
                if (used != s.size()) throw std::invalid_argument("trailing");
                return Value::Int(n);
            } catch (const std::exception&) {
                throw DbError("Cannot convert '" + v.asText() + "' to INT");
            }
        case DataType::Double:
            if (v.isNumeric()) return Value::Double(v.asDouble());
            try {
                size_t used = 0;
                const std::string& s = v.asText();
                double d = std::stod(s, &used);
                if (used != s.size()) throw std::invalid_argument("trailing");
                return Value::Double(d);
            } catch (const std::exception&) {
                throw DbError("Cannot convert '" + v.asText() + "' to DOUBLE");
            }
        case DataType::Text: return Value::Text(v.toString());
    }
    return v;
}

Value callFunction(const Expr& e, const EvalContext& ctx) {
    const std::string& f = e.func;
    if (f == "coalesce" || f == "ifnull") {
        if (f == "ifnull") needArgs(e, 2, 2);
        for (const ExprPtr& a : e.args) {
            Value v = evalExpr(*a, ctx);
            if (!v.isNull()) return v;
        }
        return Value::Null();
    }
    std::vector<Value> a;
    a.reserve(e.args.size());
    for (const ExprPtr& arg : e.args) a.push_back(evalExpr(*arg, ctx));
    if (f == "cast") return castValue(a[0], e.castType);
    if (f == "concat") {
        std::string s;
        for (const Value& v : a)
            if (!v.isNull()) s += v.toString();
        return Value::Text(s);
    }
    if (f == "greatest" || f == "least") {
        Value best;
        for (const Value& v : a)
            if (!v.isNull() && (best.isNull() || (f == "greatest" ? v.compare(best) > 0 : v.compare(best) < 0))) best = v;
        return best;
    }
    if (f == "nullif") {
        needArgs(e, 2, 2);
        if (!a[0].isNull() && !a[1].isNull() && equalValues(a[0], a[1])) return Value::Null();
        return a[0];
    }
    if (f == "typeof") {
        needArgs(e, 1, 1);
        return Value::Text(a[0].typeName());
    }
    // Every remaining function returns NULL for a NULL argument.
    for (const Value& v : a)
        if (v.isNull()) return Value::Null();
    if (f == "upper" || f == "lower") {
        needArgs(e, 1, 1);
        std::string s = a[0].toString();
        for (char& c : s) c = static_cast<char>(f == "upper" ? std::toupper(static_cast<unsigned char>(c))
                                                             : std::tolower(static_cast<unsigned char>(c)));
        return Value::Text(s);
    }
    if (f == "length") {
        needArgs(e, 1, 1);
        return Value::Int(static_cast<int64_t>(a[0].toString().size()));
    }
    if (f == "trim" || f == "ltrim" || f == "rtrim") {
        needArgs(e, 1, 1);
        std::string s = a[0].toString();
        if (f != "rtrim") s.erase(0, s.find_first_not_of(' ') == std::string::npos ? s.size() : s.find_first_not_of(' '));
        if (f != "ltrim") s.erase(s.find_last_not_of(' ') + 1);
        return Value::Text(s);
    }
    if (f == "substr" || f == "substring") {
        needArgs(e, 2, 3);
        const std::string s = a[0].toString();
        int64_t start = static_cast<int64_t>(numberArg(a[1], f));  // 1-based
        int64_t len = a.size() == 3 ? static_cast<int64_t>(numberArg(a[2], f)) : static_cast<int64_t>(s.size());
        if (start < 1) {
            len += start - 1;
            start = 1;
        }
        if (len <= 0 || start > static_cast<int64_t>(s.size())) return Value::Text("");
        return Value::Text(s.substr(static_cast<size_t>(start - 1), static_cast<size_t>(len)));
    }
    if (f == "replace") {
        needArgs(e, 3, 3);
        std::string s = a[0].toString();
        const std::string from = a[1].toString(), to = a[2].toString();
        if (from.empty()) return Value::Text(s);
        for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) s.replace(p, from.size(), to);
        return Value::Text(s);
    }
    if (f == "instr") {
        needArgs(e, 2, 2);
        const size_t p = a[0].toString().find(a[1].toString());
        return Value::Int(p == std::string::npos ? 0 : static_cast<int64_t>(p) + 1);
    }
    if (f == "abs") {
        needArgs(e, 1, 1);
        if (a[0].isInt()) return Value::Int(a[0].asInt() < 0 ? -a[0].asInt() : a[0].asInt());
        return Value::Double(std::fabs(numberArg(a[0], f)));
    }
    if (f == "sign") {
        needArgs(e, 1, 1);
        const double d = numberArg(a[0], f);
        return Value::Int(d > 0 ? 1 : (d < 0 ? -1 : 0));
    }
    if (f == "round") {
        needArgs(e, 1, 2);
        if (a[0].isInt() && a.size() == 1) return a[0];
        const double scale = std::pow(10.0, a.size() == 2 ? numberArg(a[1], f) : 0.0);
        return Value::Double(std::round(numberArg(a[0], f) * scale) / scale);
    }
    if (f == "floor" || f == "ceil" || f == "ceiling") {
        needArgs(e, 1, 1);
        if (a[0].isInt()) return a[0];
        const double d = numberArg(a[0], f);
        return Value::Double(f == "floor" ? std::floor(d) : std::ceil(d));
    }
    if (f == "sqrt") {
        needArgs(e, 1, 1);
        const double d = numberArg(a[0], f);
        if (d < 0) throw DbError("sqrt() of a negative number");
        return Value::Double(std::sqrt(d));
    }
    if (f == "power") {
        needArgs(e, 2, 2);
        return Value::Double(std::pow(numberArg(a[0], f), numberArg(a[1], f)));
    }
    if (f == "mod") {
        needArgs(e, 2, 2);
        return arithmetic(BinOp::Mod, a[0], a[1]);
    }
    throw DbError("Unknown function '" + f + "'");
}

const Row& rowAtDepth(const EvalContext& ctx, int depth) {
    const EvalContext* c = &ctx;
    for (int i = 0; i < depth && c; ++i) c = c->outer;
    if (!c || !c->row) throw DbError("internal error: missing outer row");
    return *c->row;
}

const SubqueryResult& subquery(const Expr& e, const EvalContext& ctx) {
    if (!ctx.runner) throw DbError("Subqueries are not allowed here");
    return ctx.runner->runSubquery(e, ctx);
}

}  // namespace

// ------------------------------------------------------------------- Scope

Scope Scope::forTable(const TableSchema& schema, const std::string& alias) {
    Scope s;
    s.addSource(schema.name, alias, schema.columns);
    return s;
}

void Scope::addSource(const std::string& table, const std::string& alias, const std::vector<Column>& columns) {
    std::vector<Col> cols;
    for (const Column& c : columns) cols.push_back({c.name, c.type, 0, true});
    addSource(table, alias, cols);
}

void Scope::addSource(const std::string& table, const std::string& alias, const std::vector<Col>& columns) {
    const std::string qualifier = alias.empty() ? table : alias;
    if (findSource(qualifier))
        throw DbError("Table or alias '" + qualifier +
                      "' is used twice in FROM. Give each copy its own alias, e.g. " + table + " a JOIN " + table + " b");
    Source src{qualifier, table, columns_.size(), columns.size()};
    for (Col c : columns) {
        c.source = sources_.size();
        columns_.push_back(c);
    }
    sources_.push_back(src);
}

const Scope::Source* Scope::findSource(const std::string& qualifier) const {
    for (const Source& s : sources_)
        if (s.qualifier == qualifier) return &s;
    return nullptr;
}

bool Scope::tryResolve(const std::string& qualifier, const std::string& column, size_t& pos) const {
    if (!qualifier.empty()) {
        const Source* src = findSource(qualifier);
        if (!src) {
            for (const Source& s : sources_)
                if (s.table == qualifier) resolve(qualifier, column);  // throws the alias hint
            return false;
        }
        pos = resolve(qualifier, column);
        return true;
    }
    size_t matches = 0;
    for (size_t i = 0; i < columns_.size(); ++i)
        if (columns_[i].name == column) {
            pos = i;
            ++matches;
        }
    if (matches > 1) resolve(qualifier, column);  // throws "ambiguous"
    return matches == 1;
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

void bindExpr(Expr& e, const BindContext& ctx) {
    if (e.kind == ExprKind::Column) {
        size_t pos = 0;
        if (ctx.scope && ctx.scope->tryResolve(e.table, e.column, pos)) {
            e.columnIndex = static_cast<int>(pos);
            e.outerDepth = 0;
            return;
        }
        int depth = 1;
        for (const BindContext* o = ctx.outer; o; o = o->outer, ++depth) {
            if (o->scope && o->scope->tryResolve(e.table, e.column, pos)) {
                e.columnIndex = static_cast<int>(pos);
                e.outerDepth = depth;
                const BindContext* c = &ctx;
                for (int i = 0; i < depth && c; ++i, c = c->outer) c->usedOuter = true;
                return;
            }
        }
        if (ctx.scope) ctx.scope->resolve(e.table, e.column);  // throws the detailed message
        throw DbError("Unknown column '" + (e.table.empty() ? e.column : e.table + "." + e.column) +
                      "' (this SELECT has no FROM clause)");
    }
    if (e.kind == ExprKind::Subquery || e.kind == ExprKind::Exists) return;  // bound when they run
    if (e.left) bindExpr(*e.left, ctx);
    if (e.right) bindExpr(*e.right, ctx);
    for (ExprPtr& a : e.args) bindExpr(*a, ctx);
    for (ExprPtr& p : e.partitionBy) bindExpr(*p, ctx);
    for (OrderSpec& o : e.windowOrder) bindExpr(*o.expr, ctx);
}

void bindExpr(Expr& e, const Scope& scope) {
    BindContext ctx;
    ctx.scope = &scope;
    bindExpr(e, ctx);
}

void bindExpr(Expr& e, const TableSchema& schema) { bindExpr(e, Scope::forTable(schema)); }

namespace {

template <typename Pred>
bool anyNode(const Expr& e, Pred pred) {
    if (pred(e)) return true;
    if (e.kind == ExprKind::Subquery || e.kind == ExprKind::Exists) return false;
    if (e.left && anyNode(*e.left, pred)) return true;
    if (e.right && anyNode(*e.right, pred)) return true;
    for (const ExprPtr& a : e.args)
        if (anyNode(*a, pred)) return true;
    return false;
}

}  // namespace

bool containsColumnRef(const Expr& e) {
    return anyNode(e, [](const Expr& x) { return x.kind == ExprKind::Column; });
}
bool containsAggregate(const Expr& e) {
    return anyNode(e, [](const Expr& x) { return x.kind == ExprKind::Aggregate; });
}
bool containsWindow(const Expr& e) {
    return anyNode(e, [](const Expr& x) { return x.kind == ExprKind::Window; });
}
bool containsSubquery(const Expr& e) {
    return anyNode(e, [](const Expr& x) {
        return x.kind == ExprKind::Subquery || x.kind == ExprKind::Exists || x.kind == ExprKind::InSubquery;
    });
}

bool sameExpr(const Expr& a, const Expr& b) {
    if (a.kind != b.kind) return false;
    switch (a.kind) {
        case ExprKind::Literal:
            if (a.literal.isNull() || b.literal.isNull()) return a.literal.isNull() && b.literal.isNull();
            return a.literal.typeName() == std::string(b.literal.typeName()) && a.literal == b.literal;
        case ExprKind::Column: return a.columnIndex == b.columnIndex && a.outerDepth == b.outerDepth;
        case ExprKind::Subquery:
        case ExprKind::Exists:
        case ExprKind::InSubquery: return &a == &b;
        default: break;
    }
    if (a.binop != b.binop || a.unop != b.unop || a.negated != b.negated || a.func != b.func || a.star != b.star ||
        a.distinct != b.distinct || a.castType != b.castType || a.hasElse != b.hasElse || a.args.size() != b.args.size() ||
        a.paramIndex != b.paramIndex)
        return false;
    if (!!a.left != !!b.left || (a.left && !sameExpr(*a.left, *b.left))) return false;
    if (!!a.right != !!b.right || (a.right && !sameExpr(*a.right, *b.right))) return false;
    for (size_t i = 0; i < a.args.size(); ++i)
        if (!sameExpr(*a.args[i], *b.args[i])) return false;
    if (a.partitionBy.size() != b.partitionBy.size() || a.windowOrder.size() != b.windowOrder.size()) return false;
    for (size_t i = 0; i < a.partitionBy.size(); ++i)
        if (!sameExpr(*a.partitionBy[i], *b.partitionBy[i])) return false;
    for (size_t i = 0; i < a.windowOrder.size(); ++i)
        if (a.windowOrder[i].desc != b.windowOrder[i].desc || !sameExpr(*a.windowOrder[i].expr, *b.windowOrder[i].expr))
            return false;
    return true;
}

// ------------------------------------------------------------- evaluation

Value evalExpr(const Expr& e, const Row& row) {
    EvalContext ctx;
    ctx.row = &row;
    return evalExpr(e, ctx);
}

Value evalExpr(const Expr& e, const EvalContext& ctx) {
    switch (e.kind) {
        case ExprKind::Literal: return e.literal;

        case ExprKind::Column: {
            const Row& row = e.outerDepth == 0 ? *ctx.row : rowAtDepth(ctx, e.outerDepth);
            if (e.columnIndex < 0 || static_cast<size_t>(e.columnIndex) >= row.size())
                throw DbError("internal error: unbound column '" + e.column + "'");
            return row[static_cast<size_t>(e.columnIndex)];
        }

        case ExprKind::Param:
            throw DbError("Parameter $" + std::to_string(e.paramIndex + 1) +
                          " has no value (run the statement with EXECUTE name (values))");

        case ExprKind::IsNull: {
            const bool null = evalExpr(*e.left, ctx).isNull();
            return boolValue(e.negated ? !null : null);
        }

        case ExprKind::Unary: {
            Value v = evalExpr(*e.left, ctx);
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
                int l = truth(evalExpr(*e.left, ctx));
                if (l == 0) return boolValue(false);
                int r = truth(evalExpr(*e.right, ctx));
                if (r == 0) return boolValue(false);
                return (l < 0 || r < 0) ? Value::Null() : boolValue(true);
            }
            if (e.binop == BinOp::Or) {
                int l = truth(evalExpr(*e.left, ctx));
                if (l == 1) return boolValue(true);
                int r = truth(evalExpr(*e.right, ctx));
                if (r == 1) return boolValue(true);
                return (l < 0 || r < 0) ? Value::Null() : boolValue(false);
            }
            Value l = evalExpr(*e.left, ctx);
            Value r = evalExpr(*e.right, ctx);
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

        case ExprKind::Function: return callFunction(e, ctx);

        case ExprKind::Case: {
            const size_t pairs = (e.args.size() - (e.hasElse ? 1 : 0)) / 2;
            Value operand;
            if (e.left) operand = evalExpr(*e.left, ctx);
            for (size_t i = 0; i < pairs; ++i) {
                Value w = evalExpr(*e.args[2 * i], ctx);
                const bool hit = e.left ? (!operand.isNull() && !w.isNull() && equalValues(operand, w)) : isTrue(w);
                if (hit) return evalExpr(*e.args[2 * i + 1], ctx);
            }
            return e.hasElse ? evalExpr(*e.args.back(), ctx) : Value::Null();
        }

        case ExprKind::Like: {
            Value v = evalExpr(*e.left, ctx), p = evalExpr(*e.right, ctx);
            if (v.isNull() || p.isNull()) return Value::Null();
            if (!p.isText()) throw DbError("LIKE needs a TEXT pattern");
            const bool m = likeMatch(v.toString(), p.asText());
            return boolValue(e.negated ? !m : m);
        }

        case ExprKind::InList: {
            Value v = evalExpr(*e.left, ctx);
            if (v.isNull()) return Value::Null();
            bool sawNull = false;
            for (const ExprPtr& a : e.args) {
                Value x = evalExpr(*a, ctx);
                if (x.isNull()) {
                    sawNull = true;
                } else if (equalValues(v, x)) {
                    return boolValue(!e.negated);
                }
            }
            return sawNull ? Value::Null() : boolValue(e.negated);
        }

        case ExprKind::InSubquery: {
            Value v = evalExpr(*e.left, ctx);
            const SubqueryResult& r = subquery(e, ctx);
            if (r.columns != 1) throw DbError("The subquery after IN must return exactly one column");
            if (v.isNull()) return r.rows.empty() ? boolValue(e.negated) : Value::Null();
            std::string key;
            valueKey(v, key);
            if (r.keys.count(key)) return boolValue(!e.negated);
            return r.hasNull ? Value::Null() : boolValue(e.negated);
        }

        case ExprKind::Exists: {
            const bool any = !subquery(e, ctx).rows.empty();
            return boolValue(e.negated ? !any : any);
        }

        case ExprKind::Subquery: {
            const SubqueryResult& r = subquery(e, ctx);
            if (r.columns != 1) throw DbError("A subquery used as a value must return exactly one column");
            if (r.rows.empty()) return Value::Null();
            if (r.rows.size() > 1)
                throw DbError("A subquery used as a value returned " + std::to_string(r.rows.size()) +
                              " rows (it must return at most one)");
            return r.rows[0][0];
        }

        case ExprKind::Aggregate:
            throw DbError("Aggregate function " + exprLabel(e) + " is not allowed here");
        case ExprKind::Window:
            throw DbError("Window function " + exprLabel(e) + " is only allowed in the SELECT list and ORDER BY");
    }
    return Value::Null();
}

bool isTrue(const Value& v) { return truth(v) == 1; }

bool valueKey(const Value& v, std::string& key) {
    if (v.isNull()) return false;
    if (v.isInt()) {
        key = "n" + std::to_string(v.asInt());
    } else if (v.isDouble()) {
        const double d = v.asDouble();
        if (std::isfinite(d) && d == std::floor(d) && std::fabs(d) < 9.0e18) {
            key = "n" + std::to_string(static_cast<int64_t>(d));
        } else {
            char buf[40];
            std::snprintf(buf, sizeof(buf), "d%.17g", d);
            key = buf;
        }
    } else {
        key = "t" + v.asText();
    }
    return true;
}

std::string rowKey(const Row& row) {
    std::string out, k;
    for (const Value& v : row) {
        if (!valueKey(v, k)) k = "\x01";
        out += std::to_string(k.size()) + ":" + k;
    }
    return out;
}

int compareForSort(const Value& x, const Value& y) {
    if (x.isNull() || y.isNull()) return x.isNull() == y.isNull() ? 0 : (x.isNull() ? -1 : 1);  // NULLs first
    return x.compare(y);
}

bool likeMatch(const std::string& s, const std::string& p) {
    // Iterative matcher with backtracking to the last '%'.
    size_t i = 0, j = 0, star = std::string::npos, mark = 0;
    while (i < s.size()) {
        if (j < p.size() && (p[j] == '_' || p[j] == s[i])) {
            ++i;
            ++j;
        } else if (j < p.size() && p[j] == '%') {
            star = j++;
            mark = i;
        } else if (star != std::string::npos) {
            j = star + 1;
            i = ++mark;
        } else {
            return false;
        }
    }
    while (j < p.size() && p[j] == '%') ++j;
    return j == p.size();
}

}  // namespace minidb
