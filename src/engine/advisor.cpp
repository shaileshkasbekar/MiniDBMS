#include "engine/advisor.h"

#include <algorithm>
#include <map>
#include <set>

#include "sql/parser.h"

namespace minidb {

namespace {

struct Candidate {
    std::string table, column, reason;
};

struct Collector {
    const Catalog& cat;
    std::map<std::string, std::string> alias;  // alias or table name -> table
    std::vector<Candidate> out;

    std::string tableOf(const Expr& col) {
        if (!col.table.empty()) {
            auto a = alias.find(col.table);
            return a == alias.end() ? "" : a->second;
        }
        std::string found;
        for (const auto& [name, table] : alias) {
            auto t = cat.tables.find(table);
            if (t != cat.tables.end() && t->second.findColumn(col.column) >= 0) {
                if (!found.empty() && found != table) return "";  // ambiguous
                found = table;
            }
        }
        return found;
    }
    void add(const Expr& col, const std::string& reason) {
        const std::string t = tableOf(col);
        if (!t.empty()) out.push_back({t, col.column, reason});
    }
    void conjuncts(const Expr* e, bool join) {
        if (!e) return;
        if (e->kind == ExprKind::Binary && e->binop == BinOp::And) {
            conjuncts(e->left.get(), join);
            conjuncts(e->right.get(), join);
            return;
        }
        auto isCol = [](const Expr* x) { return x && x->kind == ExprKind::Column; };
        auto isConst = [](const Expr* x) { return x && (x->kind == ExprKind::Literal || x->kind == ExprKind::Param); };
        if (e->kind == ExprKind::Binary && isComparison(e->binop) && e->binop != BinOp::Ne) {
            const std::string what = e->binop == BinOp::Eq ? "equality" : "range";
            if (isCol(e->left.get()) && isConst(e->right.get())) add(*e->left, what + " filter " + exprLabel(*e));
            else if (isCol(e->right.get()) && isConst(e->left.get())) add(*e->right, what + " filter " + exprLabel(*e));
            else if (e->binop == BinOp::Eq && isCol(e->left.get()) && isCol(e->right.get())) {
                add(*e->left, "join key " + exprLabel(*e));
                add(*e->right, "join key " + exprLabel(*e));
            }
        } else if (e->kind == ExprKind::InList && isCol(e->left.get())) {
            add(*e->left, "IN filter on " + e->left->column);
        }
        (void)join;
    }
    void select(const SelectStmt& s) {
        if (s.hasFrom && !s.fromSubquery) alias[s.alias.empty() ? s.table : s.alias] = s.table;
        for (const JoinClause& j : s.joins)
            if (!j.subquery) alias[j.alias.empty() ? j.table : j.alias] = j.table;
        conjuncts(s.where.get(), false);
        for (const JoinClause& j : s.joins) conjuncts(j.on.get(), true);
    }
};

}  // namespace

std::vector<IndexRecommendation> recommendIndexes(Database& db, const std::vector<QueryLogEntry>& log, uint64_t minRows) {
    const Catalog& cat = db.catalog();
    std::map<std::string, uint64_t> rows;
    for (const Row& r : db.execute("SHOW TABLES").rows) rows[r[0].asText()] = static_cast<uint64_t>(r[2].asInt());

    std::map<std::pair<std::string, std::string>, IndexRecommendation> recs;
    for (const QueryLogEntry& q : log) {
        if (!q.ok) continue;
        const bool scanned = q.accessPath.find("FULL TABLE SCAN") != std::string::npos ||
                             q.accessPath.find("join]") != std::string::npos;
        if (!scanned && !q.accessPath.empty()) continue;
        std::vector<Statement> stmts;
        try {
            stmts = parseSql(q.sql);
        } catch (const std::exception&) {
            continue;
        }
        if (q.statementIndex >= stmts.size()) continue;
        Collector c{cat, {}, {}};
        const Statement& st = stmts[q.statementIndex];
        if (auto* s = std::get_if<SelectStmt>(&st)) c.select(*s);
        else if (auto* s = std::get_if<UpdateStmt>(&st)) {
            c.alias[s->table] = s->table;
            c.conjuncts(s->where.get(), false);
        } else if (auto* s = std::get_if<DeleteStmt>(&st)) {
            c.alias[s->table] = s->table;
            c.conjuncts(s->where.get(), false);
        } else {
            continue;
        }
        std::set<std::pair<std::string, std::string>> counted;
        for (const Candidate& cand : c.out) {
            auto t = cat.tables.find(cand.table);
            if (t == cat.tables.end() || t->second.findColumn(cand.column) < 0) continue;
            if (rows[cand.table] < minRows) continue;
            bool indexed = false;
            for (const auto& [n, ix] : cat.indexes)
                if (ix.table == cand.table && ix.keyColumns()[0] == cand.column) indexed = true;
            if (indexed) continue;
            const auto key = std::make_pair(cand.table, cand.column);
            IndexRecommendation& r = recs[key];
            if (r.table.empty()) {
                r.table = cand.table;
                r.column = cand.column;
                r.reason = cand.reason;
                r.tableRows = rows[cand.table];
                r.sql = "CREATE INDEX idx_" + cand.table + "_" + cand.column + " ON " + cand.table + " (" + cand.column + ");";
            }
            if (counted.insert(key).second) {
                ++r.queries;
                r.rowsExamined += q.rowsExamined;
            }
        }
    }
    std::vector<IndexRecommendation> out;
    for (auto& [k, r] : recs) out.push_back(r);
    std::sort(out.begin(), out.end(), [](const IndexRecommendation& a, const IndexRecommendation& b) {
        return a.rowsExamined != b.rowsExamined ? a.rowsExamined > b.rowsExamined : a.queries > b.queries;
    });
    return out;
}

}  // namespace minidb
