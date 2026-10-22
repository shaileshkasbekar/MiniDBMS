#include "engine/planner.h"

#include <map>

namespace minidb {

namespace {

struct Range {
    std::optional<KeyBound> lo, hi;
};

void collectConjuncts(const Expr* e, std::vector<const Expr*>& out) {
    if (!e) return;
    if (e->kind == ExprKind::Binary && e->binop == BinOp::And) {
        collectConjuncts(e->left.get(), out);
        collectConjuncts(e->right.get(), out);
    } else {
        out.push_back(e);
    }
}

// Keep the tighter of two lower bounds.
void tightenLo(std::optional<KeyBound>& cur, KeyBound b) {
    if (!cur || b.key > cur->key || (b.key == cur->key && !b.inclusive)) cur = b;
}
void tightenHi(std::optional<KeyBound>& cur, KeyBound b) {
    if (!cur || b.key < cur->key || (b.key == cur->key && !b.inclusive)) cur = b;
}

// "5 < col" is the same as "col > 5".
BinOp flip(BinOp op) {
    switch (op) {
        case BinOp::Lt: return BinOp::Gt;
        case BinOp::Le: return BinOp::Ge;
        case BinOp::Gt: return BinOp::Lt;
        case BinOp::Ge: return BinOp::Le;
        default: return op;
    }
}

}  // namespace

AccessPlan choosePlan(const Expr* where, const std::vector<IndexCandidate>& indexes) {
    AccessPlan best;
    if (!where || indexes.empty()) return best;

    std::vector<const Expr*> conjuncts;
    collectConjuncts(where, conjuncts);

    std::map<int, Range> ranges;  // column index -> combined bounds
    for (const Expr* c : conjuncts) {
        if (c->kind != ExprKind::Binary || !isComparison(c->binop) || c->binop == BinOp::Ne) continue;
        const Expr* col = nullptr;
        const Expr* lit = nullptr;
        BinOp op = c->binop;
        if (c->left->kind == ExprKind::Column && c->right->kind == ExprKind::Literal) {
            col = c->left.get();
            lit = c->right.get();
        } else if (c->right->kind == ExprKind::Column && c->left->kind == ExprKind::Literal) {
            col = c->right.get();
            lit = c->left.get();
            op = flip(op);
        } else {
            continue;
        }
        if (!lit->literal.isInt() || col->columnIndex < 0) continue;

        const int64_t v = lit->literal.asInt();
        Range& r = ranges[col->columnIndex];
        switch (op) {
            case BinOp::Eq:
                tightenLo(r.lo, {v, true});
                tightenHi(r.hi, {v, true});
                break;
            case BinOp::Lt: tightenHi(r.hi, {v, false}); break;
            case BinOp::Le: tightenHi(r.hi, {v, true}); break;
            case BinOp::Gt: tightenLo(r.lo, {v, false}); break;
            case BinOp::Ge: tightenLo(r.lo, {v, true}); break;
            default: break;
        }
    }

    int bestScore = 0;
    for (const IndexCandidate& ix : indexes) {
        auto it = ranges.find(ix.column);
        if (it == ranges.end()) continue;
        const Range& r = it->second;
        const bool eq = r.lo && r.hi && r.lo->key == r.hi->key && r.lo->inclusive && r.hi->inclusive;
        const int score = eq ? (ix.unique ? 4 : 3) : (r.lo && r.hi ? 2 : 1);
        if (score > bestScore) {
            bestScore = score;
            best.useIndex = true;
            best.indexName = ix.name;
            best.column = ix.column;
            best.unique = ix.unique;
            best.lo = r.lo;
            best.hi = r.hi;
        }
    }
    return best;
}

std::string describeAccess(const AccessPlan& plan, const TableSchema& schema) {
    if (!plan.useIndex) return "FULL TABLE SCAN on " + schema.name;
    const std::string& col = schema.columns[static_cast<size_t>(plan.column)].name;
    std::string cond;
    if (plan.isPointLookup()) {
        cond = col + " = " + std::to_string(plan.lo->key);
    } else {
        if (plan.lo) cond += col + (plan.lo->inclusive ? " >= " : " > ") + std::to_string(plan.lo->key);
        if (plan.lo && plan.hi) cond += " AND ";
        if (plan.hi) cond += col + (plan.hi->inclusive ? " <= " : " < ") + std::to_string(plan.hi->key);
    }
    const char* kind = plan.isPointLookup() ? "INDEX LOOKUP" : "INDEX RANGE SCAN";
    return std::string(kind) + " on " + schema.name + " using " + plan.indexName + " (" + cond + ")";
}

}  // namespace minidb
