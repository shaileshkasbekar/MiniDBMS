#include "engine/join.h"

#include <cmath>
#include <cstdio>
#include <unordered_map>

namespace minidb {

namespace {

void collectConjuncts(const Expr* e, std::vector<const Expr*>& out) {
    if (!e) return;
    if (e->kind == ExprKind::Binary && e->binop == BinOp::And) {
        collectConjuncts(e->left.get(), out);
        collectConjuncts(e->right.get(), out);
    } else {
        out.push_back(e);
    }
}

// Hash-table key for a join value. Values that compare equal in SQL get the
// same key: INT 3 and DOUBLE 3.0 are equal. NULL never equals anything, so it
// has no key.
bool hashKey(const Value& v, std::string& key) {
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

Row combine(const Row* left, size_t leftWidth, const Row* right, size_t rightWidth) {
    Row row;
    row.reserve(leftWidth + rightWidth);
    if (left) row.insert(row.end(), left->begin(), left->end());
    else row.resize(leftWidth);  // NULLs for an unmatched right row
    if (right) row.insert(row.end(), right->begin(), right->end());
    else row.resize(leftWidth + rightWidth);  // NULLs for an unmatched left row
    return row;
}

}  // namespace

std::string JoinMethod::describe() const { return hash ? "hash join" : "nested loop join"; }

JoinMethod chooseJoinMethod(const Expr* on, size_t leftWidth, const Scope& scope) {
    JoinMethod m;
    std::vector<const Expr*> parts;
    collectConjuncts(on, parts);
    for (const Expr* p : parts) {
        if (p->kind != ExprKind::Binary || p->binop != BinOp::Eq) continue;
        if (p->left->kind != ExprKind::Column || p->right->kind != ExprKind::Column) continue;
        size_t a = static_cast<size_t>(p->left->columnIndex);
        size_t b = static_cast<size_t>(p->right->columnIndex);
        if (a >= leftWidth && b < leftWidth) std::swap(a, b);
        if (!(a < leftWidth && b >= leftWidth)) continue;  // both sides from the same table
        const bool textA = scope.columns()[a].type == DataType::Text;
        const bool textB = scope.columns()[b].type == DataType::Text;
        if (textA != textB)
            throw DbError("Cannot compare " + scope.qualifiedName(a) + " (" + dataTypeName(scope.columns()[a].type) +
                          ") with " + scope.qualifiedName(b) + " (" + dataTypeName(scope.columns()[b].type) +
                          ") in the ON condition");
        m.hash = true;
        m.leftKey = a;
        m.rightKey = b;
        return m;
    }
    return m;
}

std::vector<Row> joinRows(const std::vector<Row>& left, size_t leftWidth, const std::vector<Row>& right,
                          size_t rightWidth, JoinType type, const Expr* on, const JoinMethod& method) {
    std::vector<Row> out;
    std::vector<char> rightMatched(right.size(), 0);
    const bool keepLeft = type == JoinType::Left || type == JoinType::Full;
    const bool keepRight = type == JoinType::Right || type == JoinType::Full;

    // Tries one (left, right) pair; returns true if it belongs in the result.
    auto tryPair = [&](const Row& l, size_t j) {
        Row row = combine(&l, leftWidth, &right[j], rightWidth);
        if (on && !isTrue(evalExpr(*on, row))) return false;
        out.push_back(std::move(row));
        rightMatched[j] = 1;
        return true;
    };

    if (method.hash) {
        // Build: hash the new (right) table on its key column.
        std::unordered_map<std::string, std::vector<size_t>> buckets;
        std::string key;
        for (size_t j = 0; j < right.size(); ++j)
            if (hashKey(right[j][method.rightKey - leftWidth], key)) buckets[key].push_back(j);
        // Probe: each left row only meets right rows with the same key; the
        // full ON condition is still checked for every candidate pair.
        for (const Row& l : left) {
            bool matched = false;
            if (hashKey(l[method.leftKey], key)) {
                auto it = buckets.find(key);
                if (it != buckets.end())
                    for (size_t j : it->second) matched = tryPair(l, j) || matched;
            }
            if (!matched && keepLeft) out.push_back(combine(&l, leftWidth, nullptr, rightWidth));
        }
    } else {
        for (const Row& l : left) {
            bool matched = false;
            for (size_t j = 0; j < right.size(); ++j) matched = tryPair(l, j) || matched;
            if (!matched && keepLeft) out.push_back(combine(&l, leftWidth, nullptr, rightWidth));
        }
    }

    if (keepRight)
        for (size_t j = 0; j < right.size(); ++j)
            if (!rightMatched[j]) out.push_back(combine(nullptr, leftWidth, &right[j], rightWidth));
    return out;
}

}  // namespace minidb
