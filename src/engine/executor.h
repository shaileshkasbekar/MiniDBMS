#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "engine/database.h"
#include "engine/expression.h"
#include "sql/ast.h"

namespace minidb {


// One operator of an execution plan (shown by EXPLAIN and MiniDB Studio).
struct PlanNode {
    std::string op;          // "Scan", "Index Lookup", "Hash Join", "Filter", "Sort", ...
    std::string detail;
    double estRows = -1;     // optimizer estimate (-1 = none)
    double estCost = -1;
    int64_t actualRows = -1; // EXPLAIN ANALYZE / profiler (-1 = not executed)
    double timeMs = -1;
    std::vector<PlanNode> children;
};
std::string planToJson(const PlanNode& n);

// Executes SELECT statements (and the subqueries of INSERT / UPDATE /
// DELETE) against a Database. One executor is used per statement; it caches
// the results of uncorrelated subqueries for that statement.
class QueryExecutor : public SubqueryRunner {
public:
    explicit QueryExecutor(Database& db);

    // SELECT and EXPLAIN [ANALYZE] SELECT.
    QueryResult run(SelectStmt& s);
    // Rows and column names of a query (INSERT ... SELECT, views).
    std::vector<Row> rowsOf(SelectStmt& s, std::vector<std::string>* labels = nullptr);
    const SubqueryResult& runSubquery(const Expr& e, const EvalContext& ctx) override;
    uint64_t rowsExamined() const { return rowsExamined_; }

    struct Step {
        std::string step, detail;
        int64_t rows = -1;
        double ms = -1;
    };

private:
    struct Relation {
        Scope scope;
        std::vector<Row> rows;
        bool usedOuter = false;  // refers to a column of an enclosing query
    };
    struct FromSource {
        std::string table, alias, kind;  // kind: table, view, subquery, WITH query
        Database::TableHandle* base = nullptr;
        Relation derived;
        PlanNode plan;
    };
    struct Output {
        std::vector<std::string> labels;
        std::vector<Row> rows;
        PlanNode plan;
        bool usedOuter = false;
    };
    struct CteEntry {
        const CommonTableExpr* def = nullptr;
        bool recursive = false;
        bool materialized = false;
        bool inProgress = false;
        Relation rel;
        std::vector<Row>* working = nullptr;  // recursive step: rows of the previous iteration
    };
    struct Mode {
        bool explain = false;  // bind only, read no rows
        bool top = false;      // the statement itself (records access path and steps)
    };

    Output execQuery(SelectStmt& s, const BindContext* ob, const EvalContext* oe, Mode mode);
    Output execCore(SelectStmt& s, const BindContext* ob, const EvalContext* oe, Mode mode, bool applyOrder);
    Relation buildFrom(SelectStmt& s, const BindContext* ob, const EvalContext* oe, Mode mode, PlanNode& plan,
                       Expr* where, std::optional<size_t> stopAfter, std::vector<Step>& steps);
    // INNER / CROSS joins: cost-based join order and algorithm.
    void innerJoin(SelectStmt& s, std::vector<FromSource>& srcs, std::vector<ExprPtr>& onExprs, Expr* where,
                   BindContext& bc, const EvalContext* oe, Mode mode, PlanNode& plan, std::vector<Step>& steps,
                   Relation& out);
    Relation sourceRelation(const std::string& name, const std::shared_ptr<SelectStmt>& subquery,
                            const BindContext* ob, const EvalContext* oe, Mode mode, PlanNode& plan, std::string& kind);
    Relation materializeCte(CteEntry& c, Mode mode);
    CteEntry* findCte(const std::string& name);
    std::vector<Row> setOperation(const SetOperation& op, std::vector<Row> left, std::vector<Row> right);

    Database& db_;
    std::vector<std::map<std::string, CteEntry>> cteFrames_;
    std::map<const SelectStmt*, SubqueryResult> cache_;
    std::vector<std::unique_ptr<SubqueryResult>> scratch_;  // results of correlated subqueries
    std::vector<std::shared_ptr<SelectStmt>> viewStmts_;    // parsed views (kept alive for the cache keys)
    uint64_t rowsExamined_ = 0;
    int depth_ = 0;
    // Filled by the top-level query.
    std::string accessPath_;
    std::vector<Step> steps_;
};

}  // namespace minidb
