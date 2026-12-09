#include "engine/database.h"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <map>
#include <set>
#include <unordered_set>

#include "engine/executor.h"
#include "engine/expression.h"
#include "sql/parser.h"
#include "storage/record.h"

namespace fs = std::filesystem;

namespace minidb {

using namespace dbdetail;

// ---------------------------------------------------------------- helpers

namespace dbdetail {

// Converts a value to the column's type, enforcing NOT NULL.
Value coerceForColumn(const Value& v, const Column& c) {
    if (v.isNull()) {
        if (c.notNull || c.primaryKey) throw DbError("Column '" + c.name + "' cannot be NULL");
        return v;
    }
    switch (c.type) {
        case DataType::Int:
            if (v.isInt()) return v;
            break;
        case DataType::Double:
            if (v.isNumeric()) return Value::Double(v.asDouble());
            break;
        case DataType::Text:
            if (v.isText()) return v;
            break;
    }
    throw DbError("Type mismatch for column '" + c.name + "': expected " + dataTypeName(c.type) + ", got " +
                  v.typeName() + " (" + v.toSqlLiteral() + ")");
}

std::string countOf(uint64_t n, const char* noun) { return std::to_string(n) + " " + noun + (n == 1 ? "" : "s"); }

std::string keyText(const std::vector<Value>& values) {
    if (values.size() == 1) return values[0].toSqlLiteral();
    std::string s = "(";
    for (size_t i = 0; i < values.size(); ++i) s += (i ? ", " : "") + values[i].toSqlLiteral();
    return s + ")";
}

}  // namespace dbdetail

namespace {

std::string joinNames(const std::vector<std::string>& names) {
    std::string s;
    for (size_t i = 0; i < names.size(); ++i) s += (i ? ", " : "") + names[i];
    return s;
}

std::string valueKeyOrNull(const Value& v) {
    std::string k;
    return valueKey(v, k) ? k : std::string("\x01NULL");
}

}  // namespace

// --------------------------------------------------------------- indexes

void Database::configureIndex(IndexHandle& h, const TableSchema& schema) {
    h.columns.clear();
    for (const std::string& name : h.info.keyColumns()) {
        const int c = schema.findColumn(name);
        if (c < 0) throw DbError("corrupt catalog: index '" + h.info.name + "' on unknown column '" + name + "'");
        h.columns.push_back(c);
    }
    h.column = h.columns[0];
    h.hashed = h.columns.size() > 1 || schema.columns[static_cast<size_t>(h.column)].type != DataType::Int;
}

bool Database::IndexHandle::keyOf(const Row& row, int64_t& key) const {
    if (!hashed) {
        const Value& v = row[static_cast<size_t>(column)];
        if (v.isNull()) return false;
        key = v.asInt();
        return true;
    }
    std::vector<Value> values;
    for (int c : columns) {
        const Value& v = row[static_cast<size_t>(c)];
        if (v.isNull()) return false;
        values.push_back(v);
    }
    key = indexHashKey(values);
    return true;
}

bool Database::IndexHandle::sameKey(const Row& a, const Row& b) const {
    for (int c : columns)
        if (valueKeyOrNull(a[static_cast<size_t>(c)]) != valueKeyOrNull(b[static_cast<size_t>(c)])) return false;
    return true;
}

// Rows whose key equals the key of `keyRow` (hashed keys are re-checked).
std::vector<RowId> Database::lookupRows(TableHandle& t, IndexHandle& ix, const Row& keyRow) {
    std::vector<RowId> out;
    int64_t key;
    if (!ix.keyOf(keyRow, key)) return out;
    std::string buf;
    for (uint64_t packed : ix.tree->find(key)) {
        const RowId rid = RowId::unpack(packed);
        if (ix.hashed) {
            if (!t.heap->get(rid, buf)) throw DbError("Index '" + ix.info.name + "' points to a missing row");
            if (!ix.sameKey(deserializeRow(buf.data(), buf.size(), t.schema.columns), keyRow)) continue;
        }
        out.push_back(rid);
    }
    return out;
}

Database::IndexHandle* Database::singleColumnIndex(TableHandle& t, size_t col, bool uniqueOnly) {
    for (IndexHandle* ix : t.indexes)
        if (ix->columns.size() == 1 && ix->column == static_cast<int>(col) && (!uniqueOnly || ix->info.unique))
            return ix;
    return nullptr;
}

namespace {

DbError duplicateError(const IndexInfo& ix, const std::vector<Value>& key) {
    const std::vector<std::string> cols = ix.keyColumns();
    return DbError("Duplicate value " + keyText(key) + " for unique column" + (cols.size() > 1 ? "s '" : " '") +
                   joinNames(cols) + "' (index " + ix.name + ")");
}

}  // namespace

// ----------------------------------------------------------- open / close

Database::Database(const std::string& dataDir, DatabaseOptions options) : dir_(dataDir), options_(options) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (!fs::is_directory(dir_)) throw DbError("cannot create data directory '" + dir_ + "'");
    lock_ = std::make_unique<DirectoryLock>(dir_);
    // Crash recovery runs before any data file is opened.
    recovery_ = TransactionManager::recover(dir_);
    txn_ = std::make_unique<TransactionManager>(dir_, options_.syncCommits);
    catalog_.load((fs::path(dir_) / "catalog.dat").string());
    openAll();
}

Database::~Database() {
    if (crashed_) return;
    try {
        if (txn_->active()) rollbackAndReload();  // an unfinished transaction never survives
        flush();
        txn_->checkpoint();
    } catch (...) {
    }
}

void Database::crashForTesting() {
    txn_->simulateCrash();
    crashed_ = true;
}

std::string Database::tablePath(const std::string& name) const { return (fs::path(dir_) / (name + ".tbl")).string(); }
std::string Database::indexPath(const std::string& name) const { return (fs::path(dir_) / (name + ".idx")).string(); }

void Database::openTable(const TableSchema& schema) {
    auto h = std::make_unique<TableHandle>();
    h->schema = schema;
    h->heap = std::make_unique<HeapFile>(tablePath(schema.name), options_.cachePages);
    txn_->attach(h->heap->pager(), schema.name + ".tbl");
    tables_[schema.name] = std::move(h);
}

void Database::openIndex(const IndexInfo& info) {
    TableHandle& t = table(info.table);
    auto ih = std::make_unique<IndexHandle>();
    ih->info = info;
    configureIndex(*ih, t.schema);
    ih->tree = std::make_unique<BPlusTree>(indexPath(info.name), BPlusTree::LEAF_CAPACITY,
                                           BPlusTree::INTERNAL_CAPACITY, options_.cachePages);
    txn_->attach(ih->tree->pager(), info.name + ".idx");
    t.indexes.push_back(ih.get());
    indexes_[info.name] = std::move(ih);
}

void Database::closeAll() {
    for (auto& [n, ix] : indexes_) {
        ix->tree->flush();
        txn_->detach(ix->tree->pager());
    }
    for (auto& [n, t] : tables_) {
        t->heap->flush();
        txn_->detach(t->heap->pager());
    }
    indexes_.clear();
    tables_.clear();
}

void Database::openAll() {
    for (const auto& [name, schema] : catalog_.tables) openTable(schema);
    for (const auto& [name, info] : catalog_.indexes) openIndex(info);
}

Database::TableHandle& Database::table(const std::string& name) {
    auto it = tables_.find(name);
    if (it == tables_.end()) throw DbError("Table '" + name + "' does not exist");
    return *it->second;
}

std::vector<std::string> Database::tableNames() const {
    std::vector<std::string> names;
    for (const auto& [name, t] : tables_) names.push_back(name);
    return names;
}

void Database::flushTable(TableHandle& t) {
    t.heap->flush();
    for (IndexHandle* ix : t.indexes) ix->tree->flush();
}

void Database::flush() {
    for (auto& [name, t] : tables_) flushTable(*t);
}

PagerStats Database::ioStats() const {
    PagerStats total;
    auto add = [&](const PagerStats& s) {
        total.diskReads += s.diskReads;
        total.diskWrites += s.diskWrites;
        total.cacheHits += s.cacheHits;
    };
    for (const auto& [n, t] : tables_) add(t->heap->pager().stats());
    for (const auto& [n, ix] : indexes_) add(ix->tree->pager().stats());
    return total;
}

void Database::resetIoStats() {
    for (auto& [n, t] : tables_) t->heap->pager().resetStats();
    for (auto& [n, ix] : indexes_) ix->tree->pager().resetStats();
}

// --------------------------------------------------------------- dispatch

QueryResult Database::execute(const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    if (stmts.empty()) throw DbError("Empty query");
    if (stmts.size() > 1) throw DbError("execute() expects one statement; use executeScript() for several");
    return executeStatement(stmts[0]);
}

std::vector<QueryResult> Database::executeScript(const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    std::vector<QueryResult> results;
    for (Statement& s : stmts) results.push_back(executeStatement(s));
    return results;
}

namespace {

bool isDdl(const Statement& s) {
    return std::holds_alternative<CreateTableStmt>(s) || std::holds_alternative<DropTableStmt>(s) ||
           std::holds_alternative<CreateIndexStmt>(s) || std::holds_alternative<DropIndexStmt>(s) ||
           std::holds_alternative<CreateViewStmt>(s) || std::holds_alternative<DropViewStmt>(s) ||
           std::holds_alternative<AlterTableStmt>(s) || std::holds_alternative<AnalyzeStmt>(s);
}

}  // namespace

// Every statement runs inside a transaction: the explicit one started by
// BEGIN, or an automatic one that commits (or rolls back) with the statement.
QueryResult Database::executeStatement(Statement& stmt) {
    QueryResult r;
    if (std::holds_alternative<BeginStmt>(stmt)) {
        txn_->begin(true);
        r.message = "Transaction " + std::to_string(txn_->currentId()) + " started.";
        return r;
    }
    if (std::holds_alternative<CommitStmt>(stmt)) {
        if (!txn_->isExplicit()) throw DbError("COMMIT without an active transaction (use BEGIN first)");
        const uint64_t id = txn_->currentId();
        txn_->commit();
        r.message = "Transaction " + std::to_string(id) + " committed.";
        return r;
    }
    if (std::holds_alternative<RollbackStmt>(stmt)) {
        if (!txn_->isExplicit()) throw DbError("ROLLBACK without an active transaction (use BEGIN first)");
        const uint64_t id = txn_->currentId();
        rollbackAndReload();
        r.message = "Transaction " + std::to_string(id) + " rolled back.";
        return r;
    }
    if (std::holds_alternative<CheckpointStmt>(stmt)) {
        if (txn_->isExplicit()) throw DbError("CHECKPOINT is not allowed inside a transaction; COMMIT first");
        const uint64_t bytes = txn_->log().sizeBytes();
        txn_->checkpoint();
        r.message = "Checkpoint complete (" + std::to_string(bytes) + " bytes of log released).";
        return r;
    }
    // Prepared statements are kept per connection, outside transactions.
    if (auto* p = std::get_if<PrepareStmt>(&stmt)) return execPrepare(*p);
    if (auto* p = std::get_if<DeallocateStmt>(&stmt)) return execDeallocate(*p);
    if (auto* p = std::get_if<ExecuteStmt>(&stmt)) return execExecute(*p);
    if (isDdl(stmt)) {
        prepareDdl(stmt);
        return runStatement(stmt);
    }

    const bool autocommit = !txn_->active();
    txn_->begin(false);
    const uint64_t touchedBefore = txn_->pagesTouched();
    try {
        r = runStatement(stmt);
    } catch (const std::exception& e) {
        if (autocommit) {
            rollbackAndReload();
            throw;
        }
        if (txn_->pagesTouched() != touchedBefore) {  // half-applied: the transaction cannot continue
            const uint64_t id = txn_->currentId();
            rollbackAndReload();
            throw DbError(std::string(e.what()) + " (the statement had already changed data, so transaction " +
                          std::to_string(id) + " was rolled back)");
        }
        throw;  // nothing was changed: the transaction stays usable
    }
    if (autocommit) {
        txn_->commit();
        if (txn_->wantsCheckpoint()) txn_->checkpoint();
    }
    return r;
}

// DDL is not logged: it is refused inside a transaction and runs after a
// checkpoint, so the log never mentions a file that DDL drops or recreates.
void Database::prepareDdl(const Statement& stmt) {
    if (txn_->isExplicit())
        throw DbError(statementKind(stmt) +
                      " is not allowed inside a transaction (schema changes are not transactional); COMMIT or "
                      "ROLLBACK first");
    txn_->checkpoint();
}

void Database::rollbackAndReload() {
    txn_->rollback();
    reloadHandles();
}

// Reopens every file so the cached metadata (row counts, B+ tree roots) is
// read again from the restored pages.
void Database::reloadHandles() {
    for (auto& [n, ix] : indexes_) txn_->detach(ix->tree->pager());
    for (auto& [n, t] : tables_) txn_->detach(t->heap->pager());
    indexes_.clear();
    tables_.clear();
    openAll();
}

QueryResult Database::runStatement(Statement& stmt) {
    if (auto* s = std::get_if<CreateTableStmt>(&stmt)) return execCreateTable(*s);
    if (auto* s = std::get_if<DropTableStmt>(&stmt)) return execDropTable(*s);
    if (auto* s = std::get_if<CreateIndexStmt>(&stmt)) return execCreateIndex(*s);
    if (auto* s = std::get_if<DropIndexStmt>(&stmt)) return execDropIndex(*s);
    if (auto* s = std::get_if<AlterTableStmt>(&stmt)) return execAlterTable(*s);
    if (auto* s = std::get_if<AnalyzeStmt>(&stmt)) return execAnalyze(*s);
    if (auto* s = std::get_if<ShowStatsStmt>(&stmt)) return execShowStats(*s);
    if (auto* s = std::get_if<InsertStmt>(&stmt)) return execInsert(*s);
    if (auto* s = std::get_if<SelectStmt>(&stmt)) return execSelect(*s);
    if (auto* s = std::get_if<UpdateStmt>(&stmt)) return execUpdate(*s);
    if (auto* s = std::get_if<DeleteStmt>(&stmt)) return execDelete(*s);
    if (auto* s = std::get_if<ShowTablesStmt>(&stmt)) return execShowTables(s->views);
    if (auto* s = std::get_if<CreateViewStmt>(&stmt)) return execCreateView(*s);
    if (auto* s = std::get_if<DropViewStmt>(&stmt)) return execDropView(*s);
    if (std::holds_alternative<ShowIndexesStmt>(stmt)) return execShowIndexes();
    if (auto* s = std::get_if<DescribeStmt>(&stmt)) return execDescribe(*s);
    throw DbError(statementKind(stmt) + " must be run through a Workspace (database-level command)");
}

// ------------------------------------------------------------ row access

AccessPlan Database::planFor(TableHandle& t, const Expr* where) {
    std::vector<IndexCandidate> candidates;
    for (IndexHandle* ix : t.indexes) {
        IndexCandidate c;
        c.name = ix->info.name;
        c.column = ix->column;
        c.unique = ix->info.unique;
        c.columns = ix->columns;
        c.hashed = ix->hashed;
        candidates.push_back(c);
    }
    AccessPlan plan = choosePlan(where, candidates);
    // With statistics (ANALYZE), an index is only used when it is cheaper
    // than reading the whole table: a range that covers most rows costs more
    // through random index reads than one sequential scan.
    if (plan.useIndex && catalog_.stats.count(t.schema.name)) {
        const RelationEstimate est = estimateFor(t);
        const double matches = estimateIndexRows(plan, est);
        const double indexCost = cost::kIndexProbe + matches * cost::kRandomRow;
        const double scanCost = est.rows * cost::kSeqRow;
        if (indexCost > scanCost) return AccessPlan{};
    }
    return plan;
}

RelationEstimate Database::estimateFor(TableHandle& t) {
    std::vector<bool> unique(t.schema.columns.size(), false);
    for (IndexHandle* ix : t.indexes)
        if (ix->info.unique && ix->columns.size() == 1) unique[static_cast<size_t>(ix->column)] = true;
    auto st = catalog_.stats.find(t.schema.name);
    return estimateTable(t.schema, t.heap->rowCount(), st == catalog_.stats.end() ? nullptr : &st->second, unique);
}

// Feeds candidate rows to `visit` (which returns false to stop) and returns
// how many rows were read from storage.
uint64_t Database::scanRows(TableHandle& t, const AccessPlan& plan, const RowVisitor& visit) {
    uint64_t examined = 0;
    if (plan.useIndex) {
        std::vector<uint64_t> rids;
        indexes_.at(plan.indexName)->tree->scanRange(plan.lo, plan.hi, [&](int64_t, uint64_t rid) {
            rids.push_back(rid);
            return true;
        });
        std::string buf;
        for (uint64_t packed : rids) {
            RowId rid = RowId::unpack(packed);
            if (!t.heap->get(rid, buf)) throw DbError("Index '" + plan.indexName + "' points to a missing row");
            Row row = deserializeRow(buf.data(), buf.size(), t.schema.columns);
            ++examined;
            if (!visit(rid, row)) break;
        }
    } else {
        t.heap->scan([&](RowId rid, const char* data, size_t len) {
            Row row = deserializeRow(data, len, t.schema.columns);
            ++examined;
            return visit(rid, row);
        });
    }
    return examined;
}

RowId Database::writeUpdate(TableHandle& t, RowId rid, const Row& oldRow, const Row& newRow, const std::string& record) {
    const RowId newRid = t.heap->update(rid, record);
    for (IndexHandle* ix : t.indexes) {
        int64_t ok = 0, nk = 0;
        const bool ho = ix->keyOf(oldRow, ok), hn = ix->keyOf(newRow, nk);
        if (newRid == rid && ho == hn && (!ho || ok == nk)) continue;
        if (ho) ix->tree->erase(ok, rid.pack());
        if (hn) ix->tree->insert(nk, newRid.pack());
    }
    return newRid;
}

void Database::eraseRow(TableHandle& t, RowId rid, const Row& row) {
    for (IndexHandle* ix : t.indexes) {
        int64_t key;
        if (ix->keyOf(row, key)) ix->tree->erase(key, rid.pack());
    }
    t.heap->erase(rid);
}

// ------------------------------------------------------------ constraints

// UNIQUE / PRIMARY KEY: `rows` must not repeat a key, nor match a stored row
// other than those being replaced (UPDATE). Only indexes on `changedCols`
// are checked when it is given.
void Database::checkUnique(TableHandle& t, const std::vector<Row>& rows, const std::unordered_set<uint64_t>* replaced,
                           const std::vector<size_t>* changedCols) {
    for (IndexHandle* ix : t.indexes) {
        if (!ix->info.unique) continue;
        if (changedCols) {
            bool touched = false;
            for (int c : ix->columns)
                touched |= std::find(changedCols->begin(), changedCols->end(), static_cast<size_t>(c)) != changedCols->end();
            if (!touched) continue;
        }
        std::unordered_set<std::string> batch;
        for (const Row& row : rows) {
            int64_t key;
            if (!ix->keyOf(row, key)) continue;  // NULLs never collide
            std::vector<Value> vals;
            std::string k;
            for (int c : ix->columns) {
                vals.push_back(row[static_cast<size_t>(c)]);
                k += valueKeyOrNull(row[static_cast<size_t>(c)]) + '\x1f';
            }
            if (!batch.insert(k).second) throw duplicateError(ix->info, vals);
            for (RowId other : lookupRows(t, *ix, row))
                if (!replaced || !replaced->count(other.pack())) throw duplicateError(ix->info, vals);
        }
    }
}

bool Database::parentHasKey(TableHandle& parent, size_t col, const Value& v) {
    Row keyRow(parent.schema.columns.size());
    keyRow[col] = v;
    if (IndexHandle* ix = singleColumnIndex(parent, col, false)) return !lookupRows(parent, *ix, keyRow).empty();
    const std::string want = valueKeyOrNull(v);
    bool found = false;
    scanRows(parent, AccessPlan{}, [&](RowId, Row& row) {
        found = valueKeyOrNull(row[col]) == want;
        return !found;
    });
    return found;
}

// FOREIGN KEY on the child side: every non-NULL value must exist in the parent.
void Database::checkForeignKeys(TableHandle& t, const std::vector<Row>& rows, const std::vector<size_t>* changedCols) {
    for (const ForeignKey& fk : t.schema.foreignKeys) {
        const size_t col = static_cast<size_t>(t.schema.findColumn(fk.column));
        if (changedCols && std::find(changedCols->begin(), changedCols->end(), col) == changedCols->end()) continue;
        TableHandle& parent = table(fk.refTable);
        const size_t pcol = static_cast<size_t>(parent.schema.findColumn(fk.refColumn));
        std::unordered_set<std::string> batchParents;  // self-reference: rows of the same statement count
        if (&parent == &t)
            for (const Row& r : rows) batchParents.insert(valueKeyOrNull(r[pcol]));
        for (const Row& row : rows) {
            const Value& v = row[col];
            if (v.isNull()) continue;
            if (batchParents.count(valueKeyOrNull(v))) continue;
            if (!parentHasKey(parent, pcol, v))
                throw DbError("Foreign key violation: " + t.schema.name + "." + fk.column + " = " + v.toSqlLiteral() +
                              " has no matching row in " + fk.refTable + "(" + fk.refColumn + ") (constraint " +
                              fk.name + ")");
        }
    }
}

// FOREIGN KEY on the parent side of UPDATE: a referenced value may not change
// while child rows still use it.
void Database::checkReferencedUpdate(TableHandle& t, const RowSet& targets, const std::vector<Row>& newRows) {
    for (auto& [childName, child] : tables_) {
        for (const ForeignKey& fk : child->schema.foreignKeys) {
            if (fk.refTable != t.schema.name) continue;
            const size_t pcol = static_cast<size_t>(t.schema.findColumn(fk.refColumn));
            const size_t ccol = static_cast<size_t>(child->schema.findColumn(fk.column));
            std::unordered_set<std::string> stillThere;
            for (const Row& nr : newRows) stillThere.insert(valueKeyOrNull(nr[pcol]));
            std::map<std::string, Value> gone;
            for (size_t i = 0; i < targets.size(); ++i) {
                const Value& ov = targets[i].second[pcol];
                if (ov.isNull()) continue;
                const std::string k = valueKeyOrNull(ov);
                if (!stillThere.count(k)) gone.emplace(k, ov);
            }
            if (gone.empty()) continue;
            std::unordered_set<uint64_t> updated;
            if (child.get() == &t)
                for (const auto& tr : targets) updated.insert(tr.first.pack());
            scanRows(*child, AccessPlan{}, [&](RowId rid, Row& row) {
                if (updated.count(rid.pack())) return true;
                auto g = gone.find(valueKeyOrNull(row[ccol]));
                if (g != gone.end())
                    throw DbError("Cannot change " + t.schema.name + "." + fk.refColumn + " = " +
                                  g->second.toSqlLiteral() + ": it is still referenced by " + childName + "." +
                                  fk.column + " (constraint " + fk.name + ")");
                return true;
            });
        }
    }
}

// DELETE with ON DELETE RESTRICT / CASCADE / SET NULL. First the full set of
// changes is worked out (cascades may reach further tables, or the same table
// again), then RESTRICT is checked against it, and only then is anything
// written. Returns the number of rows deleted from `t` by the statement itself.
uint64_t Database::deleteWithReferences(TableHandle& t, RowSet targets, std::string& cascadeNote) {
    struct Change {
        std::map<uint64_t, Row> deleted;                           // rid -> row
        std::map<uint64_t, std::pair<Row, std::set<size_t>>> nulled;  // rid -> row, columns set to NULL
    };
    std::map<std::string, Change> changes;
    struct Blocker {
        std::string table;
        uint64_t rid;
        std::string message;
    };
    std::vector<Blocker> blockers;

    const uint64_t direct = targets.size();
    std::deque<std::pair<std::string, RowSet>> work;
    for (const auto& tr : targets) changes[t.schema.name].deleted.emplace(tr.first.pack(), tr.second);
    work.emplace_back(t.schema.name, std::move(targets));

    uint64_t cascaded = 0, setNull = 0;
    while (!work.empty()) {
        auto [parentName, batch] = std::move(work.front());
        work.pop_front();
        TableHandle& parent = table(parentName);
        for (auto& [childName, child] : tables_) {
            for (const ForeignKey& fk : child->schema.foreignKeys) {
                if (fk.refTable != parentName) continue;
                const size_t pcol = static_cast<size_t>(parent.schema.findColumn(fk.refColumn));
                const size_t ccol = static_cast<size_t>(child->schema.findColumn(fk.column));
                std::map<std::string, Value> keys;
                for (const auto& [rid, row] : batch)
                    if (!row[pcol].isNull()) keys.emplace(valueKeyOrNull(row[pcol]), row[pcol]);
                if (keys.empty()) continue;
                RowSet next;
                Change& ch = changes[childName];
                scanRows(*child, AccessPlan{}, [&](RowId rid, Row& row) {
                    auto k = keys.find(valueKeyOrNull(row[ccol]));
                    if (k == keys.end() || ch.deleted.count(rid.pack())) return true;
                    switch (fk.onDelete) {
                        case FkAction::Restrict:
                            blockers.push_back({childName, rid.pack(),
                                                "Cannot delete from " + parentName + ": " + fk.refColumn + " = " +
                                                    k->second.toSqlLiteral() + " is still referenced by " + childName +
                                                    "." + fk.column + " (constraint " + fk.name +
                                                    "; use ON DELETE CASCADE or SET NULL, or delete the child rows first)"});
                            break;
                        case FkAction::Cascade:
                            ch.deleted.emplace(rid.pack(), row);
                            next.emplace_back(rid, row);
                            ++cascaded;
                            break;
                        case FkAction::SetNull: {
                            auto& entry = ch.nulled[rid.pack()];
                            if (entry.second.empty()) {
                                entry.first = row;
                                ++setNull;
                            }
                            entry.second.insert(ccol);
                            break;
                        }
                    }
                    return true;
                });
                if (!next.empty()) work.emplace_back(childName, std::move(next));
            }
        }
    }
    for (const Blocker& b : blockers)
        if (!changes[b.table].deleted.count(b.rid)) throw DbError(b.message);

    // Apply: SET NULL updates first (rows that are also deleted are skipped).
    for (auto& [name, ch] : changes) {
        TableHandle& tt = table(name);
        for (auto& [rid, entry] : ch.nulled) {
            if (ch.deleted.count(rid)) continue;
            Row nr = entry.first;
            for (size_t c : entry.second) nr[c] = coerceForColumn(Value::Null(), tt.schema.columns[c]);
            writeUpdate(tt, RowId::unpack(rid), entry.first, nr, serializeRow(nr, tt.schema.columns));
        }
    }
    for (auto& [name, ch] : changes) {
        TableHandle& tt = table(name);
        for (const auto& [rid, row] : ch.deleted) eraseRow(tt, RowId::unpack(rid), row);
    }
    if (cascaded || setNull) {
        cascadeNote = " (";
        if (cascaded) cascadeNote += countOf(cascaded, "related row") + " deleted by ON DELETE CASCADE";
        if (cascaded && setNull) cascadeNote += ", ";
        if (setNull) cascadeNote += countOf(setNull, "related row") + " set to NULL";
        cascadeNote += ")";
    }
    return direct;
}

// -------------------------------------------------------------------- DML

QueryResult Database::execInsert(InsertStmt& s) {
    TableHandle& t = table(s.table);
    const std::vector<Column>& cols = t.schema.columns;

    std::vector<size_t> target;  // value position -> column position
    if (s.columns.empty()) {
        for (size_t i = 0; i < cols.size(); ++i) target.push_back(i);
    } else {
        std::set<std::string> seen;
        for (const std::string& name : s.columns) {
            int idx = t.schema.findColumn(name);
            if (idx < 0) throw DbError("Unknown column '" + name + "' in table '" + s.table + "'");
            if (!seen.insert(name).second) throw DbError("Column '" + name + "' specified twice");
            target.push_back(static_cast<size_t>(idx));
        }
    }

    QueryExecutor executor(*this);
    std::vector<Row> values;
    if (s.select) {
        // INSERT ... SELECT: the query runs completely before any row is written,
        // so it never sees the rows it inserts.
        values = executor.rowsOf(*s.select);
        for (const Row& v : values)
            if (v.size() != target.size())
                throw DbError("INSERT ... SELECT returns " + std::to_string(v.size()) + " columns but " +
                              std::to_string(target.size()) + " are expected");
    } else {
        const Scope empty;
        BindContext bc;
        bc.scope = &empty;
        EvalContext ctx;
        const Row none;
        ctx.row = &none;
        ctx.bind = &bc;
        ctx.runner = &executor;
        for (auto& exprs : s.rows) {
            if (exprs.size() != target.size())
                throw DbError("Column count doesn't match value count (expected " + std::to_string(target.size()) +
                              ", got " + std::to_string(exprs.size()) + ")");
            Row v;
            for (ExprPtr& e : exprs) {
                if (containsColumnRef(*e)) throw DbError("Column references are not allowed in VALUES");
                if (containsAggregate(*e)) throw DbError("Aggregate functions are not allowed in VALUES");
                bindExpr(*e, bc);
                v.push_back(evalExpr(*e, ctx));
            }
            values.push_back(std::move(v));
        }
    }
    QueryResult r = insertRows(t, target, std::move(values));
    r.rowsExamined = executor.rowsExamined();
    return r;
}

// Writes rows given as values for the `target` columns; the other columns
// get their DEFAULT (or NULL).
QueryResult Database::insertRows(TableHandle& t, const std::vector<size_t>& target, std::vector<Row> values) {
    const std::vector<Column>& cols = t.schema.columns;
    // Phase 1: type-check and encode every row before writing any, so a bad
    // row does not leave the statement half applied.
    std::vector<Row> rows;
    std::vector<std::string> records;
    for (Row& v : values) {
        Row row(cols.size());
        std::vector<bool> given(cols.size(), false);
        for (size_t i = 0; i < target.size(); ++i) {
            row[target[i]] = std::move(v[i]);
            given[target[i]] = true;
        }
        for (size_t c = 0; c < cols.size(); ++c) {
            if (!given[c] && cols[c].hasDefault) row[c] = cols[c].defaultValue;
            row[c] = coerceForColumn(row[c], cols[c]);
        }
        records.push_back(serializeRow(row, cols));
        if (records.back().size() > HeapFile::MAX_RECORD_SIZE)
            throw DbError("Row too large (" + std::to_string(records.back().size()) + " bytes, max " +
                          std::to_string(HeapFile::MAX_RECORD_SIZE) + ")");
        rows.push_back(std::move(row));
    }

    // Phase 2: constraints (against the table and within the batch).
    checkUnique(t, rows, nullptr, nullptr);
    checkForeignKeys(t, rows, nullptr);

    // Phase 3: write rows and index entries.
    for (size_t i = 0; i < rows.size(); ++i) {
        RowId rid = t.heap->insert(records[i]);
        for (IndexHandle* ix : t.indexes) {
            int64_t key;
            if (ix->keyOf(rows[i], key)) ix->tree->insert(key, rid.pack());
        }
    }
    QueryResult r;
    r.rowsAffected = rows.size();
    r.message = countOf(rows.size(), "row") + " inserted.";
    return r;
}

// ----------------------------------------------------------------- SELECT

// SELECT (with joins, subqueries, GROUP BY, CTEs, windows, ...) runs in the
// query executor; see engine/executor.h.
QueryResult Database::execSelect(SelectStmt& s) { return QueryExecutor(*this).run(s); }

QueryResult Database::execUpdate(UpdateStmt& s) {
    TableHandle& t = table(s.table);
    const std::vector<Column>& cols = t.schema.columns;
    const Scope scope = Scope::forTable(t.schema, "");
    BindContext bc;
    bc.scope = &scope;
    QueryExecutor executor(*this);
    EvalContext ctx;
    ctx.bind = &bc;
    ctx.runner = &executor;
    if (s.where) {
        if (containsAggregate(*s.where)) throw DbError("Aggregate functions are not allowed in WHERE");
        bindExpr(*s.where, bc);
    }

    std::vector<size_t> setCols;
    std::set<size_t> seen;
    for (Assignment& a : s.assignments) {
        int idx = t.schema.findColumn(a.column);
        if (idx < 0) throw DbError("Unknown column '" + a.column + "' in table '" + s.table + "'");
        if (!seen.insert(static_cast<size_t>(idx)).second) throw DbError("Column '" + a.column + "' assigned twice");
        if (containsAggregate(*a.value)) throw DbError("Aggregate functions are not allowed in SET");
        bindExpr(*a.value, bc);
        setCols.push_back(static_cast<size_t>(idx));
    }

    // Phase 1: collect matching rows first (never modify while scanning).
    const AccessPlan plan = planFor(t, s.where.get());
    RowSet targets;
    QueryResult r;
    r.accessPath = describeAccess(plan, t.schema);
    r.rowsExamined = scanRows(t, plan, [&](RowId rid, Row& row) {
        ctx.row = &row;
        if (!s.where || isTrue(evalExpr(*s.where, ctx))) targets.emplace_back(rid, std::move(row));
        return true;
    });

    // Phase 2: compute new rows (expressions see the OLD row values).
    std::vector<Row> newRows;
    std::vector<std::string> records;
    for (const auto& [rid, oldRow] : targets) {
        Row nr = oldRow;
        ctx.row = &oldRow;
        for (size_t i = 0; i < setCols.size(); ++i)
            nr[setCols[i]] = coerceForColumn(evalExpr(*s.assignments[i].value, ctx), cols[setCols[i]]);
        records.push_back(serializeRow(nr, cols));
        if (records.back().size() > HeapFile::MAX_RECORD_SIZE) throw DbError("Updated row is too large");
        newRows.push_back(std::move(nr));
    }

    // Phase 3: constraints against the final state of the table.
    std::unordered_set<uint64_t> targetRids;
    for (const auto& tr : targets) targetRids.insert(tr.first.pack());
    checkUnique(t, newRows, &targetRids, &setCols);
    checkForeignKeys(t, newRows, &setCols);
    checkReferencedUpdate(t, targets, newRows);

    // Phase 4: apply.
    for (size_t i = 0; i < targets.size(); ++i) writeUpdate(t, targets[i].first, targets[i].second, newRows[i], records[i]);
    r.rowsExamined += executor.rowsExamined();
    r.rowsAffected = targets.size();
    r.message = countOf(targets.size(), "row") + " updated.";
    return r;
}

QueryResult Database::execDelete(DeleteStmt& s) {
    TableHandle& t = table(s.table);
    const Scope scope = Scope::forTable(t.schema, "");
    BindContext bc;
    bc.scope = &scope;
    QueryExecutor executor(*this);
    EvalContext ctx;
    ctx.bind = &bc;
    ctx.runner = &executor;
    if (s.where) {
        if (containsAggregate(*s.where)) throw DbError("Aggregate functions are not allowed in WHERE");
        bindExpr(*s.where, bc);
    }

    const AccessPlan plan = planFor(t, s.where.get());
    RowSet targets;
    QueryResult r;
    r.accessPath = describeAccess(plan, t.schema);
    r.rowsExamined = scanRows(t, plan, [&](RowId rid, Row& row) {
        ctx.row = &row;
        if (!s.where || isTrue(evalExpr(*s.where, ctx))) targets.emplace_back(rid, std::move(row));
        return true;
    });
    r.rowsExamined += executor.rowsExamined();

    std::string note;
    const uint64_t n = deleteWithReferences(t, std::move(targets), note);
    r.rowsAffected = n;
    r.message = countOf(n, "row") + " deleted" + note + ".";
    return r;
}

// ------------------------------------------------------------ metadata

QueryResult Database::execShowTables(bool views) {
    QueryResult r;
    if (views) {
        r.columns = {"view", "definition"};
        for (const auto& [name, sql] : catalog_.views) r.rows.push_back({Value::Text(name), Value::Text(sql)});
        return r;
    }
    r.columns = {"table", "columns", "rows"};
    for (const auto& [name, t] : tables_)
        r.rows.push_back({Value::Text(name), Value::Int(static_cast<int64_t>(t->schema.columns.size())),
                          Value::Int(static_cast<int64_t>(t->heap->rowCount()))});
    return r;
}

QueryResult Database::execShowIndexes() {
    QueryResult r;
    r.columns = {"index", "table", "column", "unique", "entries", "height"};
    for (const auto& [name, ix] : indexes_)
        r.rows.push_back({Value::Text(name), Value::Text(ix->info.table), Value::Text(joinNames(ix->info.keyColumns())),
                          Value::Text(ix->info.unique ? "YES" : "NO"),
                          Value::Int(static_cast<int64_t>(ix->tree->size())),
                          Value::Int(static_cast<int64_t>(ix->tree->height()))});
    return r;
}

// ------------------------------------------------------------------ views

namespace {

SelectStmt parseViewQuery(const std::string& name, const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    if (stmts.size() != 1 || !std::holds_alternative<SelectStmt>(stmts[0]))
        throw DbError("View '" + name + "' must be defined by a single SELECT");
    SelectStmt q = std::move(std::get<SelectStmt>(stmts[0]));
    if (q.explain) throw DbError("A view cannot be defined by EXPLAIN");
    return q;
}

}  // namespace

QueryResult Database::execCreateView(CreateViewStmt& s) {
    if (tables_.count(s.name)) throw DbError("A table named '" + s.name + "' already exists");
    const bool exists = catalog_.views.count(s.name) > 0;
    if (exists && !s.orReplace) throw DbError("View '" + s.name + "' already exists (use CREATE OR REPLACE VIEW)");
    // Check the query now (unknown tables or columns, type errors) without
    // reading its rows; a view may not use itself.
    std::string previous;
    if (exists) {
        previous = catalog_.views[s.name];
        catalog_.views.erase(s.name);
    }
    try {
        SelectStmt q = parseViewQuery(s.name, s.sql);
        q.explain = true;
        QueryExecutor(*this).run(q);
        std::vector<std::string> labels;
        SelectStmt probe = parseViewQuery(s.name, s.sql);
        probe.limit = 0;
        QueryExecutor(*this).rowsOf(probe, &labels);
        std::set<std::string> seen;
        for (const std::string& l : labels)
            if (!seen.insert(l).second)
                throw DbError("View '" + s.name + "' would have two columns named '" + l + "' (use AS to rename one)");
    } catch (...) {
        if (exists) catalog_.views[s.name] = previous;
        throw;
    }
    catalog_.views[s.name] = s.sql;
    catalog_.save();
    QueryResult r;
    r.message = "View '" + s.name + "' " + (exists ? "replaced." : "created.");
    return r;
}

QueryResult Database::execDropView(DropViewStmt& s) {
    QueryResult r;
    if (!catalog_.views.count(s.name)) {
        if (s.ifExists) {
            r.message = "View '" + s.name + "' does not exist (skipped).";
            return r;
        }
        throw DbError("View '" + s.name + "' does not exist");
    }
    catalog_.views.erase(s.name);
    catalog_.save();
    r.message = "View '" + s.name + "' dropped.";
    return r;
}

// ------------------------------------------------------ prepared statements

QueryResult Database::execPrepare(PrepareStmt& s) {
    Parser parser(s.sql);
    std::vector<Statement> stmts = parser.parseAll();
    if (stmts.size() != 1) throw DbError("PREPARE expects exactly one statement");
    const Statement& inner = stmts[0];
    if (std::holds_alternative<PrepareStmt>(inner) || std::holds_alternative<ExecuteStmt>(inner) ||
        std::holds_alternative<DeallocateStmt>(inner))
        throw DbError("Cannot prepare a " + statementKind(inner) + " statement");
    const bool replaced = prepared_.count(s.name) > 0;
    prepared_[s.name] = Prepared{s.sql, parser.paramCount()};
    QueryResult r;
    r.message = "Statement '" + s.name + "' prepared with " +
                countOf(static_cast<uint64_t>(parser.paramCount()), "parameter") +
                (replaced ? " (replacing the old one)." : ".");
    return r;
}

QueryResult Database::execExecute(ExecuteStmt& s) {
    auto it = prepared_.find(s.name);
    if (it == prepared_.end()) throw DbError("Prepared statement '" + s.name + "' does not exist");
    const Prepared& p = it->second;
    if (static_cast<int>(s.params.size()) != p.params)
        throw DbError("Prepared statement '" + s.name + "' expects " +
                      countOf(static_cast<uint64_t>(p.params), "parameter") + ", got " +
                      std::to_string(s.params.size()));
    std::vector<Value> values;
    for (ExprPtr& e : s.params) {
        if (containsColumnRef(*e)) throw DbError("EXECUTE parameters must be constant values");
        values.push_back(evalExpr(*e, Row{}));
    }
    std::vector<Statement> stmts = Parser(p.sql, &values).parseAll();
    if (stmts.size() != 1) throw DbError("Prepared statement '" + s.name + "' is invalid");
    if (executeDepth_ > 0) throw DbError("EXECUTE cannot be nested");
    ++executeDepth_;
    try {
        QueryResult r = executeStatement(stmts[0]);
        --executeDepth_;
        return r;
    } catch (...) {
        --executeDepth_;
        throw;
    }
}

QueryResult Database::execDeallocate(DeallocateStmt& s) {
    if (!prepared_.erase(s.name)) throw DbError("Prepared statement '" + s.name + "' does not exist");
    QueryResult r;
    r.message = "Statement '" + s.name + "' deallocated.";
    return r;
}

// --------------------------------------------------------------- DESCRIBE

QueryResult Database::execDescribe(DescribeStmt& s) {
    auto view = catalog_.views.find(s.table);
    if (view != catalog_.views.end() && !tables_.count(s.table)) {
        SelectStmt q = parseViewQuery(s.table, view->second);
        q.limit = 0;
        std::vector<std::string> labels;
        QueryExecutor(*this).rowsOf(q, &labels);
        QueryResult r;
        r.columns = {"column", "type", "nullable", "key"};
        for (const std::string& l : labels)
            r.rows.push_back({Value::Text(l), Value::Text("ANY"), Value::Text("YES"), Value::Text("VIEW")});
        return r;
    }
    TableHandle& t = table(s.table);
    QueryResult r;
    r.columns = {"column", "type", "nullable", "key"};
    for (size_t i = 0; i < t.schema.columns.size(); ++i) {
        const Column& c = t.schema.columns[i];
        std::string key;
        if (c.primaryKey) key = "PRI";
        else if (c.unique) key = "UNI";
        else
            for (IndexHandle* ix : t.indexes)
                if (ix->column == static_cast<int>(i)) key = ix->info.unique && ix->columns.size() == 1 ? "UNI" : "MUL";
        for (const ForeignKey& fk : t.schema.foreignKeys)
            if (fk.column == c.name) key += (key.empty() ? "" : ",") + std::string("FK");
        r.rows.push_back({Value::Text(c.name), Value::Text(dataTypeName(c.type)),
                          Value::Text(c.notNull ? "NO" : "YES"), Value::Text(key)});
    }
    return r;
}

}  // namespace minidb
