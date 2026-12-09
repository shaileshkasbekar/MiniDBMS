// Cost-based execution of INNER / CROSS joins.
//
// 1. All ON conditions and WHERE are split into AND-ed predicates (for inner
//    joins ON and WHERE mean the same thing). WHERE parts with subqueries are
//    kept back and checked at the end.
// 2. Predicates on one table are pushed down to it, so its index can be used
//    and fewer rows enter the joins.
// 3. Row counts are estimated (row counts, unique columns, ANALYZE statistics)
//    and, for three or more tables, a greedy join order is chosen: start with
//    the smallest input, then always add the connected table that gives the
//    smallest intermediate result.
// 4. For every step the cheapest algorithm is picked: hash join, index nested
//    loop join, sort-merge join or nested loop join.
//
// Rows always use the column layout of the FROM clause (a NULL-filled row of
// the full width), so the join order never changes column positions.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <unordered_map>

#include "engine/executor.h"
#include "engine/optimizer.h"
#include "storage/record.h"

namespace minidb {

namespace {

using Clock = std::chrono::steady_clock;

void collectAnd(Expr* e, std::vector<Expr*>& out) {
    if (!e) return;
    if (e->kind == ExprKind::Binary && e->binop == BinOp::And) {
        collectAnd(e->left.get(), out);
        collectAnd(e->right.get(), out);
    } else {
        out.push_back(e);
    }
}

void columnsOf(const Expr& e, std::vector<int>& out) {
    if (e.kind == ExprKind::Column && e.outerDepth == 0 && e.columnIndex >= 0) out.push_back(e.columnIndex);
    if (e.kind == ExprKind::Subquery || e.kind == ExprKind::Exists) return;
    if (e.left) columnsOf(*e.left, out);
    if (e.right) columnsOf(*e.right, out);
    for (const ExprPtr& a : e.args) columnsOf(*a, out);
}

void shiftColumns(Expr& e, int delta) {
    if (e.kind == ExprKind::Column && e.outerDepth == 0 && e.columnIndex >= 0) e.columnIndex -= delta;
    if (e.left) shiftColumns(*e.left, delta);
    if (e.right) shiftColumns(*e.right, delta);
    for (ExprPtr& a : e.args) shiftColumns(*a, delta);
}

bool isLocalColumn(const Expr& e) { return e.kind == ExprKind::Column && e.outerDepth == 0 && e.columnIndex >= 0; }

enum class Algo { Start, NestedLoop, Hash, SortMerge, IndexNestedLoop };

const char* algoName(Algo a) {
    switch (a) {
        case Algo::Start: return "start";
        case Algo::NestedLoop: return "nested loop join";
        case Algo::Hash: return "hash join";
        case Algo::SortMerge: return "sort-merge join";
        case Algo::IndexNestedLoop: return "index nested loop join";
    }
    return "?";
}

const char* algoOp(Algo a) {
    switch (a) {
        case Algo::NestedLoop: return "Nested Loop Join";
        case Algo::Hash: return "Hash Join";
        case Algo::SortMerge: return "Merge Join";
        case Algo::IndexNestedLoop: return "Index Nested Loop Join";
        default: return "Scan";
    }
}

std::string fmtRows(double r) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.0f", std::max(0.0, r));
    return buf;
}

double sortCost(double n) { return n * std::log2(std::max(n, 2.0)) * cost::kSortRow; }

}  // namespace

void QueryExecutor::innerJoin(SelectStmt& s, std::vector<FromSource>& srcs, std::vector<ExprPtr>& onExprs, Expr* where,
                              BindContext& bc, const EvalContext* oe, Mode mode, PlanNode& plan,
                              std::vector<Step>& steps, Relation& out) {
    const Scope& scope = out.scope;
    const size_t n = srcs.size();
    if (n > 60) throw DbError("Too many tables in one query (at most 60)");
    const size_t width = scope.width();
    std::vector<size_t> first(n), count(n);
    for (size_t i = 0; i < n; ++i) {
        first[i] = scope.sources()[i].first;
        count[i] = scope.sources()[i].count;
    }
    auto srcOf = [&](int col) -> size_t {
        for (size_t i = 0; i < n; ++i)
            if (static_cast<size_t>(col) >= first[i] && static_cast<size_t>(col) < first[i] + count[i]) return i;
        return 0;
    };
    auto name = [&](size_t i) {
        const Scope::Source& sc = scope.sources()[i];
        return sc.qualifier == sc.table ? sc.table : sc.table + " " + sc.qualifier;
    };
    const JoinStrategy forced = db_.joinStrategy();

    // ---- 1. predicates
    struct Pred {
        Expr* e = nullptr;
        uint64_t mask = 0;
        bool applied = false;
        bool equi = false;  // column = column of two different tables, comparable types
        int a = -1, b = -1;
    };
    std::vector<Pred> preds;
    bool residual = false;
    auto addPred = [&](Expr* e) {
        Pred p;
        p.e = e;
        std::vector<int> cols;
        columnsOf(*e, cols);
        for (int c : cols) p.mask |= uint64_t(1) << srcOf(c);
        if (e->kind == ExprKind::Binary && e->binop == BinOp::Eq && isLocalColumn(*e->left) && isLocalColumn(*e->right)) {
            const int a = e->left->columnIndex, b = e->right->columnIndex;
            const Scope::Col& ca = scope.columns()[static_cast<size_t>(a)];
            const Scope::Col& cb = scope.columns()[static_cast<size_t>(b)];
            const bool comparable =
                ca.typeKnown && cb.typeKnown && ((ca.type == DataType::Text) == (cb.type == DataType::Text));
            if (srcOf(a) != srcOf(b) && comparable) {
                p.equi = true;
                p.a = a;
                p.b = b;
            }
        }
        preds.push_back(p);
    };
    for (ExprPtr& on : onExprs) {
        std::vector<Expr*> parts;
        collectAnd(on.get(), parts);
        for (Expr* p : parts) addPred(p);
    }
    {
        std::vector<Expr*> parts;
        collectAnd(where, parts);
        for (Expr* p : parts) {
            if (containsSubquery(*p)) residual = true;
            else addPred(p);
        }
    }

    // ---- 2. push single-table predicates down
    std::vector<ExprPtr> local(n);
    for (size_t i = 0; i < n; ++i) {
        for (Pred& p : preds) {
            if (p.mask != (uint64_t(1) << i)) continue;
            ExprPtr c = p.e->clone();
            shiftColumns(*c, static_cast<int>(first[i]));
            local[i] = local[i] ? Expr::makeBinary(BinOp::And, std::move(local[i]), std::move(c)) : std::move(c);
            p.applied = true;
        }
    }

    // ---- 3. estimates
    std::vector<RelationEstimate> est(n);
    std::vector<AccessPlan> ap(n);
    std::vector<double> rowsAfter(n), readCost(n);
    for (size_t i = 0; i < n; ++i) {
        if (srcs[i].base) {
            est[i] = db_.estimateFor(*srcs[i].base);
            ap[i] = db_.planFor(*srcs[i].base, local[i].get());
        } else {
            est[i] = estimateRows(srcs[i].derived.rows, count[i]);
        }
        const RelationEstimate& e = est[i];
        const double sel = local[i] ? selectivity(*local[i], [&](int c) -> const ColumnEstimate* {
            return c >= 0 && static_cast<size_t>(c) < e.columns.size() ? &e.columns[static_cast<size_t>(c)] : nullptr;
        }) : 1.0;
        rowsAfter[i] = e.rows * sel;
        if (ap[i].useIndex) rowsAfter[i] = std::min(rowsAfter[i], estimateIndexRows(ap[i], e));
        if (e.rows > 0) rowsAfter[i] = std::max(rowsAfter[i], 1.0);
        readCost[i] = !srcs[i].base ? 0
                      : ap[i].useIndex ? cost::kIndexProbe + estimateIndexRows(ap[i], e) * cost::kRandomRow
                                       : e.rows * cost::kSeqRow;
    }
    const ColumnLookup canonical = [&](int c) -> const ColumnEstimate* {
        const size_t i = srcOf(c);
        const size_t l = static_cast<size_t>(c) - first[i];
        return l < est[i].columns.size() ? &est[i].columns[l] : nullptr;
    };

    // ---- 4. order and algorithms
    struct StepPlan {
        size_t source = 0;
        Algo algo = Algo::Start;
        std::vector<size_t> keys;  // equi predicates used as the join key
        Database::IndexHandle* index = nullptr;  // index nested loop
        int indexKeyPred = -1;
        double estRows = 0, estCost = 0;
    };
    auto newlyReady = [&](uint64_t joined, size_t i, const std::vector<bool>& done) {
        std::vector<size_t> r;
        const uint64_t after = joined | (uint64_t(1) << i);
        for (size_t k = 0; k < preds.size(); ++k)
            if (!done[k] && (preds[k].mask & ~after) == 0) r.push_back(k);
        return r;
    };
    std::vector<bool> planned(preds.size());
    for (size_t k = 0; k < preds.size(); ++k) planned[k] = preds[k].applied;

    auto planStep = [&](uint64_t joined, double cur, size_t i, const std::vector<bool>& done) {
        StepPlan sp;
        sp.source = i;
        const std::vector<size_t> ready = newlyReady(joined, i, done);
        double card = cur * rowsAfter[i];
        for (size_t k : ready) {
            card *= selectivity(*preds[k].e, canonical);
            if (preds[k].equi && (preds[k].mask & joined) && (preds[k].mask & (uint64_t(1) << i))) sp.keys.push_back(k);
        }
        const double R = rowsAfter[i];
        struct Option {
            Algo algo;
            double cost;
        };
        std::vector<Option> options;
        options.push_back({Algo::NestedLoop, readCost[i] + cur * R * cost::kPredicate + card * cost::kOutputRow});
        if (!sp.keys.empty()) {
            const double build = R * cost::kHashBuild * (R > cost::kHashMemoryRows ? 3.0 : 1.0);
            options.push_back({Algo::Hash, readCost[i] + build + cur * cost::kHashProbe + card * cost::kOutputRow});
            options.push_back(
                {Algo::SortMerge, readCost[i] + sortCost(cur) + sortCost(R) + cur + R + card * cost::kOutputRow});
            if (srcs[i].base) {
                for (size_t k : sp.keys) {
                    const Pred& p = preds[k];
                    const int inner = srcOf(p.a) == i ? p.a : p.b;
                    const int other = inner == p.a ? p.b : p.a;
                    if (scope.columns()[static_cast<size_t>(inner)].type != scope.columns()[static_cast<size_t>(other)].type)
                        continue;
                    Database::IndexHandle* ix =
                        db_.singleColumnIndex(*srcs[i].base, static_cast<size_t>(inner) - first[i], false);
                    if (!ix) continue;
                    const ColumnEstimate* ce = canonical(inner);
                    const double perKey = ce && ce->distinct > 0 ? est[i].rows / ce->distinct : est[i].rows * 0.1;
                    const double c = cur * (cost::kIndexProbe + perKey * cost::kRandomRow) + card * cost::kOutputRow;
                    options.push_back({Algo::IndexNestedLoop, c});
                    if (!sp.index || c < 0) {
                        sp.index = ix;
                        sp.indexKeyPred = static_cast<int>(k);
                    }
                    break;
                }
            }
        }
        const Option* best = &options[0];
        for (const Option& o : options)
            if (o.cost < best->cost) best = &o;
        const Algo want = forced == JoinStrategy::Hash ? Algo::Hash
                          : forced == JoinStrategy::SortMerge ? Algo::SortMerge
                          : forced == JoinStrategy::IndexNestedLoop ? Algo::IndexNestedLoop
                          : forced == JoinStrategy::NestedLoop ? Algo::NestedLoop
                                                                : Algo::Start;
        for (const Option& o : options)
            if (o.algo == want) best = &o;
        sp.algo = best->algo;
        sp.estRows = card;
        sp.estCost = best->cost;
        return sp;
    };

    std::vector<StepPlan> order;
    {
        const bool reorder = n >= 3;
        size_t start = 0;
        if (reorder)
            for (size_t i = 1; i < n; ++i)
                if (rowsAfter[i] < rowsAfter[start]) start = i;
        StepPlan sp;
        sp.source = start;
        sp.estRows = rowsAfter[start];
        sp.estCost = readCost[start];
        order.push_back(sp);
        uint64_t joined = uint64_t(1) << start;
        std::vector<bool> done = planned;
        for (size_t k : newlyReady(0, start, done)) done[k] = true;
        double cur = rowsAfter[start];
        while (order.size() < n) {
            std::optional<StepPlan> best;
            bool bestConnected = false;
            for (size_t i = 0; i < n; ++i) {
                if (joined & (uint64_t(1) << i)) continue;
                StepPlan cand = planStep(joined, cur, i, done);
                if (!reorder) {
                    best = cand;
                    break;
                }
                const bool connected = !cand.keys.empty();
                if (!best || (connected && !bestConnected) ||
                    (connected == bestConnected && cand.estRows < best->estRows))
                    best = cand, bestConnected = connected;
            }
            for (size_t k : newlyReady(joined, best->source, done)) done[k] = true;
            joined |= uint64_t(1) << best->source;
            cur = best->estRows;
            order.push_back(*best);
        }
    }

    // ---- describe (EXPLAIN, access path, Studio plan)
    auto joinTypeOf = [&](size_t i) { return i == 0 ? JoinType::Inner : s.joins[i - 1].type; };
    auto scanText = [&](size_t i) {
        if (!srcs[i].base) return srcs[i].kind + " " + name(i);
        if (!ap[i].useIndex) return "FULL TABLE SCAN on " + name(i);
        return describeAccess(ap[i], srcs[i].base->schema);
    };
    bool reordered = false;
    for (size_t k = 0; k < n; ++k) reordered = reordered || order[k].source != k;
    std::string access = name(order[0].source);
    for (size_t k = 1; k < n; ++k)
        access += std::string(" ") + joinTypeName(joinTypeOf(order[k].source)) + " " + name(order[k].source) + " [" +
                  algoName(order[k].algo) + "]";
    if (mode.top) {
        accessPath_ = access;
        for (const StepPlan& sp : order) {
            if (sp.algo == Algo::IndexNestedLoop)
                steps.push_back({"scan", "INDEX LOOKUP on " + name(sp.source) + " using " + sp.index->info.name +
                                             " for each joined row"});
            else
                steps.push_back({"scan", scanText(sp.source)});
        }
        if (reordered) {
            std::string ord;
            for (const StepPlan& sp : order) ord += (ord.empty() ? "" : ", ") + name(sp.source);
            steps.push_back({"join order", ord + " (cost-based; estimated " + fmtRows(order.back().estRows) + " rows)"});
        }
        for (size_t k = 1; k < n; ++k) {
            const StepPlan& sp = order[k];
            const size_t i = sp.source;
            std::string detail = std::string(joinTypeName(joinTypeOf(i))) + " " + name(i) + ": " + algoName(sp.algo);
            if (sp.algo != Algo::NestedLoop && !sp.keys.empty()) {
                std::string on;
                for (size_t key : sp.keys) {
                    if (sp.algo == Algo::IndexNestedLoop && static_cast<int>(key) != sp.indexKeyPred) continue;
                    on += (on.empty() ? "" : " AND ") + scope.qualifiedName(static_cast<size_t>(preds[key].a)) + " = " +
                          scope.qualifiedName(static_cast<size_t>(preds[key].b));
                }
                detail += " on " + on;
            }
            if (i > 0 && s.joins[i - 1].on) detail += ", condition " + exprToString(*s.joins[i - 1].on);
            else if (joinTypeOf(i) == JoinType::Cross && sp.keys.empty()) detail += " (every combination of rows)";
            steps.push_back({"join", detail});
        }
    }

    // ---- 5. execute
    EvalContext ctx;
    ctx.bind = &bc;
    ctx.outer = oe;
    ctx.runner = this;
    auto passes = [&](const Expr* e, const Row& row) {
        ctx.row = &row;
        return isTrue(evalExpr(*e, ctx));
    };
    auto readSource = [&](size_t i) {
        std::vector<Row> rows;
        if (mode.explain) return rows;
        if (srcs[i].base) {
            rowsExamined_ += db_.scanRows(*srcs[i].base, ap[i], [&](RowId, Row& row) {
                if (!local[i] || passes(local[i].get(), row)) rows.push_back(std::move(row));
                return true;
            });
        } else {
            for (Row& r : srcs[i].derived.rows)
                if (!local[i] || passes(local[i].get(), r)) rows.push_back(std::move(r));
        }
        return rows;
    };
    auto place = [&](Row& wide, size_t i, const Row& part) {
        for (size_t c = 0; c < count[i]; ++c) wide[first[i] + c] = part[c];
    };
    auto keyOf = [&](const Row& row, const std::vector<int>& cols, std::string& key) {
        key.clear();
        for (int c : cols) {
            std::string part;
            if (!valueKey(row[static_cast<size_t>(c)], part)) return false;
            key += part;
            key += '\x1f';
        }
        return true;
    };
    std::vector<bool> done(preds.size());
    for (size_t k = 0; k < preds.size(); ++k) done[k] = preds[k].applied;
    auto nodeFor = [&](size_t i) {
        PlanNode node;
        if (!srcs[i].base) {
            node.op = srcs[i].kind == "view" ? "View" : srcs[i].kind == "subquery" ? "Subquery Scan" : "CTE Scan";
            node.detail = name(i);
            if (!srcs[i].plan.op.empty()) node.children.push_back(std::move(srcs[i].plan));
        } else {
            node.op = ap[i].useIndex ? (ap[i].isPointLookup() ? "Index Lookup" : "Index Range Scan") : "Table Scan";
            node.detail = scanText(i);
        }
        node.estRows = rowsAfter[i];
        node.estCost = readCost[i];
        return node;
    };

    const size_t s0 = order[0].source;
    std::vector<Row> cur;
    for (Row& r : readSource(s0)) {
        Row wide(width);
        place(wide, s0, r);
        cur.push_back(std::move(wide));
    }
    PlanNode current = nodeFor(s0);
    if (!mode.explain) current.actualRows = static_cast<int64_t>(cur.size());
    uint64_t joined = uint64_t(1) << s0;
    auto applyReady = [&](std::vector<Row>& rows, const std::vector<size_t>& ready) {
        if (ready.empty() || mode.explain) return;
        std::vector<Row> kept;
        for (Row& r : rows) {
            bool ok = true;
            for (size_t k : ready)
                if (!passes(preds[k].e, r)) {
                    ok = false;
                    break;
                }
            if (ok) kept.push_back(std::move(r));
        }
        rows = std::move(kept);
    };
    {
        std::vector<size_t> ready = newlyReady(0, s0, done);
        for (size_t k : ready) done[k] = true;
        applyReady(cur, ready);
    }

    for (size_t k = 1; k < n; ++k) {
        const StepPlan& sp = order[k];
        const size_t i = sp.source;
        const auto stepStart = Clock::now();
        std::vector<size_t> ready = newlyReady(joined, i, done);
        std::vector<size_t> check;  // predicates still to evaluate on joined rows
        std::vector<int> leftCols, rightCols;  // key columns (canonical); right = columns of source i
        for (size_t key : sp.keys) {
            const Pred& p = preds[key];
            const bool aInNew = srcOf(p.a) == i;
            leftCols.push_back(aInNew ? p.b : p.a);
            rightCols.push_back(aInNew ? p.a : p.b);
        }
        for (size_t key : ready) {
            const bool isKey = std::find(sp.keys.begin(), sp.keys.end(), key) != sp.keys.end();
            const bool structural = (sp.algo == Algo::Hash || sp.algo == Algo::SortMerge) ? isKey
                                    : sp.algo == Algo::IndexNestedLoop ? static_cast<int>(key) == sp.indexKeyPred
                                                                         : false;
            if (!structural) check.push_back(key);
            done[key] = true;
        }
        auto emit = [&](std::vector<Row>& outRows, const Row& left, const Row& part) {
            Row wide = left;
            place(wide, i, part);
            for (size_t key : check)
                if (!passes(preds[key].e, wide)) return;
            outRows.push_back(std::move(wide));
        };

        PlanNode right = nodeFor(i);
        std::vector<Row> next;
        if (!mode.explain) {
            if (sp.algo == Algo::IndexNestedLoop) {
                const Pred& p = preds[static_cast<size_t>(sp.indexKeyPred)];
                const int inner = srcOf(p.a) == i ? p.a : p.b;
                const int other = inner == p.a ? p.b : p.a;
                Database::TableHandle& t = *srcs[i].base;
                std::string buf;
                int64_t fetched = 0;
                for (const Row& left : cur) {
                    const Value& v = left[static_cast<size_t>(other)];
                    if (v.isNull()) continue;
                    Row keyRow(count[i]);
                    keyRow[static_cast<size_t>(inner) - first[i]] = v;
                    for (RowId rid : db_.lookupRows(t, *sp.index, keyRow)) {
                        if (!t.heap->get(rid, buf)) throw DbError("Index '" + sp.index->info.name + "' points to a missing row");
                        Row part = deserializeRow(buf.data(), buf.size(), t.schema.columns);
                        ++rowsExamined_;
                        ++fetched;
                        if (local[i] && !passes(local[i].get(), part)) continue;
                        emit(next, left, part);
                    }
                }
                right.op = "Index Lookup";
                right.detail = "using " + sp.index->info.name + " on " + name(i) + " for each joined row";
                right.actualRows = fetched;
            } else {
                std::vector<Row> rows = readSource(i);
                right.actualRows = static_cast<int64_t>(rows.size());
                std::vector<int> localKeys;
                for (int c : rightCols) localKeys.push_back(c - static_cast<int>(first[i]));
                if (sp.algo == Algo::Hash) {
                    std::unordered_map<std::string, std::vector<size_t>> table;
                    std::string key;
                    for (size_t r = 0; r < rows.size(); ++r)
                        if (keyOf(rows[r], localKeys, key)) table[key].push_back(r);
                    for (const Row& left : cur) {
                        if (!keyOf(left, leftCols, key)) continue;
                        auto it = table.find(key);
                        if (it == table.end()) continue;
                        for (size_t r : it->second) emit(next, left, rows[r]);
                    }
                } else if (sp.algo == Algo::SortMerge) {
                    std::vector<std::pair<std::string, size_t>> l, r;
                    std::string key;
                    for (size_t x = 0; x < cur.size(); ++x)
                        if (keyOf(cur[x], leftCols, key)) l.emplace_back(key, x);
                    for (size_t x = 0; x < rows.size(); ++x)
                        if (keyOf(rows[x], localKeys, key)) r.emplace_back(key, x);
                    std::sort(l.begin(), l.end());
                    std::sort(r.begin(), r.end());
                    size_t a = 0, b = 0;
                    while (a < l.size() && b < r.size()) {
                        if (l[a].first < r[b].first) ++a;
                        else if (r[b].first < l[a].first) ++b;
                        else {
                            size_t bEnd = b;
                            while (bEnd < r.size() && r[bEnd].first == l[a].first) ++bEnd;
                            const std::string k2 = l[a].first;
                            for (; a < l.size() && l[a].first == k2; ++a)
                                for (size_t y = b; y < bEnd; ++y) emit(next, cur[l[a].second], rows[r[y].second]);
                            b = bEnd;
                        }
                    }
                } else {
                    for (const Row& left : cur)
                        for (const Row& part : rows) emit(next, left, part);
                }
            }
        }
        joined |= uint64_t(1) << i;
        cur = std::move(next);

        PlanNode join;
        join.op = algoOp(sp.algo);
        join.detail = std::string(joinTypeName(joinTypeOf(i))) + " " + name(i) +
                      (i > 0 && s.joins[i - 1].on ? " ON " + exprToString(*s.joins[i - 1].on) : "");
        join.estRows = sp.estRows;
        join.estCost = sp.estCost;
        if (!mode.explain) {
            join.actualRows = static_cast<int64_t>(cur.size());
            join.timeMs = std::chrono::duration<double, std::milli>(Clock::now() - stepStart).count();
        }
        join.children.push_back(std::move(current));
        join.children.push_back(std::move(right));
        current = std::move(join);
    }
    plan = std::move(current);

    // WHERE parts with subqueries, checked on the joined rows.
    if (residual && !mode.explain && where) {
        std::vector<Row> kept;
        for (Row& r : cur)
            if (passes(where, r)) kept.push_back(std::move(r));
        cur = std::move(kept);
    }
    out.rows = std::move(cur);
}

}  // namespace minidb
