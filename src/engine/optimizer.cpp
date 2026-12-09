#include "engine/optimizer.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "engine/expression.h"

namespace minidb {

const char* joinStrategyName(JoinStrategy s) {
    switch (s) {
        case JoinStrategy::Auto: return "auto";
        case JoinStrategy::NestedLoop: return "nested loop join";
        case JoinStrategy::Hash: return "hash join";
        case JoinStrategy::SortMerge: return "sort-merge join";
        case JoinStrategy::IndexNestedLoop: return "index nested loop join";
    }
    return "?";
}

RelationEstimate estimateTable(const TableSchema& schema, uint64_t rowCount, const TableStats* stats,
                               const std::vector<bool>& uniqueColumns) {
    RelationEstimate r;
    r.rows = static_cast<double>(rowCount);
    r.analyzed = stats != nullptr;
    r.columns.resize(schema.columns.size());
    for (size_t c = 0; c < schema.columns.size(); ++c) {
        ColumnEstimate& ce = r.columns[c];
        ce.unique = c < uniqueColumns.size() && uniqueColumns[c];
        if (stats) {
            auto it = stats->columns.find(schema.columns[c].name);
            if (it != stats->columns.end()) {
                const ColumnStats& cs = it->second;
                ce.distinct = static_cast<double>(cs.distinct);
                if (stats->rowCount > 0) ce.nullFraction = static_cast<double>(cs.nulls) / static_cast<double>(stats->rowCount);
                if (cs.min.isNumeric() && cs.max.isNumeric()) {
                    ce.hasRange = true;
                    ce.min = cs.min.asDouble();
                    ce.max = cs.max.asDouble();
                }
            }
        }
        if (ce.unique) ce.distinct = std::max(1.0, r.rows);
        if (ce.distinct > r.rows) ce.distinct = std::max(1.0, r.rows);  // statistics older than the table
    }
    return r;
}

RelationEstimate estimateRows(const std::vector<Row>& rows, size_t width) {
    RelationEstimate r;
    r.rows = static_cast<double>(rows.size());
    r.analyzed = true;
    r.columns.resize(width);
    for (size_t c = 0; c < width; ++c) {
        std::unordered_set<std::string> seen;
        size_t nulls = 0;
        ColumnEstimate& ce = r.columns[c];
        for (const Row& row : rows) {
            if (c >= row.size()) continue;
            std::string k;
            if (!valueKey(row[c], k)) {
                ++nulls;
                continue;
            }
            seen.insert(k);
            if (row[c].isNumeric()) {
                const double v = row[c].asDouble();
                if (!ce.hasRange) {
                    ce.hasRange = true;
                    ce.min = ce.max = v;
                } else {
                    ce.min = std::min(ce.min, v);
                    ce.max = std::max(ce.max, v);
                }
            }
        }
        ce.distinct = static_cast<double>(seen.size());
        ce.nullFraction = rows.empty() ? 0 : static_cast<double>(nulls) / static_cast<double>(rows.size());
        ce.unique = !rows.empty() && seen.size() == rows.size();
    }
    return r;
}

namespace {

constexpr double kDefaultEq = 0.1;      // col = constant, nothing known
constexpr double kDefaultRange = 1.0 / 3;
constexpr double kDefaultNull = 0.05;
constexpr double kDefaultLike = 0.1;

bool isLocalColumn(const Expr& e) { return e.kind == ExprKind::Column && e.outerDepth == 0 && e.columnIndex >= 0; }

// No column of this query: literals, parameters, outer references, functions of them.
bool isConstant(const Expr& e) {
    if (e.kind == ExprKind::Column) return e.outerDepth != 0;
    if (e.kind == ExprKind::Subquery || e.kind == ExprKind::Exists || e.kind == ExprKind::InSubquery ||
        e.kind == ExprKind::Aggregate || e.kind == ExprKind::Window)
        return false;
    if (e.left && !isConstant(*e.left)) return false;
    if (e.right && !isConstant(*e.right)) return false;
    for (const ExprPtr& a : e.args)
        if (!isConstant(*a)) return false;
    return true;
}

double eqSelectivity(const ColumnEstimate* c) {
    if (c && c->distinct > 0) return 1.0 / c->distinct;
    return kDefaultEq;
}

BinOp flip(BinOp op) {
    switch (op) {
        case BinOp::Lt: return BinOp::Gt;
        case BinOp::Le: return BinOp::Ge;
        case BinOp::Gt: return BinOp::Lt;
        case BinOp::Ge: return BinOp::Le;
        default: return op;
    }
}

double rangeSelectivity(const ColumnEstimate* c, BinOp op, const Expr& constant) {
    if (!c || !c->hasRange || constant.kind != ExprKind::Literal || !constant.literal.isNumeric()) return kDefaultRange;
    const double v = constant.literal.asDouble();
    const double span = c->max - c->min;
    if (span <= 0) {
        const bool inside = (op == BinOp::Lt) ? c->min < v : (op == BinOp::Le) ? c->min <= v
                          : (op == BinOp::Gt) ? c->min > v : c->min >= v;
        return inside ? 1.0 : 0.0;
    }
    double below = (v - c->min) / span;  // fraction of the range below v
    below = std::clamp(below, 0.0, 1.0);
    const double frac = (op == BinOp::Lt || op == BinOp::Le) ? below : 1.0 - below;
    const double notNull = c->nullFraction >= 0 ? 1.0 - c->nullFraction : 1.0;
    return std::clamp(frac * notNull, 0.0, 1.0);
}

}  // namespace

double selectivity(const Expr& e, const ColumnLookup& lookup) {
    auto col = [&](const Expr& x) -> const ColumnEstimate* { return isLocalColumn(x) ? lookup(x.columnIndex) : nullptr; };
    switch (e.kind) {
        case ExprKind::Literal:
            return isTrue(e.literal) ? 1.0 : 0.0;
        case ExprKind::Unary:
            if (e.unop == UnOp::Not && e.left) return 1.0 - selectivity(*e.left, lookup);
            return 0.5;
        case ExprKind::Binary: {
            if (e.binop == BinOp::And) return selectivity(*e.left, lookup) * selectivity(*e.right, lookup);
            if (e.binop == BinOp::Or) {
                const double a = selectivity(*e.left, lookup), b = selectivity(*e.right, lookup);
                return std::min(1.0, a + b - a * b);
            }
            if (!isComparison(e.binop)) return 0.5;
            const Expr* c = nullptr;
            const Expr* k = nullptr;
            BinOp op = e.binop;
            if (isLocalColumn(*e.left) && isConstant(*e.right)) {
                c = e.left.get();
                k = e.right.get();
            } else if (isLocalColumn(*e.right) && isConstant(*e.left)) {
                c = e.right.get();
                k = e.left.get();
                op = flip(op);
            }
            if (c) {
                const ColumnEstimate* ce = col(*c);
                const double notNull = ce && ce->nullFraction >= 0 ? 1.0 - ce->nullFraction : 1.0;
                if (op == BinOp::Eq) return eqSelectivity(ce) * notNull;
                if (op == BinOp::Ne) return (1.0 - eqSelectivity(ce)) * notNull;
                return rangeSelectivity(ce, op, *k);
            }
            if (isLocalColumn(*e.left) && isLocalColumn(*e.right)) {
                if (op != BinOp::Eq) return op == BinOp::Ne ? 0.9 : kDefaultRange;
                const ColumnEstimate* a = col(*e.left);
                const ColumnEstimate* b = col(*e.right);
                const double da = a && a->distinct > 0 ? a->distinct : -1;
                const double db = b && b->distinct > 0 ? b->distinct : -1;
                const double d = std::max(da, db);
                return d > 0 ? 1.0 / d : kDefaultEq;
            }
            return op == BinOp::Eq ? kDefaultEq : kDefaultRange;
        }
        case ExprKind::IsNull: {
            const ColumnEstimate* ce = e.left ? col(*e.left) : nullptr;
            const double s = ce && ce->nullFraction >= 0 ? ce->nullFraction : kDefaultNull;
            return e.negated ? 1.0 - s : s;
        }
        case ExprKind::InList: {
            const ColumnEstimate* ce = e.left ? col(*e.left) : nullptr;
            const double s = std::min(1.0, static_cast<double>(e.args.size()) * eqSelectivity(ce));
            return e.negated ? 1.0 - s : s;
        }
        case ExprKind::Like:
            return e.negated ? 1.0 - kDefaultLike : kDefaultLike;
        default:
            return 0.5;
    }
}

double estimateIndexRows(const AccessPlan& plan, const RelationEstimate& rel) {
    if (!plan.useIndex) return rel.rows;
    const ColumnEstimate* ce = plan.column >= 0 && static_cast<size_t>(plan.column) < rel.columns.size()
                                   ? &rel.columns[static_cast<size_t>(plan.column)]
                                   : nullptr;
    if (plan.isPointLookup()) {
        if (plan.unique) return std::min(1.0, rel.rows);
        if (plan.hashed) return rel.rows * kDefaultEq;  // several columns: no per-column numbers apply
        return rel.rows * eqSelectivity(ce);
    }
    double frac = 1.0;
    if (ce && ce->hasRange && ce->max > ce->min) {
        const double lo = plan.lo ? std::max(static_cast<double>(plan.lo->key), ce->min) : ce->min;
        const double hi = plan.hi ? std::min(static_cast<double>(plan.hi->key), ce->max) : ce->max;
        frac = hi < lo ? 0.0 : (hi - lo + 1) / (ce->max - ce->min + 1);
    } else {
        frac = plan.lo && plan.hi ? 0.25 : kDefaultRange;
    }
    return rel.rows * std::clamp(frac, 0.0, 1.0);
}

}  // namespace minidb
