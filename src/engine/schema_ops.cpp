// Schema changes: CREATE / DROP TABLE, CREATE / DROP INDEX, ALTER TABLE,
// foreign key definitions and ANALYZE / SHOW STATS.
//
// DDL is not written to the WAL. It runs outside transactions, right after a
// checkpoint (see Database::prepareDdl), and the catalog is saved last, so a
// crash leaves either the old or the new definition.

#include <algorithm>
#include <filesystem>
#include <set>
#include <unordered_set>

#include "engine/database.h"
#include "engine/expression.h"
#include "storage/record.h"

namespace fs = std::filesystem;

namespace minidb {

using namespace dbdetail;

namespace {

std::string joinNames(const std::vector<std::string>& names, const char* sep = ", ") {
    std::string s;
    for (size_t i = 0; i < names.size(); ++i) s += (i ? sep : "") + names[i];
    return s;
}

// Indexes created for PRIMARY KEY / UNIQUE constraints.
bool isConstraintIndex(const IndexInfo& ix) {
    return ix.name == "pk_" + ix.table || (ix.unique && ix.name.rfind("uq_" + ix.table + "_", 0) == 0);
}

void removeFile(const std::string& path) {
    std::error_code ec;
    fs::remove(path, ec);
}

void renameFile(const std::string& from, const std::string& to) {
    std::error_code ec;
    fs::remove(to, ec);
    fs::rename(from, to, ec);
    if (ec) throw DbError("cannot rename '" + from + "' to '" + to + "': " + ec.message());
}

}  // namespace

// ---------------------------------------------------------------- indexes

void Database::validateIndex(const IndexInfo& info, const TableSchema& schema) const {
    std::set<std::string> seen;
    for (const std::string& c : info.keyColumns()) {
        if (schema.findColumn(c) < 0) throw DbError("Unknown column '" + c + "' in table '" + schema.name + "'");
        if (!seen.insert(c).second) throw DbError("Column '" + c + "' appears twice in index '" + info.name + "'");
    }
    if (info.keyColumns().size() > 8) throw DbError("An index can have at most 8 columns");
}

// Writes a fresh index file for `info` from the rows of `heap`.
void Database::buildIndexFile(const IndexInfo& info, const TableSchema& schema, HeapFile& heap, uint64_t* entries) {
    IndexHandle h;
    h.info = info;
    configureIndex(h, schema);
    removeFile(indexPath(info.name));
    std::string error;
    uint64_t n = 0;
    {
        BPlusTree tree(indexPath(info.name));
        std::unordered_set<std::string> seen;
        try {
            heap.scan([&](RowId rid, const char* data, size_t len) {
                Row row = deserializeRow(data, len, schema.columns);
                int64_t key;
                if (!h.keyOf(row, key)) return true;
                if (info.unique) {
                    std::string k;
                    std::vector<Value> vals;
                    for (int c : h.columns) {
                        std::string part;
                        valueKey(row[static_cast<size_t>(c)], part);
                        k += part + '\x1f';
                        vals.push_back(row[static_cast<size_t>(c)]);
                    }
                    if (!seen.insert(k).second) {
                        const std::vector<std::string> cols = info.keyColumns();
                        error = "Cannot create unique index: Duplicate value " + keyText(vals) + " for unique column" +
                                (cols.size() > 1 ? "s '" : " '") + joinNames(cols) + "' (index " + info.name + ")";
                        return false;
                    }
                }
                tree.insert(key, rid.pack());
                ++n;
                return true;
            });
        } catch (const std::exception& e) {
            error = std::string("Failed to build index: ") + e.what();
        }
        tree.flush();
    }  // the tree file is closed here
    if (!error.empty()) {
        removeFile(indexPath(info.name));
        throw DbError(error);
    }
    if (entries) *entries = n;
}

// -------------------------------------------------------------------- DDL

ForeignKey Database::resolveForeignKey(const TableSchema& child, const ForeignKeyDef& def, const TableSchema* selfParent) {
    const int ccol = child.findColumn(def.column);
    if (ccol < 0) throw DbError("Unknown column '" + def.column + "' in FOREIGN KEY of table '" + child.name + "'");
    const bool self = def.refTable == child.name;
    if (!self && !tables_.count(def.refTable))
        throw DbError("FOREIGN KEY " + def.column + " references table '" + def.refTable + "', which does not exist");
    const TableSchema& parent = self ? (selfParent ? *selfParent : child) : table(def.refTable).schema;

    std::string refColumn = def.refColumn;
    if (refColumn.empty()) {
        for (const Column& c : parent.columns)
            if (c.primaryKey) refColumn = c.name;
        if (refColumn.empty())
            throw DbError("Table '" + parent.name + "' has no PRIMARY KEY; name the referenced column in REFERENCES " +
                          parent.name + "(column)");
    }
    const int pcol = parent.findColumn(refColumn);
    if (pcol < 0) throw DbError("Unknown column '" + refColumn + "' in table '" + parent.name + "'");
    const Column& pc = parent.columns[static_cast<size_t>(pcol)];
    bool unique = pc.primaryKey || pc.unique;
    if (!unique && !self) {
        for (IndexHandle* ix : table(parent.name).indexes)
            if (ix->info.unique && ix->columns.size() == 1 && ix->column == pcol) unique = true;
    }
    if (!unique)
        throw DbError("FOREIGN KEY " + def.column + " must reference a PRIMARY KEY or UNIQUE column, and " +
                      parent.name + "." + refColumn + " is neither");
    const Column& cc = child.columns[static_cast<size_t>(ccol)];
    if (cc.type != pc.type)
        throw DbError("FOREIGN KEY " + def.column + " has type " + dataTypeName(cc.type) + " but " + parent.name + "." +
                      refColumn + " has type " + dataTypeName(pc.type));
    if (def.onDelete == FkAction::SetNull && (cc.notNull || cc.primaryKey))
        throw DbError("ON DELETE SET NULL needs a nullable column, but '" + def.column + "' is NOT NULL");

    ForeignKey fk;
    fk.name = "fk_" + child.name + "_" + def.column;
    for (int n = 2; std::any_of(child.foreignKeys.begin(), child.foreignKeys.end(),
                                [&](const ForeignKey& f) { return f.name == fk.name; });
         ++n)
        fk.name = "fk_" + child.name + "_" + def.column + "_" + std::to_string(n);
    fk.column = def.column;
    fk.refTable = def.refTable;
    fk.refColumn = refColumn;
    fk.onDelete = def.onDelete;
    return fk;
}

QueryResult Database::execCreateTable(CreateTableStmt& s) {
    QueryResult r;
    if (tables_.count(s.table)) {
        if (s.ifNotExists) {
            r.message = "Table '" + s.table + "' already exists (skipped).";
            return r;
        }
        throw DbError("Table '" + s.table + "' already exists");
    }
    if (catalog_.views.count(s.table)) throw DbError("A view named '" + s.table + "' already exists");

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
        if (c.hasDefault) {
            if (c.defaultValue.isNull() && c.notNull)
                throw DbError("Column '" + c.name + "' is NOT NULL but its DEFAULT is NULL");
            if (!c.defaultValue.isNull()) {
                try {
                    c.defaultValue = coerceForColumn(c.defaultValue, c);
                } catch (const DbError&) {
                    throw DbError("DEFAULT " + c.defaultValue.toSqlLiteral() + " does not match the type " +
                                  dataTypeName(c.type) + " of column '" + c.name + "'");
                }
            }
        }
        schema.columns.push_back(c);
    }
    if (pkCount > 1) throw DbError("A table can have only one PRIMARY KEY column");

    std::vector<IndexInfo> autoIndexes;
    for (const Column& c : schema.columns) {
        if (c.primaryKey) autoIndexes.push_back({"pk_" + s.table, s.table, c.name, true, {}});
        if (c.unique) autoIndexes.push_back({"uq_" + s.table + "_" + c.name, s.table, c.name, true, {}});
    }
    for (const std::vector<std::string>& group : s.uniqueGroups) {
        IndexInfo ix{"uq_" + s.table + "_" + joinNames(group, "_"), s.table, group[0], true, {}};
        if (group.size() > 1) ix.columns = group;
        validateIndex(ix, schema);
        if (group.size() == 1) schema.columns[static_cast<size_t>(schema.findColumn(group[0]))].unique = true;
        autoIndexes.push_back(ix);
    }
    std::set<std::string> autoNames;
    for (const IndexInfo& ix : autoIndexes) {
        if (indexes_.count(ix.name) || !autoNames.insert(ix.name).second)
            throw DbError("Index name '" + ix.name + "' is already in use");
    }
    for (const ForeignKeyDef& def : s.foreignKeys) {
        ForeignKey fk = resolveForeignKey(schema, def, &schema);
        schema.foreignKeys.push_back(fk);
    }

    removeFile(tablePath(s.table));  // leftover file from an earlier crash
    catalog_.tables[s.table] = schema;
    catalog_.stats.erase(s.table);
    openTable(schema);
    for (const IndexInfo& ix : autoIndexes) {
        removeFile(indexPath(ix.name));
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
    for (const auto& [name, t] : tables_) {
        if (name == s.table) continue;
        for (const ForeignKey& fk : t->schema.foreignKeys)
            if (fk.refTable == s.table)
                throw DbError("Cannot drop table '" + s.table + "': table '" + name + "' references it (constraint " +
                              fk.name + "); drop '" + name + "' first");
    }
    std::vector<std::string> indexNames;
    for (IndexHandle* ix : table(s.table).indexes) indexNames.push_back(ix->info.name);

    for (const std::string& name : indexNames) {
        txn_->detach(indexes_.at(name)->tree->pager());
        indexes_.erase(name);  // closes the file
        catalog_.indexes.erase(name);
        removeFile(indexPath(name));
    }
    txn_->detach(table(s.table).heap->pager());
    tables_.erase(s.table);
    catalog_.tables.erase(s.table);
    catalog_.stats.erase(s.table);
    removeFile(tablePath(s.table));
    catalog_.save();
    r.message = "Table '" + s.table + "' dropped.";
    return r;
}

QueryResult Database::execCreateIndex(CreateIndexStmt& s) {
    TableHandle& t = table(s.table);
    if (indexes_.count(s.name)) throw DbError("Index '" + s.name + "' already exists");
    const std::vector<std::string> cols = s.columns.empty() ? std::vector<std::string>{s.column} : s.columns;
    IndexInfo info{s.name, s.table, cols[0], s.unique, {}};
    if (cols.size() > 1) info.columns = cols;
    validateIndex(info, t.schema);

    uint64_t entries = 0;
    t.heap->flush();
    buildIndexFile(info, t.schema, *t.heap, &entries);
    catalog_.indexes[s.name] = info;
    openIndex(info);
    catalog_.save();

    QueryResult r;
    r.message = "Index '" + s.name + "' created on " + s.table + "(" + joinNames(cols) + ") with " +
                (entries == 1 ? std::string("1 entry.") : std::to_string(entries) + " entries.");
    return r;
}

QueryResult Database::execDropIndex(DropIndexStmt& s) {
    auto it = indexes_.find(s.name);
    if (it == indexes_.end()) throw DbError("Index '" + s.name + "' does not exist");
    IndexHandle* ix = it->second.get();
    TableHandle& t = table(ix->info.table);
    if (isConstraintIndex(ix->info))
        throw DbError("Index '" + s.name + "' enforces a PRIMARY KEY/UNIQUE constraint and cannot be dropped");
    // The unique index a foreign key relies on must stay.
    if (ix->info.unique && ix->columns.size() == 1) {
        int others = 0;
        for (IndexHandle* o : t.indexes)
            if (o != ix && o->info.unique && o->columns.size() == 1 && o->column == ix->column) ++others;
        if (!others)
            for (const auto& [name, child] : tables_)
                for (const ForeignKey& fk : child->schema.foreignKeys)
                    if (fk.refTable == t.schema.name && fk.refColumn == ix->info.column)
                        throw DbError("Index '" + s.name + "' is needed by foreign key " + fk.name + " of table '" +
                                      name + "'");
    }

    t.indexes.erase(std::remove(t.indexes.begin(), t.indexes.end(), ix), t.indexes.end());
    txn_->detach(ix->tree->pager());
    indexes_.erase(it);
    catalog_.indexes.erase(s.name);
    removeFile(indexPath(s.name));
    catalog_.save();
    QueryResult r;
    r.message = "Index '" + s.name + "' dropped.";
    return r;
}

// ------------------------------------------------------------ ALTER TABLE

// Rewrites every row of a table for a new schema and rebuilds its indexes.
// The new heap is written next to the old one and renamed over it.
void Database::rewriteTable(const std::string& name, const TableSchema& newSchema,
                            const std::function<Row(const Row&)>& transform) {
    TableHandle& t = table(name);
    std::vector<std::string> records;
    scanRows(t, AccessPlan{}, [&](RowId, Row& row) {
        Row nr = transform(row);
        records.push_back(serializeRow(nr, newSchema.columns));
        if (records.back().size() > HeapFile::MAX_RECORD_SIZE) throw DbError("A row would become too large");
        return true;
    });

    closeAll();
    const std::string tmp = tablePath(name) + ".new";
    removeFile(tmp);
    {
        HeapFile heap(tmp, options_.cachePages);
        for (const std::string& rec : records) heap.insert(rec);
        heap.flush();
    }
    renameFile(tmp, tablePath(name));
    catalog_.tables[name] = newSchema;
    {
        HeapFile heap(tablePath(name), options_.cachePages);
        for (const auto& [ixName, info] : catalog_.indexes)
            if (info.table == name) buildIndexFile(info, newSchema, heap, nullptr);
    }
    catalog_.stats.erase(name);
    catalog_.save();
    openAll();
}

QueryResult Database::execAlterTable(AlterTableStmt& s) {
    TableHandle& t = table(s.table);
    TableSchema schema = t.schema;
    QueryResult r;

    switch (s.action) {
        case AlterAction::AddColumn: {
            Column c = s.column;
            if (schema.findColumn(c.name) >= 0)
                throw DbError("Column '" + c.name + "' already exists in table '" + s.table + "'");
            if (c.primaryKey) throw DbError("ALTER TABLE cannot add a PRIMARY KEY column");
            if (c.unique)
                throw DbError("ALTER TABLE ADD COLUMN cannot add a UNIQUE column; add it, then CREATE UNIQUE INDEX");
            Value fill;
            if (c.hasDefault && !c.defaultValue.isNull()) {
                try {
                    c.defaultValue = coerceForColumn(c.defaultValue, c);
                } catch (const DbError&) {
                    throw DbError("DEFAULT " + c.defaultValue.toSqlLiteral() + " does not match the type " +
                                  dataTypeName(c.type) + " of column '" + c.name + "'");
                }
                fill = c.defaultValue;
            }
            if (c.notNull && fill.isNull() && t.heap->rowCount() > 0)
                throw DbError("Column '" + c.name + "' is NOT NULL, so it needs a DEFAULT for the existing rows");
            schema.columns.push_back(c);
            rewriteTable(s.table, schema, [&](const Row& row) {
                Row nr = row;
                nr.push_back(fill);
                return nr;
            });
            r.message = "Column '" + c.name + "' added to table '" + s.table + "'.";
            return r;
        }

        case AlterAction::DropColumn: {
            const int col = schema.findColumn(s.name);
            if (col < 0) throw DbError("Unknown column '" + s.name + "' in table '" + s.table + "'");
            const Column& c = schema.columns[static_cast<size_t>(col)];
            if (c.primaryKey) throw DbError("Cannot drop the PRIMARY KEY column '" + s.name + "'");
            if (schema.columns.size() == 1) throw DbError("Cannot drop the only column of table '" + s.table + "'");
            for (const auto& [name, other] : tables_)
                for (const ForeignKey& fk : other->schema.foreignKeys)
                    if (fk.refTable == s.table && fk.refColumn == s.name)
                        throw DbError("Cannot drop column '" + s.name + "': it is referenced by " + name + "." +
                                      fk.column + " (constraint " + fk.name + ")");
            std::vector<std::string> dropIndexes;
            for (const auto& [name, info] : catalog_.indexes) {
                if (info.table != s.table) continue;
                const std::vector<std::string> kc = info.keyColumns();
                if (std::find(kc.begin(), kc.end(), s.name) == kc.end()) continue;
                if (isConstraintIndex(info) && kc.size() == 1)
                    dropIndexes.push_back(name);  // the column's own UNIQUE constraint goes with it
                else
                    throw DbError("Cannot drop column '" + s.name + "': index '" + name + "' uses it (DROP INDEX " +
                                  name + " first)");
            }
            schema.columns.erase(schema.columns.begin() + col);
            schema.foreignKeys.erase(std::remove_if(schema.foreignKeys.begin(), schema.foreignKeys.end(),
                                                    [&](const ForeignKey& fk) { return fk.column == s.name; }),
                                     schema.foreignKeys.end());
            for (const std::string& name : dropIndexes) {
                TableHandle& th = table(s.table);
                IndexHandle* ix = indexes_.at(name).get();
                th.indexes.erase(std::remove(th.indexes.begin(), th.indexes.end(), ix), th.indexes.end());
                txn_->detach(ix->tree->pager());
                indexes_.erase(name);
                catalog_.indexes.erase(name);
                removeFile(indexPath(name));
            }
            rewriteTable(s.table, schema, [&](const Row& row) {
                Row nr = row;
                nr.erase(nr.begin() + col);
                return nr;
            });
            r.message = "Column '" + s.name + "' dropped from table '" + s.table + "'.";
            return r;
        }

        case AlterAction::RenameColumn: {
            const int col = schema.findColumn(s.name);
            if (col < 0) throw DbError("Unknown column '" + s.name + "' in table '" + s.table + "'");
            if (schema.findColumn(s.newName) >= 0)
                throw DbError("Column '" + s.newName + "' already exists in table '" + s.table + "'");
            closeAll();
            TableSchema& sc = catalog_.tables[s.table];
            sc.columns[static_cast<size_t>(col)].name = s.newName;
            for (ForeignKey& fk : sc.foreignKeys)
                if (fk.column == s.name) fk.column = s.newName;
            for (auto& [name, other] : catalog_.tables)
                for (ForeignKey& fk : other.foreignKeys)
                    if (fk.refTable == s.table && fk.refColumn == s.name) fk.refColumn = s.newName;
            for (auto& [name, info] : catalog_.indexes) {
                if (info.table != s.table) continue;
                if (info.column == s.name) info.column = s.newName;
                for (std::string& c : info.columns)
                    if (c == s.name) c = s.newName;
            }
            catalog_.stats.erase(s.table);
            catalog_.save();
            openAll();
            r.message = "Column '" + s.name + "' renamed to '" + s.newName + "'.";
            return r;
        }

        case AlterAction::RenameTable: {
            const std::string& to = s.name;
            if (tables_.count(to) || catalog_.views.count(to))
                throw DbError("A table or view named '" + to + "' already exists");
            closeAll();
            renameFile(tablePath(s.table), tablePath(to));
            TableSchema sc = catalog_.tables[s.table];
            catalog_.tables.erase(s.table);
            sc.name = to;
            catalog_.tables[to] = sc;
            for (auto& [name, other] : catalog_.tables)
                for (ForeignKey& fk : other.foreignKeys)
                    if (fk.refTable == s.table) fk.refTable = to;
            std::map<std::string, IndexInfo> renamed;
            for (auto& [name, info] : catalog_.indexes) {
                IndexInfo ni = info;
                if (info.table == s.table) {
                    ni.table = to;
                    std::string newName = name;
                    if (name == "pk_" + s.table) newName = "pk_" + to;
                    else if (name.rfind("uq_" + s.table + "_", 0) == 0)
                        newName = "uq_" + to + "_" + name.substr(4 + s.table.size());
                    if (newName != name) {
                        if (catalog_.indexes.count(newName)) newName = name;  // keep the old name on a clash
                        else renameFile(indexPath(name), indexPath(newName));
                    }
                    ni.name = newName;
                }
                renamed[ni.name] = ni;
            }
            catalog_.indexes = renamed;
            if (catalog_.stats.count(s.table)) {
                catalog_.stats[to] = catalog_.stats[s.table];
                catalog_.stats.erase(s.table);
            }
            catalog_.save();
            openAll();
            r.message = "Table '" + s.table + "' renamed to '" + to + "'.";
            return r;
        }

        case AlterAction::AddForeignKey: {
            ForeignKey fk = resolveForeignKey(schema, s.foreignKey, nullptr);
            // Every existing row must already satisfy the new constraint.
            std::vector<Row> rows;
            scanRows(t, AccessPlan{}, [&](RowId, Row& row) {
                rows.push_back(std::move(row));
                return true;
            });
            const TableSchema saved = t.schema;
            t.schema.foreignKeys = {fk};
            try {
                checkForeignKeys(t, rows, nullptr);
            } catch (const DbError& e) {
                t.schema = saved;
                throw DbError(std::string("Cannot add foreign key: ") + e.what());
            }
            t.schema = saved;
            t.schema.foreignKeys.push_back(fk);
            catalog_.tables[s.table] = t.schema;
            catalog_.save();
            r.message = "Foreign key " + fk.name + " added: " + s.table + "(" + fk.column + ") REFERENCES " +
                        fk.refTable + "(" + fk.refColumn + ").";
            return r;
        }
    }
    throw DbError("Unsupported ALTER TABLE action");
}

// ---------------------------------------------------------------- ANALYZE

QueryResult Database::execAnalyze(AnalyzeStmt& s) {
    std::vector<std::string> names;
    if (s.table.empty()) names = tableNames();
    else names.push_back(table(s.table).schema.name);

    QueryResult r;
    r.columns = {"table", "rows", "columns"};
    for (const std::string& name : names) {
        TableHandle& t = table(name);
        TableStats st;
        std::vector<std::unordered_set<std::string>> distinct(t.schema.columns.size());
        std::vector<ColumnStats> cs(t.schema.columns.size());
        scanRows(t, AccessPlan{}, [&](RowId, Row& row) {
            ++st.rowCount;
            for (size_t c = 0; c < row.size(); ++c) {
                const Value& v = row[c];
                std::string k;
                if (!valueKey(v, k)) {
                    ++cs[c].nulls;
                    continue;
                }
                distinct[c].insert(k);
                if (cs[c].min.isNull() || v.compare(cs[c].min) < 0) cs[c].min = v;
                if (cs[c].max.isNull() || v.compare(cs[c].max) > 0) cs[c].max = v;
            }
            return true;
        });
        for (size_t c = 0; c < cs.size(); ++c) {
            cs[c].distinct = distinct[c].size();
            st.columns[t.schema.columns[c].name] = cs[c];
        }
        catalog_.stats[name] = st;
        r.rows.push_back({Value::Text(name), Value::Int(static_cast<int64_t>(st.rowCount)),
                          Value::Int(static_cast<int64_t>(cs.size()))});
    }
    catalog_.save();
    r.message = "Analyzed " + countOf(names.size(), "table") + ".";
    return r;
}

QueryResult Database::execShowStats(ShowStatsStmt& s) {
    QueryResult r;
    r.columns = {"table", "column", "rows", "distinct", "nulls", "min", "max"};
    if (!s.table.empty()) table(s.table);  // must exist
    for (const auto& [name, st] : catalog_.stats) {
        if (!s.table.empty() && name != s.table) continue;
        if (!tables_.count(name)) continue;
        for (const Column& c : table(name).schema.columns) {
            auto it = st.columns.find(c.name);
            if (it == st.columns.end()) continue;
            const ColumnStats& cs = it->second;
            r.rows.push_back({Value::Text(name), Value::Text(c.name), Value::Int(static_cast<int64_t>(st.rowCount)),
                              Value::Int(static_cast<int64_t>(cs.distinct)), Value::Int(static_cast<int64_t>(cs.nulls)),
                              cs.min, cs.max});
        }
    }
    if (r.rows.empty()) r.message = "No statistics yet; run ANALYZE first.";
    return r;
}

}  // namespace minidb
