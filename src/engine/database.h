#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "common/schema.h"
#include "common/value.h"
#include "engine/catalog.h"
#include "engine/planner.h"
#include "index/btree.h"
#include "sql/ast.h"
#include "storage/dir_lock.h"
#include "storage/heap_file.h"

namespace minidb {

struct QueryResult {
    std::vector<std::string> columns;  // empty for statements without a result set
    std::vector<Row> rows;
    std::string message;           // e.g. "3 rows inserted."
    uint64_t rowsAffected = 0;     // INSERT / UPDATE / DELETE
    uint64_t rowsExamined = 0;     // rows read from storage to answer the query
    std::string accessPath;        // plan chosen for SELECT / UPDATE / DELETE

    bool hasResultSet() const { return !columns.empty(); }
};

// A database is a directory containing:
//   catalog.dat     table and index metadata
//   <table>.tbl     heap file with the rows of each table
//   <index>.idx     B+ tree file for each index
// Every modifying statement flushes its files before returning (autocommit).
class Database {
public:
    explicit Database(const std::string& dataDir);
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
    PagerStats ioStats() const;  // summed over all open files
    void resetIoStats();
    void flush();

private:
    struct IndexHandle {
        IndexInfo info;
        int column = -1;
        std::unique_ptr<BPlusTree> tree;
    };
    struct TableHandle {
        TableSchema schema;
        std::unique_ptr<HeapFile> heap;
        std::vector<IndexHandle*> indexes;
    };
    using RowVisitor = std::function<bool(RowId, Row&)>;

    QueryResult execCreateTable(CreateTableStmt& s);
    QueryResult execDropTable(DropTableStmt& s);
    QueryResult execCreateIndex(CreateIndexStmt& s);
    QueryResult execDropIndex(DropIndexStmt& s);
    QueryResult execInsert(InsertStmt& s);
    QueryResult execSelect(SelectStmt& s);
    QueryResult execJoinSelect(SelectStmt& s);  // SELECT with JOINs
    QueryResult execUpdate(UpdateStmt& s);
    QueryResult execDelete(DeleteStmt& s);
    QueryResult execShowTables();
    QueryResult execShowIndexes();
    QueryResult execDescribe(DescribeStmt& s);

    TableHandle& table(const std::string& name);
    void openTable(const TableSchema& schema);
    void openIndex(const IndexInfo& info);
    void addIndex(const IndexInfo& info);
    AccessPlan planFor(TableHandle& t, const Expr* where);
    uint64_t scanRows(TableHandle& t, const AccessPlan& plan, const RowVisitor& visit);
    void flushTable(TableHandle& t);
    std::string tablePath(const std::string& name) const;
    std::string indexPath(const std::string& name) const;

    std::string dir_;
    std::unique_ptr<DirectoryLock> lock_;  // held for the lifetime of the Database
    Catalog catalog_;
    std::map<std::string, std::unique_ptr<TableHandle>> tables_;
    std::map<std::string, std::unique_ptr<IndexHandle>> indexes_;
};

}  // namespace minidb
