#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "common/schema.h"
#include "common/value.h"
#include "engine/catalog.h"
#include "engine/optimizer.h"
#include "engine/planner.h"
#include "index/btree.h"
#include "sql/ast.h"
#include "storage/dir_lock.h"
#include "storage/heap_file.h"
#include "txn/transaction.h"

namespace minidb {

struct QueryResult {
    std::vector<std::string> columns;  // empty for statements without a result set
    std::vector<Row> rows;
    std::string message;           // e.g. "3 rows inserted."
    uint64_t rowsAffected = 0;     // INSERT / UPDATE / DELETE
    uint64_t rowsExamined = 0;     // rows read from storage to answer the query
    std::string accessPath;        // plan chosen for SELECT / UPDATE / DELETE
    std::string planJson;          // SELECT: operator tree as JSON (MiniDB Studio)

    bool hasResultSet() const { return !columns.empty(); }
};

struct DatabaseOptions {
    bool syncCommits = true;   // force the log to stable storage at COMMIT (fsync)
    size_t cachePages = 1024;  // LRU cache size per file, in 4 KB pages
    JoinStrategy joinStrategy = JoinStrategy::Auto;  // force a join algorithm (benchmarks)
};

// A database is a directory containing:
//   catalog.dat     table, index, view and statistics metadata
//   <table>.tbl     heap file with the rows of each table
//   <index>.idx     B+ tree file for each index
//   wal.log         write-ahead log (see txn/transaction.h)
// Statements run in autocommit mode (one transaction each) unless BEGIN
// starts an explicit transaction that COMMIT or ROLLBACK ends.
class Database {
public:
    explicit Database(const std::string& dataDir, DatabaseOptions options = {});
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    // Executes exactly one SQL statement.
    QueryResult execute(const std::string& sql);
    // Executes all ';'-separated statements; stops at the first error.
    std::vector<QueryResult> executeScript(const std::string& sql);
    QueryResult executeStatement(Statement& stmt);

    std::vector<std::string> tableNames() const;
    const std::string& dataDir() const { return dir_; }
    const Catalog& catalog() const { return catalog_; }
    void setJoinStrategy(JoinStrategy s) { options_.joinStrategy = s; }
    JoinStrategy joinStrategy() const { return options_.joinStrategy; }
    PagerStats ioStats() const;  // summed over all open files
    void resetIoStats();
    void flush();

    bool inTransaction() const { return txn_->isExplicit(); }
    uint64_t transactionId() const { return txn_->currentId(); }
    const TransactionManager& transactions() const { return *txn_; }
    const RecoveryReport& recoveryReport() const { return recovery_; }
    // Tests: behave like a killed process. Nothing that is not on disk yet
    // survives, and the destructor writes nothing.
    void crashForTesting();

private:
    friend class QueryExecutor;
    struct IndexHandle {
        IndexInfo info;
        int column = -1;           // first key column
        std::vector<int> columns;  // all key columns
        bool hashed = false;       // key is indexHashKey() of the values (TEXT / DOUBLE / several columns)
        std::unique_ptr<BPlusTree> tree;
        // The B+ tree key of a row; false when a key column is NULL (not indexed).
        bool keyOf(const Row& row, int64_t& key) const;
        bool sameKey(const Row& a, const Row& b) const;  // equal key values
    };
    struct TableHandle {
        TableSchema schema;
        std::unique_ptr<HeapFile> heap;
        std::vector<IndexHandle*> indexes;
    };
    using RowVisitor = std::function<bool(RowId, Row&)>;
    using RowSet = std::vector<std::pair<RowId, Row>>;

    // Statements
    QueryResult execCreateTable(CreateTableStmt& s);
    QueryResult execDropTable(DropTableStmt& s);
    QueryResult execCreateIndex(CreateIndexStmt& s);
    QueryResult execDropIndex(DropIndexStmt& s);
    QueryResult execAlterTable(AlterTableStmt& s);
    QueryResult execAnalyze(AnalyzeStmt& s);
    QueryResult execShowStats(ShowStatsStmt& s);
    QueryResult execInsert(InsertStmt& s);
    QueryResult execSelect(SelectStmt& s);
    QueryResult execUpdate(UpdateStmt& s);
    QueryResult execDelete(DeleteStmt& s);
    QueryResult execShowTables(bool views);
    QueryResult execShowIndexes();
    QueryResult execDescribe(DescribeStmt& s);
    QueryResult execCreateView(CreateViewStmt& s);
    QueryResult execDropView(DropViewStmt& s);
    QueryResult execPrepare(PrepareStmt& s);
    QueryResult execExecute(ExecuteStmt& s);
    QueryResult execDeallocate(DeallocateStmt& s);
    QueryResult runStatement(Statement& stmt);
    void prepareDdl(const Statement& stmt);
    void rollbackAndReload();
    void reloadHandles();
    void closeAll();
    void openAll();

    // Row changes (keep heap, indexes and foreign keys consistent)
    QueryResult insertRows(TableHandle& t, const std::vector<size_t>& target, std::vector<Row> values);
    void checkUnique(TableHandle& t, const std::vector<Row>& rows, const std::unordered_set<uint64_t>* replaced,
                     const std::vector<size_t>* changedCols);
    void checkForeignKeys(TableHandle& t, const std::vector<Row>& rows, const std::vector<size_t>* changedCols);
    void checkReferencedUpdate(TableHandle& t, const RowSet& targets, const std::vector<Row>& newRows);
    uint64_t deleteWithReferences(TableHandle& t, RowSet targets, std::string& cascadeNote);
    RowId writeUpdate(TableHandle& t, RowId rid, const Row& oldRow, const Row& newRow, const std::string& record);
    void eraseRow(TableHandle& t, RowId rid, const Row& row);
    bool parentHasKey(TableHandle& parent, size_t col, const Value& v);
    IndexHandle* singleColumnIndex(TableHandle& t, size_t col, bool uniqueOnly);
    std::vector<RowId> lookupRows(TableHandle& t, IndexHandle& ix, const Row& keyRow);

    // Schema helpers
    TableHandle& table(const std::string& name);
    void openTable(const TableSchema& schema);
    void openIndex(const IndexInfo& info);
    static void configureIndex(IndexHandle& h, const TableSchema& schema);
    void buildIndexFile(const IndexInfo& info, const TableSchema& schema, HeapFile& heap, uint64_t* entries);
    void validateIndex(const IndexInfo& info, const TableSchema& schema) const;
    ForeignKey resolveForeignKey(const TableSchema& child, const ForeignKeyDef& def, const TableSchema* selfParent);
    void rewriteTable(const std::string& name, const TableSchema& newSchema,
                      const std::function<Row(const Row&)>& transform);
    AccessPlan planFor(TableHandle& t, const Expr* where);
    RelationEstimate estimateFor(TableHandle& t);
    uint64_t scanRows(TableHandle& t, const AccessPlan& plan, const RowVisitor& visit);
    void flushTable(TableHandle& t);
    std::string tablePath(const std::string& name) const;
    std::string indexPath(const std::string& name) const;

    std::string dir_;
    std::unique_ptr<DirectoryLock> lock_;  // held for the lifetime of the Database
    DatabaseOptions options_;
    RecoveryReport recovery_;
    std::unique_ptr<TransactionManager> txn_;  // declared before the files it watches
    bool crashed_ = false;
    Catalog catalog_;
    std::map<std::string, std::unique_ptr<TableHandle>> tables_;
    std::map<std::string, std::unique_ptr<IndexHandle>> indexes_;
    struct Prepared {
        std::string sql;
        int params = 0;
    };
    std::map<std::string, Prepared> prepared_;  // PREPARE name AS ...
    int executeDepth_ = 0;
};

// Helpers shared by the Database source files.
namespace dbdetail {
Value coerceForColumn(const Value& v, const Column& c);
std::string countOf(uint64_t n, const char* noun);
std::string keyText(const std::vector<Value>& values);  // "5" or "(5, 'x')"
}  // namespace dbdetail

}  // namespace minidb
