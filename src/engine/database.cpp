#include "engine/database.h"

#include <algorithm>
#include <map>
#include <filesystem>
#include <set>
#include <unordered_set>

#include "engine/expression.h"
#include "engine/join.h"
#include "sql/parser.h"
#include "storage/record.h"

namespace fs = std::filesystem;

namespace minidb {

namespace {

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

bool sameKey(const Value& a, const Value& b) {
    if (a.isNull() || b.isNull()) return a.isNull() && b.isNull();
    return a.asInt() == b.asInt();
}

std::string countOf(uint64_t n, const char* noun) {
    return std::to_string(n) + " " + noun + (n == 1 ? "" : "s");
}

DbError duplicateError(const IndexInfo& ix, int64_t key) {
    return DbError("Duplicate value " + std::to_string(key) + " for unique column '" + ix.column + "' (index " +
                   ix.name + ")");
}

}  // namespace

// ----------------------------------------------------------- open / close

Database::Database(const std::string& dataDir) : dir_(dataDir) {
    std::error_code ec;
    fs::create_directories(dir_, ec);
    if (!fs::is_directory(dir_)) throw DbError("cannot create data directory '" + dir_ + "'");
    lock_ = std::make_unique<DirectoryLock>(dir_);
    catalog_.load((fs::path(dir_) / "catalog.dat").string());
    for (const auto& [name, schema] : catalog_.tables) openTable(schema);
    for (const auto& [name, info] : catalog_.indexes) openIndex(info);
}

Database::~Database() {
    try {
        flush();
    } catch (...) {
    }
}

std::string Database::tablePath(const std::string& name) const { return (fs::path(dir_) / (name + ".tbl")).string(); }
std::string Database::indexPath(const std::string& name) const { return (fs::path(dir_) / (name + ".idx")).string(); }

void Database::openTable(const TableSchema& schema) {
    auto h = std::make_unique<TableHandle>();
    h->schema = schema;
    h->heap = std::make_unique<HeapFile>(tablePath(schema.name));
    tables_[schema.name] = std::move(h);
}

void Database::openIndex(const IndexInfo& info) {
    TableHandle& t = table(info.table);
    auto ih = std::make_unique<IndexHandle>();
    ih->info = info;
    ih->column = t.schema.findColumn(info.column);
    if (ih->column < 0) throw DbError("corrupt catalog: index '" + info.name + "' on unknown column");
    ih->tree = std::make_unique<BPlusTree>(indexPath(info.name));
    t.indexes.push_back(ih.get());
    indexes_[info.name] = std::move(ih);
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

QueryResult Database::executeStatement(Statement& stmt) {
    if (auto* s = std::get_if<CreateTableStmt>(&stmt)) return execCreateTable(*s);
    if (auto* s = std::get_if<DropTableStmt>(&stmt)) return execDropTable(*s);
    if (auto* s = std::get_if<CreateIndexStmt>(&stmt)) return execCreateIndex(*s);
    if (auto* s = std::get_if<DropIndexStmt>(&stmt)) return execDropIndex(*s);
    if (auto* s = std::get_if<InsertStmt>(&stmt)) return execInsert(*s);
    if (auto* s = std::get_if<SelectStmt>(&stmt)) return execSelect(*s);
    if (auto* s = std::get_if<UpdateStmt>(&stmt)) return execUpdate(*s);
    if (auto* s = std::get_if<DeleteStmt>(&stmt)) return execDelete(*s);
    if (std::holds_alternative<ShowTablesStmt>(stmt)) return execShowTables();
    if (std::holds_alternative<ShowIndexesStmt>(stmt)) return execShowIndexes();
    if (auto* s = std::get_if<DescribeStmt>(&stmt)) return execDescribe(*s);
    throw DbError(statementKind(stmt) + " must be run through a Workspace (database-level command)");
}

// -------------------------------------------------------------------- DDL

QueryResult Database::execCreateTable(CreateTableStmt& s) {
    QueryResult r;
    if (tables_.count(s.table)) {
        if (s.ifNotExists) {
            r.message = "Table '" + s.table + "' already exists (skipped).";
            return r;
        }
        throw DbError("Table '" + s.table + "' already exists");
    }

    TableSchema schema;
    schema.name = s.table;
    std::set<std::string> names;
    int pkCount = 0;
    for (Column c : s.columns) {
        if (!names.insert(c.name).second) throw DbError("Duplicate column name '" + c.name + "'");
        if (c.primaryKey) {
            ++pkCount;
            c.notNull = true;
            c.unique = false;  // implied by the primary key
        }
        if ((c.primaryKey || c.unique) && c.type != DataType::Int)
            throw DbError("PRIMARY KEY / UNIQUE on column '" + c.name +
                          "' requires type INT (B+ tree keys are 64-bit integers)");
        schema.columns.push_back(c);
    }
    if (pkCount > 1) throw DbError("A table can have only one PRIMARY KEY column");

    std::vector<IndexInfo> autoIndexes;
    for (const Column& c : schema.columns) {
        if (c.primaryKey) autoIndexes.push_back({"pk_" + s.table, s.table, c.name, true});
        if (c.unique) autoIndexes.push_back({"uq_" + s.table + "_" + c.name, s.table, c.name, true});
    }
    for (const IndexInfo& ix : autoIndexes)
        if (indexes_.count(ix.name)) throw DbError("Index name '" + ix.name + "' is already in use");

    std::error_code ec;
    fs::remove(tablePath(s.table), ec);  // leftover file from an earlier crash
    catalog_.tables[s.table] = schema;
    openTable(schema);
    for (const IndexInfo& ix : autoIndexes) {
        fs::remove(indexPath(ix.name), ec);
        catalog_.indexes[ix.name] = ix;
        openIndex(ix);
    }
    catalog_.save();
    r.message = "Table '" + s.table + "' created.";
    return r;
}

QueryResult Database::execDropTable(DropTableStmt& s) {
    QueryResult r;
    if (!tables_.count(s.table)) {
        if (s.ifExists) {
            r.message = "Table '" + s.table + "' does not exist (skipped).";
            return r;
        }
        throw DbError("Table '" + s.table + "' does not exist");
    }
    std::vector<std::string> indexNames;
    for (IndexHandle* ix : table(s.table).indexes) indexNames.push_back(ix->info.name);

    std::error_code ec;
    for (const std::string& name : indexNames) {
        indexes_.erase(name);  // closes the file
        catalog_.indexes.erase(name);
        fs::remove(indexPath(name), ec);
    }
    tables_.erase(s.table);
    catalog_.tables.erase(s.table);
    fs::remove(tablePath(s.table), ec);
    catalog_.save();
    r.message = "Table '" + s.table + "' dropped.";
    return r;
}

QueryResult Database::execCreateIndex(CreateIndexStmt& s) {
    TableHandle& t = table(s.table);
    if (indexes_.count(s.name)) throw DbError("Index '" + s.name + "' already exists");
    const int col = t.schema.findColumn(s.column);
    if (col < 0) throw DbError("Unknown column '" + s.column + "' in table '" + s.table + "'");
    if (t.schema.columns[static_cast<size_t>(col)].type != DataType::Int)
        throw DbError("Indexes are only supported on INT columns");

    IndexInfo info{s.name, s.table, s.column, s.unique};
    std::error_code ec;
    fs::remove(indexPath(s.name), ec);

    // Build the index from the existing rows.
    uint64_t entries = 0;
    std::string buildError;
    {
        BPlusTree tree(indexPath(s.name));
        try {
            t.heap->scan([&](RowId rid, const char* data, size_t len) {
                Row row = deserializeRow(data, len, t.schema.columns);
                const Value& v = row[static_cast<size_t>(col)];
                if (v.isNull()) return true;
                if (s.unique && tree.containsKey(v.asInt())) {
                    buildError = std::string("Cannot create unique index: ") + duplicateError(info, v.asInt()).what();
                    return false;
                }
                tree.insert(v.asInt(), rid.pack());
                ++entries;
                return true;
            });
        } catch (const std::exception& e) {
            buildError = std::string("Failed to build index: ") + e.what();
        }
    }  // the tree file is closed here
    if (!buildError.empty()) {
        fs::remove(indexPath(s.name), ec);
        throw DbError(buildError);
    }
    catalog_.indexes[s.name] = info;
    openIndex(info);
    catalog_.save();

    QueryResult r;
    r.message = "Index '" + s.name + "' created on " + s.table + "(" + s.column + ") with " +
                (entries == 1 ? std::string("1 entry.") : std::to_string(entries) + " entries.");
    return r;
}

QueryResult Database::execDropIndex(DropIndexStmt& s) {
    auto it = indexes_.find(s.name);
    if (it == indexes_.end()) throw DbError("Index '" + s.name + "' does not exist");
    IndexHandle* ix = it->second.get();
    TableHandle& t = table(ix->info.table);
    const Column& c = t.schema.columns[static_cast<size_t>(ix->column)];
    if ((c.primaryKey && s.name == "pk_" + t.schema.name) || (c.unique && s.name == "uq_" + t.schema.name + "_" + c.name))
        throw DbError("Index '" + s.name + "' enforces a PRIMARY KEY/UNIQUE constraint and cannot be dropped");

    t.indexes.erase(std::remove(t.indexes.begin(), t.indexes.end(), ix), t.indexes.end());
    indexes_.erase(it);
    catalog_.indexes.erase(s.name);
    std::error_code ec;
    fs::remove(indexPath(s.name), ec);
    catalog_.save();
    QueryResult r;
    r.message = "Index '" + s.name + "' dropped.";
    return r;
}

// ------------------------------------------------------------ row access

AccessPlan Database::planFor(TableHandle& t, const Expr* where) {
    std::vector<IndexCandidate> candidates;
    for (IndexHandle* ix : t.indexes) candidates.push_back({ix->info.name, ix->column, ix->info.unique});
    return choosePlan(where, candidates);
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

    // Phase 1: evaluate, type-check and encode every row before writing any,
    // so a bad row does not leave the statement half applied.
    std::vector<Row> rows;
    std::vector<std::string> records;
    for (auto& exprs : s.rows) {
        if (exprs.size() != target.size())
            throw DbError("Column count doesn't match value count (expected " + std::to_string(target.size()) +
                          ", got " + std::to_string(exprs.size()) + ")");
        Row row(cols.size());
        for (size_t i = 0; i < exprs.size(); ++i) {
            if (containsColumnRef(*exprs[i])) throw DbError("Column references are not allowed in VALUES");
            row[target[i]] = evalExpr(*exprs[i], Row{});
        }
        for (size_t c = 0; c < cols.size(); ++c) row[c] = coerceForColumn(row[c], cols[c]);
        records.push_back(serializeRow(row, cols));
        if (records.back().size() > HeapFile::MAX_RECORD_SIZE)
            throw DbError("Row too large (" + std::to_string(records.back().size()) + " bytes, max " +
                          std::to_string(HeapFile::MAX_RECORD_SIZE) + ")");
        rows.push_back(std::move(row));
    }

    // Phase 2: unique constraints (against the table and within the batch).
    for (IndexHandle* ix : t.indexes) {
        if (!ix->info.unique) continue;
        std::unordered_set<int64_t> batchKeys;
        for (const Row& row : rows) {
            const Value& v = row[static_cast<size_t>(ix->column)];
            if (v.isNull()) continue;
            if (!batchKeys.insert(v.asInt()).second || ix->tree->containsKey(v.asInt()))
                throw duplicateError(ix->info, v.asInt());
        }
    }

    // Phase 3: write rows and index entries.
    for (size_t i = 0; i < rows.size(); ++i) {
        RowId rid = t.heap->insert(records[i]);
        for (IndexHandle* ix : t.indexes) {
            const Value& v = rows[i][static_cast<size_t>(ix->column)];
            if (!v.isNull()) ix->tree->insert(v.asInt(), rid.pack());
        }
    }
    flushTable(t);

    QueryResult r;
    r.rowsAffected = rows.size();
    r.message = countOf(rows.size(), "row") + " inserted.";
    return r;
}

// ----------------------------------------------------------------- SELECT

namespace {

// One output column of a SELECT: a column position in the (combined) row, or
// an aggregate over one.
struct OutItem {
    AggFunc agg;
    bool star;      // COUNT(*)
    size_t column;  // unused for COUNT(*)
};

// The resolved shape of a SELECT: output columns, their labels and the sort keys.
struct SelectShape {
    std::vector<OutItem> out;
    std::vector<std::string> labels;
    bool hasAgg = false;
    std::vector<std::pair<size_t, bool>> order;  // row position, descending
};

SelectShape resolveSelectShape(const SelectStmt& s, const Scope& scope, bool joinQuery) {
    SelectShape sh;
    bool hasPlain = false;
    std::map<std::string, size_t> aliasToOut;
    for (const SelectItem& item : s.items) {
        if (item.agg == AggFunc::None && item.star) {  // * or t.*
            size_t first = 0, count = scope.width();
            if (!item.table.empty()) {
                const Scope::Source* src = scope.findSource(item.table);
                if (!src) throw DbError("Unknown table or alias '" + item.table + "' in " + item.table + ".*");
                first = src->first;
                count = src->count;
            }
            for (size_t c = first; c < first + count; ++c) {
                sh.out.push_back({AggFunc::None, false, c});
                const std::string& name = scope.columns()[c].name;
                // In a join, a name that exists in several tables is labelled t.name.
                sh.labels.push_back(joinQuery && scope.isDuplicateName(name) ? scope.qualifiedName(c) : name);
            }
            hasPlain = true;
            continue;
        }
        size_t col = 0;
        if (!item.star) col = scope.resolve(item.table, item.column);
        if ((item.agg == AggFunc::Sum || item.agg == AggFunc::Avg) && scope.columns()[col].type == DataType::Text)
            throw DbError(item.label() + " requires a numeric column");
        (item.agg == AggFunc::None ? hasPlain : sh.hasAgg) = true;
        sh.out.push_back({item.agg, item.star, col});
        sh.labels.push_back(item.label());
        if (!item.alias.empty()) aliasToOut[item.alias] = sh.out.size() - 1;
    }
    if (sh.hasAgg && hasPlain)
        throw DbError("Cannot mix aggregate functions and plain columns (GROUP BY is not supported)");

    for (const OrderItem& o : s.orderBy) {
        auto alias = o.table.empty() ? aliasToOut.find(o.column) : aliasToOut.end();
        if (alias != aliasToOut.end()) {  // ORDER BY <alias from the select list>
            const OutItem& it = sh.out[alias->second];
            if (it.agg != AggFunc::None) throw DbError("ORDER BY an aggregate is not supported (the result has one row)");
            sh.order.emplace_back(it.column, o.desc);
            continue;
        }
        try {
            sh.order.emplace_back(scope.resolve(o.table, o.column), o.desc);
        } catch (const DbError& e) {
            throw DbError(std::string(e.what()) + " (in ORDER BY)");
        }
    }
    return sh;
}

void sortRows(std::vector<Row>& rows, const std::vector<std::pair<size_t, bool>>& order) {
    if (order.empty()) return;
    std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
        for (const auto& [col, desc] : order) {
            const Value& x = a[col];
            const Value& y = b[col];
            int c;
            if (x.isNull() || y.isNull())
                c = x.isNull() == y.isNull() ? 0 : (x.isNull() ? -1 : 1);  // NULLs first
            else
                c = x.compare(y);
            if (c != 0) return desc ? c > 0 : c < 0;
        }
        return false;
    });
}

// Aggregates or projects the matching rows (already sorted) into `r`.
QueryResult finishSelect(const SelectShape& sh, std::vector<Row>& matched, const std::optional<int64_t>& limit,
                         const Scope& scope, QueryResult r) {
    if (sh.hasAgg) {
        Row result;
        for (const OutItem& o : sh.out) {
            if (o.agg == AggFunc::Count) {
                uint64_t n = 0;
                for (const Row& row : matched)
                    if (o.star || !row[o.column].isNull()) ++n;
                result.push_back(Value::Int(static_cast<int64_t>(n)));
                continue;
            }
            Value acc;
            uint64_t n = 0;
            double sum = 0;
            int64_t isum = 0;
            for (const Row& row : matched) {
                const Value& v = row[o.column];
                if (v.isNull()) continue;
                ++n;
                if (o.agg == AggFunc::Sum || o.agg == AggFunc::Avg) {
                    sum += v.asDouble();
                    if (v.isInt()) isum += v.asInt();
                } else if (acc.isNull() || (o.agg == AggFunc::Min ? v.compare(acc) < 0 : v.compare(acc) > 0)) {
                    acc = v;
                }
            }
            if (n == 0) {
                result.push_back(Value::Null());
            } else if (o.agg == AggFunc::Sum) {
                result.push_back(scope.columns()[o.column].type == DataType::Int ? Value::Int(isum) : Value::Double(sum));
            } else if (o.agg == AggFunc::Avg) {
                result.push_back(Value::Double(sum / static_cast<double>(n)));
            } else {
                result.push_back(acc);
            }
        }
        r.rows.push_back(std::move(result));
        if (limit && *limit == 0) r.rows.clear();
        return r;
    }

    if (limit && matched.size() > static_cast<size_t>(*limit)) matched.resize(static_cast<size_t>(*limit));
    r.rows.reserve(matched.size());
    for (Row& row : matched) {
        Row projected;
        projected.reserve(sh.out.size());
        for (const OutItem& o : sh.out) projected.push_back(row[o.column]);  // copy: t.col may appear twice
        r.rows.push_back(std::move(projected));
    }
    return r;
}

// EXPLAIN output: the access/join steps, then filter, aggregate, sort, limit.
QueryResult explainSelect(const std::vector<std::pair<std::string, std::string>>& steps, const SelectStmt& s,
                          bool hasAgg) {
    QueryResult e;
    e.columns = {"step", "detail"};
    for (const auto& [step, detail] : steps) e.rows.push_back({Value::Text(step), Value::Text(detail)});
    if (s.where) e.rows.push_back({Value::Text("filter"), Value::Text(exprToString(*s.where))});
    if (hasAgg) e.rows.push_back({Value::Text("aggregate"), Value::Text("single group over all matching rows")});
    if (!s.orderBy.empty()) {
        std::string desc;
        for (const OrderItem& o : s.orderBy)
            desc += (desc.empty() ? "" : ", ") + (o.table.empty() ? "" : o.table + ".") + o.column + (o.desc ? " DESC" : " ASC");
        e.rows.push_back({Value::Text("sort"), Value::Text(desc)});
    }
    if (s.limit) e.rows.push_back({Value::Text("limit"), Value::Text(std::to_string(*s.limit))});
    return e;
}

}  // namespace

QueryResult Database::execSelect(SelectStmt& s) {
    if (s.limit && *s.limit < 0) throw DbError("LIMIT must not be negative");
    if (!s.joins.empty()) return execJoinSelect(s);

    TableHandle& t = table(s.table);
    const Scope scope = Scope::forTable(t.schema, s.alias);
    if (s.where) bindExpr(*s.where, scope);
    const SelectShape sh = resolveSelectShape(s, scope, false);
    QueryResult r;
    r.columns = sh.labels;

    const AccessPlan plan = planFor(t, s.where.get());
    r.accessPath = describeAccess(plan, t.schema);
    if (s.explain) return explainSelect({{"access", r.accessPath}}, s, sh.hasAgg);

    // Fetch matching rows. Without ORDER BY / aggregates we can stop at LIMIT.
    const bool stopEarly = s.limit && sh.order.empty() && !sh.hasAgg;
    std::vector<Row> matched;
    if (!(stopEarly && *s.limit == 0)) {
        r.rowsExamined = scanRows(t, plan, [&](RowId, Row& row) {
            if (s.where && !isTrue(evalExpr(*s.where, row))) return true;
            matched.push_back(std::move(row));
            return !(stopEarly && matched.size() >= static_cast<size_t>(*s.limit));
        });
    }
    sortRows(matched, sh.order);
    return finishSelect(sh, matched, s.limit, scope, std::move(r));
}

// SELECT with JOINs. Tables are joined left to right: the rows produced so far
// (the "left" side) are joined with the next table (the "right" side). Each
// result row is the left row's values followed by the right row's values, so
// every column keeps one position that bindExpr() resolves in advance, and
// the existing evaluator, sorting and aggregation work unchanged.
QueryResult Database::execJoinSelect(SelectStmt& s) {
    // 1. The tables in FROM order and the layout of the combined row.
    struct Ref {
        TableHandle* t;
        std::string alias;
    };
    std::vector<Ref> refs{{&table(s.table), s.alias}};
    for (const JoinClause& j : s.joins) refs.push_back({&table(j.table), j.alias});
    Scope scope;
    for (const Ref& ref : refs) scope.addSource(ref.t->schema.name, ref.alias, ref.t->schema.columns);
    auto sourceName = [&](size_t i) {
        const Scope::Source& src = scope.sources()[i];
        return src.qualifier == src.table ? src.table : src.table + " " + src.qualifier;
    };

    // 2. Bind each ON condition. It may use the tables joined so far plus the
    //    new one (standard SQL), never a table that is joined later.
    std::vector<JoinMethod> methods;
    Scope prefix;
    prefix.addSource(refs[0].t->schema.name, refs[0].alias, refs[0].t->schema.columns);
    for (size_t k = 0; k < s.joins.size(); ++k) {
        const size_t leftWidth = prefix.width();
        prefix.addSource(refs[k + 1].t->schema.name, refs[k + 1].alias, refs[k + 1].t->schema.columns);
        JoinClause& j = s.joins[k];
        if (!j.on) {
            methods.push_back(JoinMethod{});  // CROSS JOIN: every combination
            continue;
        }
        try {
            bindExpr(*j.on, prefix);
        } catch (const DbError&) {
            ExprPtr probe = j.on->clone();
            bool usesLaterTable = true;
            try {
                bindExpr(*probe, scope);
            } catch (const DbError&) {
                usesLaterTable = false;
            }
            if (usesLaterTable)
                throw DbError(std::string("The ON condition of ") + joinTypeName(j.type) + " " + sourceName(k + 1) +
                              " uses a table that is joined later; ON may only use tables listed before it");
            throw;
        }
        methods.push_back(chooseJoinMethod(j.on.get(), leftWidth, prefix));
    }
    if (s.where) bindExpr(*s.where, scope);
    const SelectShape sh = resolveSelectShape(s, scope, true);

    QueryResult r;
    r.columns = sh.labels;
    r.accessPath = sourceName(0);
    for (size_t k = 0; k < s.joins.size(); ++k)
        r.accessPath += std::string(" ") + joinTypeName(s.joins[k].type) + " " + sourceName(k + 1) + " [" +
                        methods[k].describe() + "]";

    if (s.explain) {
        std::vector<std::pair<std::string, std::string>> steps;
        for (size_t i = 0; i < refs.size(); ++i) steps.emplace_back("scan", "FULL TABLE SCAN on " + sourceName(i));
        for (size_t k = 0; k < s.joins.size(); ++k) {
            const JoinClause& j = s.joins[k];
            std::string detail = std::string(joinTypeName(j.type)) + " " + sourceName(k + 1) + ": " + methods[k].describe();
            if (methods[k].hash)
                detail += " on " + scope.qualifiedName(methods[k].leftKey) + " = " + scope.qualifiedName(methods[k].rightKey);
            detail += j.on ? ", condition " + exprToString(*j.on) : " (every combination of rows)";
            steps.emplace_back("join", detail);
        }
        return explainSelect(steps, s, sh.hasAgg);
    }

    // 3. Read each table (a self join reads it twice) and join left to right.
    auto readAll = [&](TableHandle& t) {
        std::vector<Row> rows;
        r.rowsExamined += scanRows(t, AccessPlan{}, [&](RowId, Row& row) {
            rows.push_back(std::move(row));
            return true;
        });
        return rows;
    };
    std::vector<Row> current = readAll(*refs[0].t);
    size_t width = refs[0].t->schema.columns.size();
    for (size_t k = 0; k < s.joins.size(); ++k) {
        const std::vector<Row> right = readAll(*refs[k + 1].t);
        const size_t rightWidth = refs[k + 1].t->schema.columns.size();
        current = joinRows(current, width, right, rightWidth, s.joins[k].type, s.joins[k].on.get(), methods[k]);
        width += rightWidth;
    }

    // 4. WHERE runs after the joins (so it also sees the NULLs of outer joins),
    //    then sort / aggregate / LIMIT / project exactly as for one table.
    std::vector<Row> matched;
    if (s.where) {
        for (Row& row : current)
            if (isTrue(evalExpr(*s.where, row))) matched.push_back(std::move(row));
    } else {
        matched = std::move(current);
    }
    sortRows(matched, sh.order);
    return finishSelect(sh, matched, s.limit, scope, std::move(r));
}

QueryResult Database::execUpdate(UpdateStmt& s) {
    TableHandle& t = table(s.table);
    const std::vector<Column>& cols = t.schema.columns;
    if (s.where) bindExpr(*s.where, t.schema);

    std::vector<size_t> setCols;
    std::set<size_t> seen;
    for (Assignment& a : s.assignments) {
        int idx = t.schema.findColumn(a.column);
        if (idx < 0) throw DbError("Unknown column '" + a.column + "' in table '" + s.table + "'");
        if (!seen.insert(static_cast<size_t>(idx)).second) throw DbError("Column '" + a.column + "' assigned twice");
        bindExpr(*a.value, t.schema);
        setCols.push_back(static_cast<size_t>(idx));
    }

    // Phase 1: collect matching rows first (never modify while scanning).
    const AccessPlan plan = planFor(t, s.where.get());
    std::vector<std::pair<RowId, Row>> targets;
    QueryResult r;
    r.accessPath = describeAccess(plan, t.schema);
    r.rowsExamined = scanRows(t, plan, [&](RowId rid, Row& row) {
        if (!s.where || isTrue(evalExpr(*s.where, row))) targets.emplace_back(rid, std::move(row));
        return true;
    });

    // Phase 2: compute new rows (expressions see the OLD row values).
    std::vector<Row> newRows;
    std::vector<std::string> records;
    for (const auto& [rid, oldRow] : targets) {
        Row nr = oldRow;
        for (size_t i = 0; i < setCols.size(); ++i)
            nr[setCols[i]] = coerceForColumn(evalExpr(*s.assignments[i].value, oldRow), cols[setCols[i]]);
        records.push_back(serializeRow(nr, cols));
        if (records.back().size() > HeapFile::MAX_RECORD_SIZE) throw DbError("Updated row is too large");
        newRows.push_back(std::move(nr));
    }

    // Phase 3: unique constraints against the final state of the table.
    std::unordered_set<uint64_t> targetRids;
    for (const auto& tr : targets) targetRids.insert(tr.first.pack());
    for (IndexHandle* ix : t.indexes) {
        if (!ix->info.unique) continue;
        const size_t col = static_cast<size_t>(ix->column);
        if (std::find(setCols.begin(), setCols.end(), col) == setCols.end()) continue;
        std::unordered_set<int64_t> newKeys;
        for (const Row& nr : newRows) {
            if (nr[col].isNull()) continue;
            const int64_t key = nr[col].asInt();
            if (!newKeys.insert(key).second) throw duplicateError(ix->info, key);
            for (uint64_t other : ix->tree->find(key))
                if (!targetRids.count(other)) throw duplicateError(ix->info, key);
        }
    }

    // Phase 4: apply.
    for (size_t i = 0; i < targets.size(); ++i) {
        const RowId oldRid = targets[i].first;
        const Row& oldRow = targets[i].second;
        const RowId newRid = t.heap->update(oldRid, records[i]);
        for (IndexHandle* ix : t.indexes) {
            const size_t col = static_cast<size_t>(ix->column);
            const Value& ov = oldRow[col];
            const Value& nv = newRows[i][col];
            if (newRid == oldRid && sameKey(ov, nv)) continue;
            if (!ov.isNull()) ix->tree->erase(ov.asInt(), oldRid.pack());
            if (!nv.isNull()) ix->tree->insert(nv.asInt(), newRid.pack());
        }
    }
    flushTable(t);

    r.rowsAffected = targets.size();
    r.message = countOf(targets.size(), "row") + " updated.";
    return r;
}

QueryResult Database::execDelete(DeleteStmt& s) {
    TableHandle& t = table(s.table);
    if (s.where) bindExpr(*s.where, t.schema);

    const AccessPlan plan = planFor(t, s.where.get());
    std::vector<std::pair<RowId, Row>> targets;
    QueryResult r;
    r.accessPath = describeAccess(plan, t.schema);
    r.rowsExamined = scanRows(t, plan, [&](RowId rid, Row& row) {
        if (!s.where || isTrue(evalExpr(*s.where, row))) targets.emplace_back(rid, std::move(row));
        return true;
    });

    for (const auto& [rid, row] : targets) {
        for (IndexHandle* ix : t.indexes) {
            const Value& v = row[static_cast<size_t>(ix->column)];
            if (!v.isNull()) ix->tree->erase(v.asInt(), rid.pack());
        }
        t.heap->erase(rid);
    }
    flushTable(t);

    r.rowsAffected = targets.size();
    r.message = countOf(targets.size(), "row") + " deleted.";
    return r;
}

// ------------------------------------------------------------ metadata

QueryResult Database::execShowTables() {
    QueryResult r;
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
        r.rows.push_back({Value::Text(name), Value::Text(ix->info.table), Value::Text(ix->info.column),
                          Value::Text(ix->info.unique ? "YES" : "NO"),
                          Value::Int(static_cast<int64_t>(ix->tree->size())),
                          Value::Int(static_cast<int64_t>(ix->tree->height()))});
    return r;
}

QueryResult Database::execDescribe(DescribeStmt& s) {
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
                if (ix->column == static_cast<int>(i)) key = ix->info.unique ? "UNI" : "MUL";
        r.rows.push_back({Value::Text(c.name), Value::Text(dataTypeName(c.type)),
                          Value::Text(c.notNull ? "NO" : "YES"), Value::Text(key)});
    }
    return r;
}

}  // namespace minidb
