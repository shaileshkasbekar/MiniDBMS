#include "engine/executor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

#include "engine/database.h"
#include "engine/join.h"
#include "engine/optimizer.h"
#include "engine/planner.h"
#include "sql/parser.h"

namespace minidb {

namespace {

using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::string upperName(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// Running state of one aggregate (GROUP BY or window).
struct Accumulator {
    const Expr* def = nullptr;
    uint64_t count = 0;
    int64_t isum = 0;
    double dsum = 0;
    bool allInt = true;
    Value best;
    std::unordered_set<std::string> seen;

    explicit Accumulator(const Expr* d) : def(d) {}
    void add(const Value& v) {
        if (def->star) {
            ++count;
            return;
        }
        if (v.isNull()) return;
        if (def->distinct) {
            std::string k;
            valueKey(v, k);
            if (!seen.insert(k).second) return;
        }
        ++count;
        const std::string& f = def->func;
        if (f == "sum" || f == "avg") {
            if (!v.isNumeric()) throw DbError(upperName(f) + "() needs numeric values, got " + v.typeName());
            if (v.isInt()) isum += v.asInt();
            else allInt = false;
            dsum += v.asDouble();
        } else if (f == "min" || f == "max") {
            if (best.isNull() || (f == "min" ? v.compare(best) < 0 : v.compare(best) > 0)) best = v;
        }
    }
    Value result() const {
        const std::string& f = def->func;
        if (f == "count") return Value::Int(static_cast<int64_t>(count));
        if (count == 0) return Value::Null();
        if (f == "sum") return allInt ? Value::Int(isum) : Value::Double(dsum);
        if (f == "avg") return Value::Double(dsum / static_cast<double>(count));
        return best;
    }
};

ExprPtr slotRef(size_t slot, const std::string& label) {
    ExprPtr e = Expr::makeColumn(label);
    e->columnIndex = static_cast<int>(slot);
    return e;
}

// Grouping: rewrites expressions so they read the post-aggregation row
// [group values..., aggregate values...].
struct GroupCtx {
    std::vector<ExprPtr> groupExprs;
    std::vector<ExprPtr> aggs;
    const Scope* scope = nullptr;
};

ExprPtr rewriteGrouped(ExprPtr e, GroupCtx& g) {
    for (size_t i = 0; i < g.groupExprs.size(); ++i)
        if (sameExpr(*e, *g.groupExprs[i])) return slotRef(i, exprLabel(*e));
    switch (e->kind) {
        case ExprKind::Aggregate: {
            for (const ExprPtr& a : e->args)
                if (containsAggregate(*a)) throw DbError("Aggregate functions cannot be nested: " + exprLabel(*e));
            if ((e->func == "sum" || e->func == "avg") && e->args.size() == 1 && e->args[0]->kind == ExprKind::Column &&
                e->args[0]->outerDepth == 0 && g.scope) {
                const Scope::Col& c = g.scope->columns()[static_cast<size_t>(e->args[0]->columnIndex)];
                if (c.type == DataType::Text && c.typeKnown)
                    throw DbError(exprLabel(*e) + " requires a numeric column");
            }
            for (size_t k = 0; k < g.aggs.size(); ++k)
                if (sameExpr(*e, *g.aggs[k])) return slotRef(g.groupExprs.size() + k, exprLabel(*e));
            const std::string label = exprLabel(*e);
            g.aggs.push_back(std::move(e));
            return slotRef(g.groupExprs.size() + g.aggs.size() - 1, label);
        }
        case ExprKind::Column:
            if (e->outerDepth > 0) return e;
            throw DbError("Column '" + (e->table.empty() ? e->column : e->table + "." + e->column) +
                          "' must appear in the GROUP BY clause or be used in an aggregate function");
        case ExprKind::Subquery:
        case ExprKind::Exists: return e;
        default: break;
    }
    if (e->left) e->left = rewriteGrouped(std::move(e->left), g);
    if (e->right) e->right = rewriteGrouped(std::move(e->right), g);
    for (ExprPtr& a : e->args) a = rewriteGrouped(std::move(a), g);
    for (ExprPtr& p : e->partitionBy) p = rewriteGrouped(std::move(p), g);
    for (OrderSpec& o : e->windowOrder) o.expr = rewriteGrouped(std::move(o.expr), g);
    return e;
}

// Replaces window functions by references to the slots where their values
// will be stored.
ExprPtr extractWindows(ExprPtr e, std::vector<ExprPtr>& windows, size_t base) {
    if (e->kind == ExprKind::Window) {
        for (const ExprPtr& a : e->args)
            if (containsWindow(*a)) throw DbError("Window functions cannot be nested");
        for (size_t k = 0; k < windows.size(); ++k)
            if (sameExpr(*e, *windows[k])) return slotRef(base + k, exprLabel(*e));
        const std::string label = exprLabel(*e);
        windows.push_back(std::move(e));
        return slotRef(base + windows.size() - 1, label);
    }
    if (e->kind == ExprKind::Subquery || e->kind == ExprKind::Exists) return e;
    if (e->left) e->left = extractWindows(std::move(e->left), windows, base);
    if (e->right) e->right = extractWindows(std::move(e->right), windows, base);
    for (ExprPtr& a : e->args) a = extractWindows(std::move(a), windows, base);
    return e;
}

int compareKeys(const Row& a, const Row& b, const std::vector<bool>& desc) {
    for (size_t i = 0; i < a.size(); ++i) {
        const int c = compareForSort(a[i], b[i]);
        if (c != 0) return desc[i] ? -c : c;
    }
    return 0;
}

// Computes one window function for every row (rows already hold the slots).
void computeWindow(const Expr& w, size_t slot, std::vector<Row>& rows, const EvalContext& base) {
    EvalContext ctx = base;
    auto eval = [&](const Expr& e, const Row& row) {
        ctx.row = &row;
        return evalExpr(e, ctx);
    };
    // Partition (in order of first appearance), then order each partition.
    std::unordered_map<std::string, size_t> partIndex;
    std::vector<std::vector<size_t>> parts;
    for (size_t i = 0; i < rows.size(); ++i) {
        Row key;
        for (const ExprPtr& p : w.partitionBy) key.push_back(eval(*p, rows[i]));
        auto [it, fresh] = partIndex.emplace(rowKey(key), parts.size());
        if (fresh) parts.emplace_back();
        parts[it->second].push_back(i);
    }
    std::vector<bool> desc;
    for (const OrderSpec& o : w.windowOrder) desc.push_back(o.desc);
    std::vector<Row> orderKey(rows.size());
    for (size_t i = 0; i < rows.size(); ++i)
        for (const OrderSpec& o : w.windowOrder) orderKey[i].push_back(eval(*o.expr, rows[i]));

    const std::string& f = w.func;
    for (std::vector<size_t>& part : parts) {
        std::stable_sort(part.begin(), part.end(),
                         [&](size_t a, size_t b) { return compareKeys(orderKey[a], orderKey[b], desc) < 0; });
        const size_t n = part.size();
        // Peer groups: rows with equal ORDER BY keys.
        std::vector<size_t> peerEnd(n);
        for (size_t k = n; k-- > 0;)
            peerEnd[k] = (k + 1 < n && compareKeys(orderKey[part[k]], orderKey[part[k + 1]], desc) == 0) ? peerEnd[k + 1] : k;

        auto argValue = [&](size_t idx, size_t which) { return eval(*w.args.at(which), rows[part[idx]]); };
        if (f == "row_number" || f == "rank" || f == "dense_rank" || f == "percent_rank" || f == "cume_dist") {
            int64_t rank = 1, dense = 1;
            for (size_t k = 0; k < n; ++k) {
                if (k > 0 && compareKeys(orderKey[part[k]], orderKey[part[k - 1]], desc) != 0) {
                    rank = static_cast<int64_t>(k) + 1;
                    ++dense;
                }
                Value v;
                if (f == "row_number") v = Value::Int(static_cast<int64_t>(k) + 1);
                else if (f == "rank") v = Value::Int(rank);
                else if (f == "dense_rank") v = Value::Int(dense);
                else if (f == "percent_rank") v = Value::Double(n > 1 ? double(rank - 1) / double(n - 1) : 0.0);
                else v = Value::Double(double(peerEnd[k] + 1) / double(n));
                rows[part[k]][slot] = v;
            }
        } else if (f == "ntile") {
            if (w.args.size() != 1) throw DbError("NTILE() takes one argument");
            const Value b = eval(*w.args[0], rows[part[0]]);
            if (!b.isInt() || b.asInt() <= 0) throw DbError("NTILE() needs a positive integer");
            const size_t buckets = static_cast<size_t>(b.asInt());
            const size_t baseSize = n / buckets, extra = n % buckets;
            size_t k = 0;
            for (size_t bucket = 0; bucket < buckets && k < n; ++bucket) {
                const size_t size = baseSize + (bucket < extra ? 1 : 0);
                for (size_t j = 0; j < size; ++j, ++k) rows[part[k]][slot] = Value::Int(static_cast<int64_t>(bucket) + 1);
            }
        } else if (f == "lag" || f == "lead") {
            if (w.args.empty() || w.args.size() > 3) throw DbError(upperName(f) + "() takes 1 to 3 arguments");
            int64_t off = 1;
            if (w.args.size() >= 2) {
                const Value o = eval(*w.args[1], rows[part[0]]);
                if (!o.isInt() || o.asInt() < 0) throw DbError(upperName(f) + "() offset must be a non-negative integer");
                off = o.asInt();
            }
            for (size_t k = 0; k < n; ++k) {
                const int64_t target = static_cast<int64_t>(k) + (f == "lag" ? -off : off);
                if (target >= 0 && target < static_cast<int64_t>(n))
                    rows[part[k]][slot] = argValue(static_cast<size_t>(target), 0);
                else
                    rows[part[k]][slot] = w.args.size() == 3 ? argValue(k, 2) : Value::Null();
            }
        } else if (f == "first_value" || f == "last_value") {
            if (w.args.size() != 1) throw DbError(upperName(f) + "() takes one argument");
            for (size_t k = 0; k < n; ++k) {
                const size_t from = f == "first_value" ? 0 : (w.windowOrder.empty() ? n - 1 : peerEnd[k]);
                rows[part[k]][slot] = argValue(from, 0);
            }
        } else if (isAggregateFunction(f)) {
            // Without ORDER BY: the whole partition. With ORDER BY: from the
            // start of the partition to the last peer of the current row.
            Accumulator acc(&w);
            size_t k = 0;
            if (w.windowOrder.empty()) {
                for (size_t j = 0; j < n; ++j) acc.add(w.star ? Value() : argValue(j, 0));
                for (size_t j = 0; j < n; ++j) rows[part[j]][slot] = acc.result();
            } else {
                while (k < n) {
                    const size_t end = peerEnd[k];
                    for (size_t j = k; j <= end; ++j) acc.add(w.star ? Value() : argValue(j, 0));
                    const Value v = acc.result();
                    for (size_t j = k; j <= end; ++j) rows[part[j]][slot] = v;
                    k = end + 1;
                }
            }
        } else {
            throw DbError("Unknown window function '" + f + "'");
        }
    }
}

std::vector<Scope::Col> inferColumns(const std::vector<std::string>& labels, const std::vector<Row>& rows) {
    std::vector<Scope::Col> cols;
    for (size_t c = 0; c < labels.size(); ++c) {
        Scope::Col col;
        col.name = labels[c];
        col.typeKnown = false;
        for (const Row& r : rows) {
            if (c >= r.size() || r[c].isNull()) continue;
            col.type = r[c].isInt() ? DataType::Int : (r[c].isDouble() ? DataType::Double : DataType::Text);
            col.typeKnown = true;
            break;
        }
        cols.push_back(col);
    }
    return cols;
}

bool referencesTable(const SelectStmt& s, const std::string& name) {
    if (!s.fromSubquery && s.hasFrom && s.table == name) return true;
    for (const JoinClause& j : s.joins)
        if (!j.subquery && j.table == name) return true;
    if (s.fromSubquery && referencesTable(*s.fromSubquery, name)) return true;
    for (const SetOperation& op : s.setOps)
        if (referencesTable(*op.query, name)) return true;
    return false;
}

std::string orderLabel(const OrderItem& o, const std::vector<std::string>& labels) {
    std::string what;
    if (o.position > 0 && static_cast<size_t>(o.position) <= labels.size()) what = labels[o.position - 1];
    else if (!o.column.empty()) what = (o.table.empty() ? "" : o.table + ".") + o.column;
    else what = exprLabel(*o.expr);
    return what + (o.desc ? " DESC" : " ASC");
}

void applyOffsetLimit(std::vector<Row>& rows, const std::optional<int64_t>& offset, const std::optional<int64_t>& limit) {
    if (offset) {
        if (*offset < 0) throw DbError("OFFSET must not be negative");
        const size_t off = std::min(rows.size(), static_cast<size_t>(*offset));
        rows.erase(rows.begin(), rows.begin() + static_cast<std::ptrdiff_t>(off));
    }
    if (limit && rows.size() > static_cast<size_t>(*limit)) rows.resize(static_cast<size_t>(*limit));
}

std::string jsonEscape(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else {
                    o += c;
                }
        }
    }
    return o + "\"";
}

std::string num(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4g", v);
    return buf;
}

}  // namespace

std::string planToJson(const PlanNode& n) {
    std::string j = "{\"op\":" + jsonEscape(n.op) + ",\"detail\":" + jsonEscape(n.detail);
    if (n.estRows >= 0) j += ",\"estRows\":" + num(n.estRows);
    if (n.estCost >= 0) j += ",\"estCost\":" + num(n.estCost);
    if (n.actualRows >= 0) j += ",\"rows\":" + std::to_string(n.actualRows);
    if (n.timeMs >= 0) j += ",\"ms\":" + num(n.timeMs);
    j += ",\"children\":[";
    for (size_t i = 0; i < n.children.size(); ++i) j += (i ? "," : "") + planToJson(n.children[i]);
    return j + "]}";
}

QueryExecutor::QueryExecutor(Database& db) : db_(db) {}

// --------------------------------------------------------------- entry points

QueryResult QueryExecutor::run(SelectStmt& s) {
    if (s.limit && *s.limit < 0) throw DbError("LIMIT must not be negative");
    Mode mode;
    mode.explain = s.explain && !s.analyze;
    mode.top = true;
    const auto start = Clock::now();
    Output out = execQuery(s, nullptr, nullptr, mode);
    const double totalMs = msSince(start);

    QueryResult r;
    r.accessPath = accessPath_;
    r.rowsExamined = rowsExamined_;
    PlanNode root = std::move(out.plan);
    if (s.analyze && root.timeMs < 0) root.timeMs = totalMs;
    r.planJson = planToJson(root);
    if (s.explain) {
        r.columns = {"step", "detail"};
        if (s.analyze) r.columns = {"step", "detail", "rows", "time_ms"};
        for (const Step& st : steps_) {
            Row row{Value::Text(st.step), Value::Text(st.detail)};
            if (s.analyze) {
                row.push_back(st.rows >= 0 ? Value::Int(st.rows) : Value());
                row.push_back(st.ms >= 0 ? Value::Double(std::round(st.ms * 1000) / 1000) : Value());
            }
            r.rows.push_back(std::move(row));
        }
        if (s.analyze)
            r.rows.push_back({Value::Text("total"), Value::Text(std::to_string(rowsExamined_) + " rows examined"),
                              Value::Int(static_cast<int64_t>(out.rows.size())),
                              Value::Double(std::round(totalMs * 1000) / 1000)});
        return r;
    }
    r.columns = std::move(out.labels);
    r.rows = std::move(out.rows);
    return r;
}

std::vector<Row> QueryExecutor::rowsOf(SelectStmt& s, std::vector<std::string>* labels) {
    Mode mode;
    Output out = execQuery(s, nullptr, nullptr, mode);
    if (labels) *labels = out.labels;
    return std::move(out.rows);
}

const SubqueryResult& QueryExecutor::runSubquery(const Expr& e, const EvalContext& ctx) {
    const SelectStmt* key = e.subquery.get();
    auto cached = cache_.find(key);
    if (cached != cache_.end()) return cached->second;
    Mode mode;
    Output out = execQuery(*e.subquery, ctx.bind, &ctx, mode);
    SubqueryResult res;
    res.columns = out.labels.size();
    for (const Row& r : out.rows) {
        if (r.empty()) continue;
        std::string k;
        if (valueKey(r[0], k)) res.keys.insert(k);
        else res.hasNull = true;
    }
    res.rows = std::move(out.rows);
    if (!out.usedOuter) return cache_[key] = std::move(res);
    // Correlated: the result depends on the outer row, so it is recomputed
    // for every row and not cached.
    scratch_.push_back(std::make_unique<SubqueryResult>(std::move(res)));
    if (scratch_.size() > 8) scratch_.erase(scratch_.begin());
    return *scratch_.back();
}

// ------------------------------------------------------------------ queries

QueryExecutor::Output QueryExecutor::execQuery(SelectStmt& s, const BindContext* ob, const EvalContext* oe, Mode mode) {
    if (++depth_ > 48) {
        --depth_;
        throw DbError("Query nesting is too deep (a view or WITH query may refer to itself)");
    }
    struct DepthGuard {
        int& d;
        ~DepthGuard() { --d; }
    } guard{depth_};

    bool pushed = false;
    if (!s.ctes.empty()) {
        std::map<std::string, CteEntry> frame;
        for (const CommonTableExpr& c : s.ctes) {
            if (frame.count(c.name)) throw DbError("WITH query name '" + c.name + "' is used twice");
            CteEntry entry;
            entry.def = &c;
            entry.recursive = s.recursive && referencesTable(*c.query, c.name);
            frame[c.name] = std::move(entry);
        }
        cteFrames_.push_back(std::move(frame));
        pushed = true;
    }
    struct FrameGuard {
        std::vector<std::map<std::string, CteEntry>>& frames;
        bool active;
        ~FrameGuard() {
            if (active) frames.pop_back();
        }
    } frameGuard{cteFrames_, pushed};

    if (s.setOps.empty()) return execCore(s, ob, oe, mode, true);

    // UNION / INTERSECT / EXCEPT: combine the parts, then sort and limit.
    Output result = execCore(s, ob, oe, mode, false);
    PlanNode setNode;
    setNode.op = "Set Operation";
    setNode.children.push_back(std::move(result.plan));
    Mode partMode = mode;
    partMode.top = false;
    for (const SetOperation& op : s.setOps) {
        Output part = execCore(*op.query, ob, oe, partMode, false);
        if (part.labels.size() != result.labels.size())
            throw DbError("Each SELECT of a " + std::string(op.type == SetOpType::Union ? "UNION" : op.type == SetOpType::Intersect ? "INTERSECT" : "EXCEPT") +
                          " must have the same number of columns (" + std::to_string(result.labels.size()) + " vs " +
                          std::to_string(part.labels.size()) + ")");
        result.usedOuter = result.usedOuter || part.usedOuter;
        const char* name = op.type == SetOpType::Union ? "UNION" : op.type == SetOpType::Intersect ? "INTERSECT" : "EXCEPT";
        setNode.detail += (setNode.detail.empty() ? "" : ", ") + std::string(name) + (op.all ? " ALL" : "");
        if (mode.top) steps_.push_back({"set", std::string(name) + (op.all ? " ALL" : "") + " with another SELECT"});
        if (!mode.explain) result.rows = setOperation(op, std::move(result.rows), std::move(part.rows));
        setNode.children.push_back(std::move(part.plan));
    }
    setNode.actualRows = mode.explain ? -1 : static_cast<int64_t>(result.rows.size());

    // ORDER BY of a set operation can only name output columns.
    std::vector<std::pair<size_t, bool>> order;
    for (const OrderItem& o : s.orderBy) {
        size_t idx = result.labels.size();
        if (o.position > 0) {
            idx = static_cast<size_t>(o.position - 1);
        } else if (o.expr->kind == ExprKind::Column) {
            const std::string name = o.table.empty() ? o.column : o.table + "." + o.column;
            for (size_t i = 0; i < result.labels.size(); ++i)
                if (result.labels[i] == name || result.labels[i] == o.column) {
                    idx = i;
                    break;
                }
        }
        if (idx >= result.labels.size())
            throw DbError("ORDER BY of a UNION / INTERSECT / EXCEPT must use an output column name or position");
        order.emplace_back(idx, o.desc);
    }
    if (!order.empty()) {
        std::string d;
        for (const OrderItem& o : s.orderBy) d += (d.empty() ? "" : ", ") + orderLabel(o, result.labels);
        if (mode.top) steps_.push_back({"sort", d});
        std::stable_sort(result.rows.begin(), result.rows.end(), [&](const Row& a, const Row& b) {
            for (const auto& [i, desc] : order) {
                const int c = compareForSort(a[i], b[i]);
                if (c != 0) return desc ? c > 0 : c < 0;
            }
            return false;
        });
    }
    if (mode.top && s.offset) steps_.push_back({"offset", std::to_string(*s.offset)});
    if (mode.top && s.limit) steps_.push_back({"limit", std::to_string(*s.limit)});
    applyOffsetLimit(result.rows, s.offset, s.limit);
    result.plan = std::move(setNode);
    return result;
}

std::vector<Row> QueryExecutor::setOperation(const SetOperation& op, std::vector<Row> left, std::vector<Row> right) {
    std::vector<Row> out;
    if (op.type == SetOpType::Union) {
        if (op.all) {
            out = std::move(left);
            for (Row& r : right) out.push_back(std::move(r));
            return out;
        }
        std::unordered_set<std::string> seen;
        for (std::vector<Row>* side : {&left, &right})
            for (Row& r : *side)
                if (seen.insert(rowKey(r)).second) out.push_back(std::move(r));
        return out;
    }
    // INTERSECT / EXCEPT, with multiset semantics for ALL.
    std::unordered_map<std::string, int64_t> rightCount;
    for (const Row& r : right) ++rightCount[rowKey(r)];
    std::unordered_set<std::string> emitted;
    for (Row& r : left) {
        const std::string k = rowKey(r);
        auto it = rightCount.find(k);
        const bool inRight = it != rightCount.end() && it->second > 0;
        if (op.type == SetOpType::Intersect) {
            if (!inRight) continue;
            if (op.all) --it->second;
            else if (!emitted.insert(k).second) continue;
        } else {  // EXCEPT
            if (inRight) {
                if (op.all) --it->second;
                continue;
            }
            if (!op.all && !emitted.insert(k).second) continue;
        }
        out.push_back(std::move(r));
    }
    return out;
}

QueryExecutor::CteEntry* QueryExecutor::findCte(const std::string& name) {
    for (auto it = cteFrames_.rbegin(); it != cteFrames_.rend(); ++it) {
        auto f = it->find(name);
        if (f != it->end()) return &f->second;
    }
    return nullptr;
}

QueryExecutor::Relation QueryExecutor::materializeCte(CteEntry& c, Mode mode) {
    if (c.materialized) return c.rel;
    if (c.inProgress && !c.recursive)
        throw DbError("WITH query '" + c.def->name + "' refers to itself; write WITH RECURSIVE");
    SelectStmt& q = *c.def->query;
    Mode sub = mode;
    sub.top = false;
    auto finish = [&](std::vector<std::string> labels, std::vector<Row> rows) {
        if (!c.def->columns.empty()) {
            if (c.def->columns.size() != labels.size())
                throw DbError("WITH query '" + c.def->name + "' names " + std::to_string(c.def->columns.size()) +
                              " columns but returns " + std::to_string(labels.size()));
            labels = c.def->columns;
        }
        Relation rel;
        rel.scope.addSource(c.def->name, "", inferColumns(labels, rows));
        rel.rows = std::move(rows);
        return rel;
    };
    c.inProgress = true;
    if (!c.recursive) {
        Output o = execQuery(q, nullptr, nullptr, sub);
        c.rel = finish(o.labels, std::move(o.rows));
        c.inProgress = false;
        c.materialized = !mode.explain;
        return c.rel;
    }
    // WITH RECURSIVE: anchor part(s) first, then repeat the recursive part(s)
    // on the rows produced by the previous round until no new rows appear.
    if (q.setOps.empty()) throw DbError("WITH RECURSIVE query '" + c.def->name + "' needs the form anchor UNION [ALL] recursive part");
    const bool distinctUnion = !q.setOps.back().all;
    Output anchor = execCore(q, nullptr, nullptr, sub, false);
    std::vector<Row> all = std::move(anchor.rows);
    std::unordered_set<std::string> seen;
    if (distinctUnion) {
        std::vector<Row> unique;
        for (Row& r : all)
            if (seen.insert(rowKey(r)).second) unique.push_back(std::move(r));
        all = std::move(unique);
    }
    c.rel = finish(anchor.labels, {});
    // Types come from the anchor's rows.
    Scope typed;
    typed.addSource(c.def->name, "", inferColumns(c.def->columns.empty() ? anchor.labels : c.def->columns, all));
    c.rel.scope = typed;
    if (mode.explain) {
        c.inProgress = false;
        return c.rel;
    }
    std::vector<Row> working = all;
    for (int round = 0; !working.empty(); ++round) {
        if (round >= 10000) throw DbError("WITH RECURSIVE query '" + c.def->name + "' did not finish after 10000 rounds");
        c.working = &working;
        cache_.clear();  // subqueries may read the working table
        std::vector<Row> fresh;
        for (const SetOperation& op : q.setOps) {
            Output part = execCore(*op.query, nullptr, nullptr, sub, false);
            if (part.labels.size() != anchor.labels.size())
                throw DbError("The parts of WITH RECURSIVE query '" + c.def->name + "' return different numbers of columns");
            for (Row& r : part.rows)
                if (!distinctUnion || seen.insert(rowKey(r)).second) fresh.push_back(std::move(r));
        }
        c.working = nullptr;
        for (const Row& r : fresh) all.push_back(r);
        if (all.size() > 1000000) throw DbError("WITH RECURSIVE query '" + c.def->name + "' produced over 1,000,000 rows");
        working = std::move(fresh);
    }
    c.rel.rows = std::move(all);
    c.inProgress = false;
    c.materialized = true;
    cache_.clear();
    return c.rel;
}

QueryExecutor::Relation QueryExecutor::sourceRelation(const std::string& name, const std::shared_ptr<SelectStmt>& subquery,
                                                      const BindContext* ob, const EvalContext* oe, Mode mode,
                                                      PlanNode& plan, std::string& kind) {
    Mode sub = mode;
    sub.top = false;
    Relation rel;
    auto fromOutput = [&](Output o, const std::string& n) {
        rel.scope.addSource(n, "", inferColumns(o.labels, o.rows));
        rel.rows = std::move(o.rows);
        rel.usedOuter = o.usedOuter;
        plan = std::move(o.plan);
    };
    if (subquery) {
        kind = "subquery";
        fromOutput(execQuery(*subquery, ob, oe, sub), name);
        return rel;
    }
    if (CteEntry* c = findCte(name)) {
        kind = "WITH query";
        if (c->inProgress && c->recursive && c->working) {
            kind = "WITH RECURSIVE step";
            rel.scope = c->rel.scope;
            rel.rows = *c->working;
            return rel;
        }
        if (c->inProgress && c->recursive)  // anchor or explain: no rows yet
            throw DbError("The anchor part of WITH RECURSIVE query '" + name + "' must not refer to '" + name + "'");
        return materializeCte(*c, mode);
    }
    auto view = db_.catalog_.views.find(name);
    if (view != db_.catalog_.views.end()) {
        kind = "view";
        std::vector<Statement> stmts = parseSql(view->second);
        if (stmts.size() != 1 || !std::holds_alternative<SelectStmt>(stmts[0]))
            throw DbError("View '" + name + "' has an invalid definition");
        // A view's statement is self-contained: it never sees the outer query.
        auto stmt = std::make_shared<SelectStmt>(std::move(std::get<SelectStmt>(stmts[0])));
        viewStmts_.push_back(stmt);
        fromOutput(execQuery(*stmt, nullptr, nullptr, sub), name);
        return rel;
    }
    kind = "table";
    return rel;
}

// FROM + JOIN + WHERE. Returns the matching rows of the combined relation.
QueryExecutor::Relation QueryExecutor::buildFrom(SelectStmt& s, const BindContext* ob, const EvalContext* oe, Mode mode,
                                                 PlanNode& plan, Expr* where, std::optional<size_t> stopAfter,
                                                 std::vector<Step>& steps) {
    Relation out;
    BindContext bc;
    bc.outer = ob;
    auto filterRows = [&](std::vector<Row>& rows) {
        if (!where) return;
        std::vector<Row> kept;
        EvalContext ctx;
        ctx.bind = &bc;
        ctx.outer = oe;
        ctx.runner = this;
        for (Row& r : rows) {
            ctx.row = &r;
            if (isTrue(evalExpr(*where, ctx))) kept.push_back(std::move(r));
        }
        rows = std::move(kept);
    };
    auto checkWhere = [&]() {
        if (!where) return;
        if (containsAggregate(*where))
            throw DbError("Aggregate functions are not allowed in WHERE (use HAVING after GROUP BY)");
        if (containsWindow(*where)) throw DbError("Window functions are not allowed in WHERE");
    };

    if (!s.hasFrom) {
        bc.scope = &out.scope;
        if (where) bindExpr(*where, bc);
        checkWhere();
        out.rows.push_back(Row{});
        filterRows(out.rows);
        plan.op = "Result";
        plan.detail = "one row, no table";
        out.usedOuter = bc.usedOuter;
        return out;
    }

    // 1. The sources in FROM order: base tables, views, WITH queries, subqueries.
    using Src = FromSource;
    std::vector<Src> srcs(1 + s.joins.size());
    srcs[0].table = s.table;
    srcs[0].alias = s.alias;
    for (size_t k = 0; k < s.joins.size(); ++k) {
        srcs[k + 1].table = s.joins[k].table;
        srcs[k + 1].alias = s.joins[k].alias;
    }
    for (size_t i = 0; i < srcs.size(); ++i) {
        const std::shared_ptr<SelectStmt>& sq = i == 0 ? s.fromSubquery : s.joins[i - 1].subquery;
        Src& src = srcs[i];
        src.derived = sourceRelation(src.table, sq, ob, oe, mode, src.plan, src.kind);
        if (src.kind == "table") src.base = &db_.table(src.table);
        if (sq) src.alias.clear();  // "(SELECT ...) AS x": x is already the name
    }
    Scope& scope = out.scope;
    for (Src& src : srcs) {
        if (src.base) scope.addSource(src.base->schema.name, src.alias, src.base->schema.columns);
        else scope.addSource(src.table, src.alias, src.derived.scope.columns());
    }
    bc.scope = &scope;
    auto sourceName = [&](size_t i) {
        const Scope::Source& sc = scope.sources()[i];
        return sc.qualifier == sc.table ? sc.table : sc.table + " " + sc.qualifier;
    };

    // 2. One table: let the planner pick an index for WHERE.
    if (srcs.size() == 1) {
        if (where) bindExpr(*where, bc);
        checkWhere();
        Src& src = srcs[0];
        if (src.base) {
            const AccessPlan ap = db_.planFor(*src.base, where);
            const std::string access = describeAccess(ap, src.base->schema);
            if (mode.top) {
                accessPath_ = access;
                steps.push_back({"access", access});
            }
            plan.op = ap.useIndex ? (ap.isPointLookup() ? "Index Lookup" : "Index Range Scan") : "Table Scan";
            plan.detail = access;
            if (!mode.explain && !(stopAfter && *stopAfter == 0)) {
                EvalContext ctx;
                ctx.bind = &bc;
                ctx.outer = oe;
                ctx.runner = this;
                const uint64_t examined = db_.scanRows(*src.base, ap, [&](RowId, Row& row) {
                    ctx.row = &row;
                    if (where && !isTrue(evalExpr(*where, ctx))) return true;
                    out.rows.push_back(std::move(row));
                    return !(stopAfter && out.rows.size() >= *stopAfter);
                });
                rowsExamined_ += examined;
                plan.actualRows = static_cast<int64_t>(out.rows.size());
            }
        } else {
            const std::string access = src.kind + " " + sourceName(0);
            if (mode.top) {
                accessPath_ = access;
                steps.push_back({"access", access});
            }
            plan.op = src.kind == "view" ? "View" : src.kind == "subquery" ? "Subquery Scan" : "CTE Scan";
            plan.detail = sourceName(0);
            if (!src.plan.op.empty()) plan.children.push_back(std::move(src.plan));
            out.rows = std::move(src.derived.rows);
            filterRows(out.rows);
            plan.actualRows = mode.explain ? -1 : static_cast<int64_t>(out.rows.size());
        }
        out.usedOuter = bc.usedOuter || src.derived.usedOuter;
        return out;
    }

    // 3. Joins, left to right. Each ON condition may use the tables joined so
    //    far plus the new one (standard SQL), never a table joined later.
    std::vector<JoinMethod> methods;
    Scope prefix;
    auto addToPrefix = [&](size_t i) {
        if (srcs[i].base) prefix.addSource(srcs[i].base->schema.name, srcs[i].alias, srcs[i].base->schema.columns);
        else prefix.addSource(srcs[i].table, srcs[i].alias, srcs[i].derived.scope.columns());
    };
    addToPrefix(0);
    std::vector<ExprPtr> onExprs;
    bool onUsedOuter = false;
    for (size_t k = 0; k < s.joins.size(); ++k) {
        const size_t leftWidth = prefix.width();
        addToPrefix(k + 1);
        JoinClause& j = s.joins[k];
        if (!j.on) {
            methods.push_back(JoinMethod{});
            onExprs.push_back(nullptr);
            continue;
        }
        ExprPtr on = j.on->clone();
        BindContext pc;
        pc.scope = &prefix;
        pc.outer = ob;
        try {
            bindExpr(*on, pc);
        } catch (const DbError&) {
            ExprPtr probe = j.on->clone();
            bool usesLaterTable = true;
            try {
                bindExpr(*probe, bc);
            } catch (const DbError&) {
                usesLaterTable = false;
            }
            if (usesLaterTable)
                throw DbError(std::string("The ON condition of ") + joinTypeName(j.type) + " " + sourceName(k + 1) +
                              " uses a table that is joined later; ON may only use tables listed before it");
            throw;
        }
        onUsedOuter = onUsedOuter || pc.usedOuter;
        if (containsSubquery(*on)) throw DbError("Subqueries are not supported in JOIN ... ON (move them to WHERE)");
        if (containsAggregate(*on)) throw DbError("Aggregate functions are not allowed in JOIN ... ON");
        methods.push_back(chooseJoinMethod(on.get(), leftWidth, prefix));
        onExprs.push_back(std::move(on));
    }
    if (where) bindExpr(*where, bc);
    checkWhere();

    // INNER and CROSS joins only: the optimizer may reorder them and pick the
    // algorithm. Outer joins keep the written order (it changes the result).
    bool allInner = true;
    for (const JoinClause& j : s.joins) allInner = allInner && (j.type == JoinType::Inner || j.type == JoinType::Cross);
    if (allInner) {
        innerJoin(s, srcs, onExprs, where, bc, oe, mode, plan, steps, out);
        out.usedOuter = bc.usedOuter || onUsedOuter;
        for (const Src& src : srcs) out.usedOuter = out.usedOuter || src.derived.usedOuter;
        return out;
    }

    std::string access = sourceName(0);
    for (size_t k = 0; k < s.joins.size(); ++k)
        access += std::string(" ") + joinTypeName(s.joins[k].type) + " " + sourceName(k + 1) + " [" +
                  methods[k].describe() + "]";
    if (mode.top) {
        accessPath_ = access;
        for (size_t i = 0; i < srcs.size(); ++i)
            steps.push_back({"scan", srcs[i].base ? "FULL TABLE SCAN on " + sourceName(i) : srcs[i].kind + " " + sourceName(i)});
        for (size_t k = 0; k < s.joins.size(); ++k) {
            std::string detail = std::string(joinTypeName(s.joins[k].type)) + " " + sourceName(k + 1) + ": " + methods[k].describe();
            if (methods[k].hash)
                detail += " on " + scope.qualifiedName(methods[k].leftKey) + " = " + scope.qualifiedName(methods[k].rightKey);
            detail += onExprs[k] ? ", condition " + exprToString(*s.joins[k].on) : " (every combination of rows)";
            steps.push_back({"join", detail});
        }
    }

    // Read each source (a self join reads its table twice) and join.
    auto readSource = [&](Src& src, PlanNode& node) {
        if (!src.base) {
            node.op = src.kind == "view" ? "View" : src.kind == "subquery" ? "Subquery Scan" : "CTE Scan";
            node.detail = src.table;
            if (!src.plan.op.empty()) node.children.push_back(std::move(src.plan));
            node.actualRows = mode.explain ? -1 : static_cast<int64_t>(src.derived.rows.size());
            return std::move(src.derived.rows);
        }
        node.op = "Table Scan";
        node.detail = "FULL TABLE SCAN on " + src.base->schema.name;
        std::vector<Row> rows;
        if (mode.explain) return rows;
        rowsExamined_ += db_.scanRows(*src.base, AccessPlan{}, [&](RowId, Row& row) {
            rows.push_back(std::move(row));
            return true;
        });
        node.actualRows = static_cast<int64_t>(rows.size());
        return rows;
    };
    PlanNode current;
    std::vector<Row> rows = readSource(srcs[0], current);
    size_t width = scope.sources()[0].count;
    for (size_t k = 0; k < s.joins.size(); ++k) {
        PlanNode rightNode;
        std::vector<Row> right = readSource(srcs[k + 1], rightNode);
        const size_t rightWidth = scope.sources()[k + 1].count;
        if (!mode.explain)
            rows = joinRows(rows, width, right, rightWidth, s.joins[k].type, onExprs[k].get(), methods[k]);
        width += rightWidth;
        PlanNode join;
        join.op = methods[k].hash ? "Hash Join" : "Nested Loop Join";
        join.detail = std::string(joinTypeName(s.joins[k].type)) + " " + sourceName(k + 1) +
                      (onExprs[k] ? " ON " + exprToString(*s.joins[k].on) : "");
        join.actualRows = mode.explain ? -1 : static_cast<int64_t>(rows.size());
        join.children.push_back(std::move(current));
        join.children.push_back(std::move(rightNode));
        current = std::move(join);
    }
    plan = std::move(current);
    // WHERE runs after the joins, so it also sees the NULLs of outer joins.
    if (!mode.explain) filterRows(rows);
    out.rows = std::move(rows);
    out.usedOuter = bc.usedOuter || onUsedOuter;
    for (const Src& src : srcs) out.usedOuter = out.usedOuter || src.derived.usedOuter;
    return out;
}

QueryExecutor::Output QueryExecutor::execCore(SelectStmt& s, const BindContext* ob, const EvalContext* oe, Mode mode,
                                              bool applyOrder) {
    if (applyOrder && s.limit && *s.limit < 0) throw DbError("LIMIT must not be negative");
    std::vector<Step> steps;
    auto stage = Clock::now();
    auto record = [&](const std::string& step, const std::string& detail, int64_t rows) {
        steps.push_back({step, detail, mode.explain ? -1 : rows, mode.explain ? -1 : msSince(stage)});
        stage = Clock::now();
    };

    bool anyAggregate = s.having != nullptr;
    bool anyWindow = false;
    for (const SelectItem& it : s.items)
        if (it.expr) {
            anyAggregate = anyAggregate || containsAggregate(*it.expr);
            anyWindow = anyWindow || containsWindow(*it.expr);
        }
    for (const OrderItem& o : s.orderBy) {
        anyAggregate = anyAggregate || containsAggregate(*o.expr);
        anyWindow = anyWindow || containsWindow(*o.expr);
    }
    const bool grouped = !s.groupBy.empty() || anyAggregate;
    std::optional<size_t> stopAfter;
    if (applyOrder && s.limit && s.orderBy.empty() && !grouped && !anyWindow && !s.distinct)
        stopAfter = static_cast<size_t>(*s.limit + (s.offset ? std::max<int64_t>(*s.offset, 0) : 0));

    // 1. FROM, JOIN and WHERE.
    ExprPtr where = s.where ? s.where->clone() : nullptr;
    PlanNode plan;
    Relation from = buildFrom(s, ob, oe, mode, plan, where.get(), stopAfter, steps);
    stage = Clock::now();
    const Scope& scope = from.scope;
    std::vector<Row> rows = std::move(from.rows);
    if (where) {
        steps.push_back({"filter", exprToString(*where), mode.explain ? -1 : static_cast<int64_t>(rows.size()), -1});
        PlanNode f;
        f.op = "Filter";
        f.detail = exprToString(*where);
        f.actualRows = mode.explain ? -1 : static_cast<int64_t>(rows.size());
        f.children.push_back(std::move(plan));
        plan = std::move(f);
    }
    BindContext bc;
    bc.scope = &scope;
    bc.outer = ob;

    // 2. The select list (* expands to columns).
    std::vector<ExprPtr> items;
    std::vector<std::string> labels;
    std::vector<size_t> itemFirstOut;  // select item -> its first output column
    const bool joinQuery = scope.sources().size() > 1;
    for (const SelectItem& item : s.items) {
        itemFirstOut.push_back(items.size());
        if (!item.expr) {
            size_t first = 0, count = scope.width();
            if (!item.table.empty()) {
                const Scope::Source* src = scope.findSource(item.table);
                if (!src) throw DbError("Unknown table or alias '" + item.table + "' in " + item.table + ".*");
                first = src->first;
                count = src->count;
            }
            for (size_t c = first; c < first + count; ++c) {
                const std::string& name = scope.columns()[c].name;
                ExprPtr e = Expr::makeColumn(name, scope.sources()[scope.columns()[c].source].qualifier);
                e->columnIndex = static_cast<int>(c);
                items.push_back(std::move(e));
                labels.push_back(joinQuery && scope.isDuplicateName(name) ? scope.qualifiedName(c) : name);
            }
            continue;
        }
        ExprPtr e = item.expr->clone();
        bindExpr(*e, bc);
        items.push_back(std::move(e));
        labels.push_back(item.label());
    }

    // 3. ORDER BY targets: an output column (alias or position) or an expression.
    struct OrderTarget {
        int outIndex = -1;
        ExprPtr expr;
        bool desc = false;
    };
    std::vector<OrderTarget> order;
    if (applyOrder) {
        for (const OrderItem& o : s.orderBy) {
            OrderTarget t;
            t.desc = o.desc;
            if (o.position > 0) {
                if (static_cast<size_t>(o.position) > labels.size())
                    throw DbError("ORDER BY position " + std::to_string(o.position) + " is not in the select list");
                t.outIndex = o.position - 1;
            } else if (o.expr->kind == ExprKind::Column && o.table.empty()) {
                // ORDER BY <alias from the select list>
                for (size_t i = 0; i < s.items.size() && t.outIndex < 0; ++i)
                    if (!s.items[i].alias.empty() && s.items[i].alias == o.column)
                        t.outIndex = static_cast<int>(itemFirstOut[i]);
                // ORDER BY <output name> that is not a column of the tables (e.g. "count")
                bool isColumn = true;
                size_t pos = 0;
                try {
                    isColumn = scope.tryResolve("", o.column, pos);
                } catch (const DbError&) {
                }
                for (size_t i = 0; i < labels.size() && t.outIndex < 0 && !isColumn; ++i)
                    if (labels[i] == o.column) t.outIndex = static_cast<int>(i);
            }
            if (t.outIndex < 0) {
                t.expr = o.expr->clone();
                try {
                    bindExpr(*t.expr, bc);
                } catch (const DbError& e) {
                    throw DbError(std::string(e.what()) + " (in ORDER BY)");
                }
            }
            order.push_back(std::move(t));
        }
    }

    // 4. GROUP BY and aggregates.
    GroupCtx g;
    g.scope = &scope;
    ExprPtr having;
    BindContext postBc;  // post-aggregation rows have no table layout
    postBc.outer = ob;
    if (grouped) {
        for (const ExprPtr& ge : s.groupBy) {
            ExprPtr e;
            size_t pos = 0;
            if (ge->kind == ExprKind::Literal && ge->literal.isInt()) {
                const int64_t p = ge->literal.asInt();
                if (p < 1 || static_cast<size_t>(p) > items.size())
                    throw DbError("GROUP BY position " + std::to_string(p) + " is not in the select list");
                e = items[static_cast<size_t>(p - 1)]->clone();
            } else if (ge->kind == ExprKind::Column && ge->table.empty() && !scope.tryResolve("", ge->column, pos)) {
                for (size_t i = 0; i < s.items.size() && !e; ++i)
                    if (s.items[i].alias == ge->column && s.items[i].expr) {
                        e = s.items[i].expr->clone();
                        bindExpr(*e, bc);
                    }
            }
            if (!e) {
                e = ge->clone();
                bindExpr(*e, bc);
            }
            if (containsAggregate(*e)) throw DbError("Aggregate functions are not allowed in GROUP BY");
            if (containsWindow(*e)) throw DbError("Window functions are not allowed in GROUP BY");
            g.groupExprs.push_back(std::move(e));
        }
        for (ExprPtr& e : items) e = rewriteGrouped(std::move(e), g);
        if (s.having) {
            having = s.having->clone();
            bindExpr(*having, bc);
            if (containsWindow(*having)) throw DbError("Window functions are not allowed in HAVING");
            having = rewriteGrouped(std::move(having), g);
        }
        for (OrderTarget& t : order)
            if (t.expr) t.expr = rewriteGrouped(std::move(t.expr), g);
    }

    EvalContext ctx;
    ctx.bind = &bc;
    ctx.outer = oe;
    ctx.runner = this;
    EvalContext postCtx = ctx;
    postCtx.bind = &postBc;

    if (grouped && !mode.explain) {
        struct Group {
            Row key;
            std::vector<Accumulator> accs;
        };
        std::unordered_map<std::string, size_t> index;
        std::vector<Group> groups;
        for (const Row& r : rows) {
            ctx.row = &r;
            Row key;
            for (const ExprPtr& ge : g.groupExprs) key.push_back(evalExpr(*ge, ctx));
            auto [it, fresh] = index.emplace(rowKey(key), groups.size());
            if (fresh) {
                Group grp;
                grp.key = std::move(key);
                for (const ExprPtr& a : g.aggs) grp.accs.emplace_back(a.get());
                groups.push_back(std::move(grp));
            }
            Group& grp = groups[it->second];
            for (size_t k = 0; k < g.aggs.size(); ++k)
                grp.accs[k].add(g.aggs[k]->star ? Value() : evalExpr(*g.aggs[k]->args[0], ctx));
        }
        if (groups.empty() && s.groupBy.empty()) {  // aggregates over no rows: one row
            Group grp;
            for (const ExprPtr& a : g.aggs) grp.accs.emplace_back(a.get());
            groups.push_back(std::move(grp));
        }
        std::vector<Row> post;
        post.reserve(groups.size());
        for (Group& grp : groups) {
            Row r = std::move(grp.key);
            for (const Accumulator& a : grp.accs) r.push_back(a.result());
            post.push_back(std::move(r));
        }
        rows = std::move(post);
    }
    if (grouped) {
        std::string aggList;
        for (const ExprPtr& a : g.aggs) aggList += (aggList.empty() ? "" : ", ") + exprLabel(*a);
        PlanNode agg;
        agg.op = s.groupBy.empty() ? "Aggregate" : "Hash Aggregate";
        if (!s.groupBy.empty()) {
            std::string keys;
            for (const ExprPtr& ge : s.groupBy) keys += (keys.empty() ? "" : ", ") + exprLabel(*ge);
            record("group", "GROUP BY " + keys + " (hash aggregation)", static_cast<int64_t>(rows.size()));
            agg.detail = "GROUP BY " + keys + (aggList.empty() ? "" : "; " + aggList);
        } else {
            record("aggregate", "single group over all matching rows", static_cast<int64_t>(rows.size()));
            agg.detail = aggList;
        }
        agg.actualRows = mode.explain ? -1 : static_cast<int64_t>(rows.size());
        agg.children.push_back(std::move(plan));
        plan = std::move(agg);
        if (having) {
            if (!mode.explain) {
                std::vector<Row> kept;
                for (Row& r : rows) {
                    postCtx.row = &r;
                    if (isTrue(evalExpr(*having, postCtx))) kept.push_back(std::move(r));
                }
                rows = std::move(kept);
            }
            record("having", exprToString(*s.having), static_cast<int64_t>(rows.size()));
            PlanNode h;
            h.op = "Filter";
            h.detail = "HAVING " + exprToString(*s.having);
            h.actualRows = mode.explain ? -1 : static_cast<int64_t>(rows.size());
            h.children.push_back(std::move(plan));
            plan = std::move(h);
        }
    }
    EvalContext& rowCtx = grouped ? postCtx : ctx;

    // 5. Window functions: computed into extra slots at the end of each row.
    std::vector<ExprPtr> windows;
    const size_t windowBase = grouped ? g.groupExprs.size() + g.aggs.size() : scope.width();
    for (ExprPtr& e : items) e = extractWindows(std::move(e), windows, windowBase);
    for (OrderTarget& t : order)
        if (t.expr) t.expr = extractWindows(std::move(t.expr), windows, windowBase);
    if (!windows.empty()) {
        if (!mode.explain) {
            for (Row& r : rows) r.resize(windowBase + windows.size());
            for (size_t k = 0; k < windows.size(); ++k) computeWindow(*windows[k], windowBase + k, rows, rowCtx);
        }
        std::string list;
        for (const ExprPtr& w : windows) list += (list.empty() ? "" : ", ") + exprLabel(*w);
        record("window", list, static_cast<int64_t>(rows.size()));
        PlanNode wn;
        wn.op = "Window";
        wn.detail = list;
        wn.actualRows = mode.explain ? -1 : static_cast<int64_t>(rows.size());
        wn.children.push_back(std::move(plan));
        plan = std::move(wn);
    }

    // 6. Project, DISTINCT, ORDER BY, OFFSET / LIMIT.
    Output result;
    result.labels = labels;
    if (!mode.explain) {
        struct Out {
            Row values, keys;
        };
        std::vector<Out> outs;
        outs.reserve(rows.size());
        std::unordered_set<std::string> seen;
        for (Row& r : rows) {
            rowCtx.row = &r;
            Out o;
            o.values.reserve(items.size());
            for (const ExprPtr& e : items) o.values.push_back(evalExpr(*e, rowCtx));
            if (s.distinct && !seen.insert(rowKey(o.values)).second) continue;
            for (const OrderTarget& t : order)
                o.keys.push_back(t.outIndex >= 0 ? o.values[static_cast<size_t>(t.outIndex)] : evalExpr(*t.expr, rowCtx));
            outs.push_back(std::move(o));
        }
        if (!order.empty()) {
            std::vector<bool> desc;
            for (const OrderTarget& t : order) desc.push_back(t.desc);
            std::stable_sort(outs.begin(), outs.end(),
                             [&](const Out& a, const Out& b) { return compareKeys(a.keys, b.keys, desc) < 0; });
        }
        result.rows.reserve(outs.size());
        for (Out& o : outs) result.rows.push_back(std::move(o.values));
        if (applyOrder) applyOffsetLimit(result.rows, s.offset, s.limit);
    }
    if (s.distinct) {
        record("distinct", "remove duplicate rows", static_cast<int64_t>(result.rows.size()));
        PlanNode d;
        d.op = "Distinct";
        d.children.push_back(std::move(plan));
        plan = std::move(d);
    }
    if (applyOrder && !s.orderBy.empty()) {
        std::string desc;
        for (const OrderItem& o : s.orderBy) desc += (desc.empty() ? "" : ", ") + orderLabel(o, labels);
        steps.push_back({"sort", desc, -1, -1});
        PlanNode so;
        so.op = "Sort";
        so.detail = desc;
        so.children.push_back(std::move(plan));
        plan = std::move(so);
    }
    if (applyOrder && s.offset) steps.push_back({"offset", std::to_string(*s.offset), -1, -1});
    if (applyOrder && s.limit) {
        steps.push_back({"limit", std::to_string(*s.limit), -1, -1});
        PlanNode l;
        l.op = "Limit";
        l.detail = std::to_string(*s.limit) + (s.offset ? " offset " + std::to_string(*s.offset) : "");
        l.children.push_back(std::move(plan));
        plan = std::move(l);
    }
    PlanNode project;
    project.op = "Project";
    for (const std::string& l : labels) project.detail += (project.detail.empty() ? "" : ", ") + l;
    project.actualRows = mode.explain ? -1 : static_cast<int64_t>(result.rows.size());
    project.children.push_back(std::move(plan));
    result.plan = std::move(project);
    result.usedOuter = from.usedOuter || bc.usedOuter || postBc.usedOuter;
    if (mode.top)
        for (Step& st : steps) steps_.push_back(std::move(st));
    return result;
}

}  // namespace minidb
