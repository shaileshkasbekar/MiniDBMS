#include "engine/session.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>

#include "sql/parser.h"
#include "storage/dir_lock.h"

namespace fs = std::filesystem;

namespace minidb {

// ------------------------------------------------------------- footprint

namespace {

struct Walker {
    const Catalog& cat;
    std::set<std::string>& out;
    int depth = 0;

    void name(const std::string& n, const std::set<std::string>& ctes) {
        if (n.empty() || ctes.count(n)) return;
        auto v = cat.views.find(n);
        if (v != cat.views.end()) {
            if (depth > 16) return;
            try {
                std::vector<Statement> st = parseSql(v->second);
                if (st.size() == 1 && std::holds_alternative<SelectStmt>(st[0])) {
                    ++depth;
                    select(std::get<SelectStmt>(st[0]), {});
                    --depth;
                }
            } catch (const std::exception&) {
            }
            return;
        }
        out.insert(n);
    }
    void expr(const Expr* e, const std::set<std::string>& ctes) {
        if (!e) return;
        if (e->subquery) select(*e->subquery, ctes);
        expr(e->left.get(), ctes);
        expr(e->right.get(), ctes);
        for (const ExprPtr& a : e->args) expr(a.get(), ctes);
        for (const ExprPtr& a : e->partitionBy) expr(a.get(), ctes);
    }
    void select(const SelectStmt& s, std::set<std::string> ctes) {
        for (const CommonTableExpr& c : s.ctes) ctes.insert(c.name);
        for (const CommonTableExpr& c : s.ctes)
            if (c.query) select(*c.query, ctes);
        if (s.hasFrom) {
            if (s.fromSubquery) select(*s.fromSubquery, ctes);
            else name(s.table, ctes);
        }
        for (const JoinClause& j : s.joins) {
            if (j.subquery) select(*j.subquery, ctes);
            else name(j.table, ctes);
            expr(j.on.get(), ctes);
        }
        for (const SelectItem& it : s.items) expr(it.expr.get(), ctes);
        expr(s.where.get(), ctes);
        for (const ExprPtr& g : s.groupBy) expr(g.get(), ctes);
        expr(s.having.get(), ctes);
        for (const OrderItem& o : s.orderBy) expr(o.expr.get(), ctes);
        for (const SetOperation& op : s.setOps)
            if (op.query) select(*op.query, ctes);
    }
};

// Tables that ON DELETE CASCADE / SET NULL (or the checks of UPDATE) may touch.
void addChildren(const Catalog& cat, const std::string& table, std::set<std::string>& out) {
    std::vector<std::string> todo{table};
    while (!todo.empty()) {
        const std::string t = todo.back();
        todo.pop_back();
        for (const auto& [name, schema] : cat.tables)
            for (const ForeignKey& fk : schema.foreignKeys)
                if (fk.refTable == t && out.insert(name).second) todo.push_back(name);
    }
}

void addParents(const Catalog& cat, const std::string& table, std::set<std::string>& out) {
    auto it = cat.tables.find(table);
    if (it == cat.tables.end()) return;
    for (const ForeignKey& fk : it->second.foreignKeys) out.insert(fk.refTable);
}

}  // namespace

SessionManager::Footprint SessionManager::footprint(const Statement& stmt, const Catalog& cat) {
    Footprint f;
    Walker w{cat, f.reads};
    if (auto* s = std::get_if<SelectStmt>(&stmt)) {
        w.select(*s, {});
    } else if (auto* s = std::get_if<InsertStmt>(&stmt)) {
        f.writes.insert(s->table);
        if (s->select) w.select(*s->select, {});
        for (const auto& row : s->rows)
            for (const ExprPtr& e : row) w.expr(e.get(), {});
        addParents(cat, s->table, f.reads);
    } else if (auto* s = std::get_if<UpdateStmt>(&stmt)) {
        f.writes.insert(s->table);
        w.expr(s->where.get(), {});
        for (const Assignment& a : s->assignments) w.expr(a.value.get(), {});
        addParents(cat, s->table, f.reads);
        addChildren(cat, s->table, f.reads);
    } else if (auto* s = std::get_if<DeleteStmt>(&stmt)) {
        f.writes.insert(s->table);
        w.expr(s->where.get(), {});
        addChildren(cat, s->table, f.writes);
    } else if (auto* s = std::get_if<CreateTableStmt>(&stmt)) {
        f.writes.insert(s->table);
        for (const ForeignKeyDef& fk : s->foreignKeys) f.reads.insert(fk.refTable);
    } else if (auto* s = std::get_if<DropTableStmt>(&stmt)) {
        f.writes.insert(s->table);
    } else if (auto* s = std::get_if<CreateIndexStmt>(&stmt)) {
        f.writes.insert(s->table);
    } else if (auto* s = std::get_if<DropIndexStmt>(&stmt)) {
        auto it = cat.indexes.find(s->name);
        if (it != cat.indexes.end()) f.writes.insert(it->second.table);
    } else if (auto* s = std::get_if<AlterTableStmt>(&stmt)) {
        f.writes.insert(s->table);
        if (s->action == AlterAction::RenameTable) f.writes.insert(s->name);
        if (s->action == AlterAction::AddForeignKey) f.reads.insert(s->foreignKey.refTable);
        addChildren(cat, s->table, f.writes);
    } else if (auto* s = std::get_if<AnalyzeStmt>(&stmt)) {
        if (s->table.empty())
            for (const auto& [name, schema] : cat.tables) f.reads.insert(name);
        else
            f.reads.insert(s->table);
    } else if (auto* s = std::get_if<CreateViewStmt>(&stmt)) {
        try {
            std::vector<Statement> st = parseSql(s->sql);
            if (st.size() == 1)
                if (auto* q = std::get_if<SelectStmt>(&st[0])) w.select(*q, {});
        } catch (const std::exception&) {
        }
    } else if (std::holds_alternative<ExecuteStmt>(stmt)) {
        // The prepared text is only known to the engine: lock everything.
        for (const auto& [name, schema] : cat.tables) f.writes.insert(name);
    }
    for (const std::string& t : f.writes) f.reads.erase(t);
    f.needsWriter = !f.writes.empty() || std::holds_alternative<BeginStmt>(stmt) ||
                    std::holds_alternative<CheckpointStmt>(stmt) || std::holds_alternative<CreateViewStmt>(stmt) ||
                    std::holds_alternative<DropViewStmt>(stmt) || std::holds_alternative<AnalyzeStmt>(stmt) ||
                    std::holds_alternative<ExecuteStmt>(stmt);
    return f;
}

// --------------------------------------------------------------- manager

SessionManager::SessionManager(const std::string& rootDir, bool rememberSelection, DatabaseOptions options)
    : root_(rootDir), remember_(rememberSelection), options_(options) {
    std::error_code ec;
    fs::create_directories(root_, ec);
    Workspace::cleanupDroppedFolders(root_);
    std::lock_guard<std::mutex> g(mu_);
    open(Workspace::kMainDatabase);  // fail early if the data folder is unusable or in use
    if (!remember_) return;
    std::string saved;
    {
        std::ifstream in(fs::path(root_) / Workspace::kSelectionFile);
        if (!in || !std::getline(in, saved)) return;
    }
    saved.erase(saved.find_last_not_of(" \t\r\n") + 1);
    if (saved.empty() || saved == Workspace::kMainDatabase) return;
    if (!Workspace::isValidName(saved) || !Workspace::databaseExists(root_, saved)) {
        startupNote_ = "The previously selected database '" + saved + "' is not available; using 'main'.";
        return;
    }
    try {
        open(saved);
        default_ = saved;
        startupNote_ = "Restored the previously selected database '" + saved + "'.";
    } catch (const std::exception& e) {
        startupNote_ = "Could not reopen the previously selected database '" + saved + "' (" + e.what() +
                       "); using 'main'.";
    }
}

SessionManager::~SessionManager() {
    std::vector<std::shared_ptr<Session>> all;
    {
        std::lock_guard<std::mutex> g(mu_);
        for (auto& [n, s] : sessions_) all.push_back(s);
    }
    for (auto& s : all) closeSession(s->name());
}

std::string SessionManager::defaultDatabase() const {
    std::lock_guard<std::mutex> g(mu_);
    return default_;
}

std::shared_ptr<SessionManager::DbEntry> SessionManager::open(const std::string& name) {
    auto it = dbs_.find(name);
    if (it != dbs_.end()) return it->second;
    auto e = std::make_shared<DbEntry>();
    e->db = std::make_unique<Database>(Workspace::databasePath(root_, name), options_);
    e->locks.setTimeout(lockTimeout_);
    dbs_[name] = e;
    return e;
}

std::shared_ptr<Session> SessionManager::session(const std::string& name) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = sessions_.find(name);
    if (it != sessions_.end()) return it->second;
    std::string db = default_;
    if (!Workspace::databaseExists(root_, db)) db = Workspace::kMainDatabase;
    open(db);
    dbs_[db]->users++;
    std::shared_ptr<Session> s(new Session(*this, nextId_++, name, db));
    sessions_[name] = s;
    return s;
}

void SessionManager::closeSession(const std::string& name) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = sessions_.find(name);
        if (it == sessions_.end()) return;
        s = it->second;
        sessions_.erase(it);
    }
    {
        std::lock_guard<std::recursive_mutex> sg(s->mu_);
        if (s->explicit_) {
            try {
                s->execute("ROLLBACK");
            } catch (const std::exception&) {
            }
        }
    }
    std::lock_guard<std::mutex> g(mu_);
    s->releaseLocks();
    detach(s->database_);
}

// One session fewer uses `name`; a database nobody uses is closed (except
// main), so other programs such as the shell can open it.
void SessionManager::detach(const std::string& name) {
    auto e = dbs_.find(name);
    if (e == dbs_.end()) return;
    if (--e->second->users <= 0 && name != Workspace::kMainDatabase) dbs_.erase(e);
}

std::vector<SessionInfo> SessionManager::sessions() const {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<SessionInfo> out;
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [n, s] : sessions_)
        out.push_back({s->id(), n, s->database_, s->explicit_, s->statements(),
                       std::chrono::duration<double>(now - s->lastActive_).count()});
    return out;
}

std::vector<LockInfo> SessionManager::locks(const std::string& database) {
    std::shared_ptr<DbEntry> e;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = dbs_.find(database);
        if (it == dbs_.end()) return {};
        e = it->second;
    }
    return e->locks.snapshot();
}

LockStats SessionManager::lockStats(const std::string& database) {
    std::shared_ptr<DbEntry> e;
    {
        std::lock_guard<std::mutex> g(mu_);
        auto it = dbs_.find(database);
        if (it == dbs_.end()) return {};
        e = it->second;
    }
    return e->locks.stats();
}

void SessionManager::setLockTimeout(std::chrono::milliseconds t) {
    std::lock_guard<std::mutex> g(mu_);
    lockTimeout_ = t;
    for (auto& [n, e] : dbs_) e->locks.setTimeout(t);
}

void SessionManager::saveSelection(const std::string& name) {
    default_ = name;
    if (!remember_) return;
    const fs::path file = fs::path(root_) / Workspace::kSelectionFile;
    const fs::path tmp = fs::path(root_) / (std::string(Workspace::kSelectionFile) + ".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << name << "\n";
        if (!out) return;
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(file, ec);
        fs::rename(tmp, file, ec);
    }
}

// CREATE / DROP / USE / SHOW DATABASES.
QueryResult SessionManager::databaseStatement(Session& s, Statement& stmt) {
    const bool changesSelection = std::holds_alternative<CreateDatabaseStmt>(stmt) ||
                                  std::holds_alternative<DropDatabaseStmt>(stmt) ||
                                  std::holds_alternative<UseDatabaseStmt>(stmt);
    if (changesSelection && s.explicit_)
        throw DbError(statementKind(stmt) + " is not allowed while a transaction is active; COMMIT or ROLLBACK first");
    std::lock_guard<std::mutex> g(mu_);
    QueryResult r;
    if (auto* c = std::get_if<CreateDatabaseStmt>(&stmt)) return Workspace::createDatabaseFolder(root_, *c);
    if (auto* u = std::get_if<UseDatabaseStmt>(&stmt)) {
        Workspace::checkUsable(root_, u->name);
        if (u->name != s.database_) {
            open(u->name);
            dbs_[u->name]->users++;
            s.releaseLocks();
            const std::string old = s.database_;
            s.database_ = u->name;
            detach(old);
        }
        saveSelection(u->name);
        r.message = "Database changed to '" + u->name + "'.";
        return r;
    }
    if (auto* d = std::get_if<DropDatabaseStmt>(&stmt)) {
        if (d->name == Workspace::kMainDatabase) throw DbError("The default database 'main' cannot be dropped");
        if (!Workspace::databaseExists(root_, d->name)) {
            if (d->ifExists) {
                r.message = "Database '" + d->name + "' does not exist (skipped).";
                return r;
            }
            throw DbError("Database '" + d->name + "' does not exist");
        }
        const bool mine = s.database_ == d->name;
        auto it = dbs_.find(d->name);
        const int users = it == dbs_.end() ? 0 : it->second->users;
        if (users > (mine ? 1 : 0))
            throw DbError("Cannot drop database '" + d->name + "': " + std::to_string(users - (mine ? 1 : 0)) +
                          " other session(s) are using it");
        if (mine) {
            open(Workspace::kMainDatabase);
            dbs_[Workspace::kMainDatabase]->users++;
            s.database_ = Workspace::kMainDatabase;
        }
        it = dbs_.find(d->name);
        if (it != dbs_.end()) dbs_.erase(it);  // closes the files and the folder lock
        else DirectoryLock probe(Workspace::databasePath(root_, d->name));
        Workspace::removeDatabaseFolder(root_, d->name);
        if (default_ == d->name) saveSelection(Workspace::kMainDatabase);
        r.message = "Database '" + d->name + "' dropped." + (mine ? " Now using 'main'." : "");
        return r;
    }
    r.columns = {"database", "current", "folder"};
    for (const std::string& name : Workspace::listDatabases(root_))
        r.rows.push_back({Value::Text(name), Value::Text(name == s.database_ ? "*" : ""),
                          Value::Text(name == Workspace::kMainDatabase ? "(data folder)" : name + "/")});
    return r;
}

// --------------------------------------------------------------- session

Session::Session(SessionManager& mgr, uint64_t id, std::string name, std::string database)
    : mgr_(mgr), id_(id), name_(std::move(name)), database_(std::move(database)),
      lastActive_(std::chrono::steady_clock::now()) {}

Session::~Session() = default;

std::string Session::currentDatabase() const {
    std::lock_guard<std::recursive_mutex> g(mu_);
    return database_;
}

void Session::releaseLocks() {
    std::shared_ptr<SessionManager::DbEntry> e;
    {
        auto it = mgr_.dbs_.find(database_);  // the caller holds mgr_.mu_
        if (it == mgr_.dbs_.end()) return;
        e = it->second;
    }
    e->locks.releaseAll(id_);
}

QueryResult Session::execute(const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    if (stmts.empty()) throw DbError("Empty query");
    if (stmts.size() > 1) throw DbError("execute() expects one statement; use executeScript() for several");
    return executeStatement(stmts[0]);
}

std::vector<QueryResult> Session::executeScript(const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    std::vector<QueryResult> results;
    for (Statement& s : stmts) results.push_back(executeStatement(s));
    return results;
}

void Session::use(const std::string& name) {
    UseDatabaseStmt u;
    u.name = name;
    Statement st = u;
    executeStatement(st);
}

void Session::withDatabase(const std::function<void(Database&)>& fn) {
    std::lock_guard<std::recursive_mutex> sg(mu_);
    std::shared_ptr<SessionManager::DbEntry> e;
    {
        std::lock_guard<std::mutex> g(mgr_.mu_);
        e = mgr_.open(database_);
    }
    std::lock_guard<std::mutex> latch(e->latch);
    fn(*e->db);
}

void Session::endTransactionAfterError() {
    // The engine rolls a transaction back when a failed statement had already
    // changed data; the session then no longer has one.
    std::shared_ptr<SessionManager::DbEntry> e;
    {
        std::lock_guard<std::mutex> g(mgr_.mu_);
        e = mgr_.dbs_.at(database_);
    }
    bool still;
    {
        std::lock_guard<std::mutex> latch(e->latch);
        still = e->db->inTransaction();
    }
    if (!still) explicit_ = false;
}

QueryResult Session::executeStatement(Statement& stmt) {
    std::lock_guard<std::recursive_mutex> sg(mu_);
    lastActive_ = std::chrono::steady_clock::now();
    ++statements_;
    if (std::holds_alternative<CreateDatabaseStmt>(stmt) || std::holds_alternative<DropDatabaseStmt>(stmt) ||
        std::holds_alternative<UseDatabaseStmt>(stmt) || std::holds_alternative<ShowDatabasesStmt>(stmt))
        return mgr_.databaseStatement(*this, stmt);

    std::shared_ptr<SessionManager::DbEntry> e;
    {
        std::lock_guard<std::mutex> g(mgr_.mu_);
        e = mgr_.open(database_);
    }
    const bool isCommit = std::holds_alternative<CommitStmt>(stmt);
    const bool isRollback = std::holds_alternative<RollbackStmt>(stmt);
    if ((isCommit || isRollback) && !explicit_)
        throw DbError(std::string(isCommit ? "COMMIT" : "ROLLBACK") +
                      " without an active transaction (use BEGIN first)");
    if (std::holds_alternative<BeginStmt>(stmt) && explicit_)
        throw DbError("A transaction is already active in this session; COMMIT or ROLLBACK it first");

    // 1. Locks (taken outside the latch so waiting never blocks other tables).
    SessionManager::Footprint fp;
    if (!isCommit && !isRollback) {
        std::lock_guard<std::mutex> latch(e->latch);
        fp = SessionManager::footprint(stmt, e->db->catalog());
    }
    try {
        if (fp.needsWriter) e->locks.acquire(id_, SessionManager::kWriterResource, LockMode::Exclusive);
        std::set<std::string> all = fp.reads;
        all.insert(fp.writes.begin(), fp.writes.end());
        for (const std::string& t : all)  // sorted: a fixed order avoids most deadlocks
            e->locks.acquire(id_, t, fp.writes.count(t) ? LockMode::Exclusive : LockMode::Shared);
    } catch (const DbError& err) {
        std::string msg = err.what();
        if (explicit_) {
            {
                std::lock_guard<std::mutex> latch(e->latch);
                try {
                    Statement rb = RollbackStmt{};
                    e->db->executeStatement(rb);
                } catch (const std::exception&) {
                }
            }
            explicit_ = false;
            msg += " (the transaction of session " + std::to_string(id_) + " was rolled back)";
        }
        e->locks.releaseAll(id_);
        if (dynamic_cast<const DeadlockError*>(&err)) throw DeadlockError(msg);
        throw LockTimeoutError(msg);
    }

    // 2. Run it.
    QueryResult r;
    try {
        std::lock_guard<std::mutex> latch(e->latch);
        r = e->db->executeStatement(stmt);
    } catch (...) {
        if (explicit_) endTransactionAfterError();
        if (!explicit_) e->locks.releaseAll(id_);
        throw;
    }
    if (std::holds_alternative<BeginStmt>(stmt)) explicit_ = true;
    if (isCommit || isRollback) explicit_ = false;
    if (!explicit_) e->locks.releaseAll(id_);
    return r;
}


// ---------------------------------------------------------------------------
// Backup and restore

namespace {

constexpr const char* kBackupDir = ".backups";
constexpr const char* kBackupInfo = "backup.info";

std::string timestamp(const char* fmt) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    std::strftime(buf, sizeof(buf), fmt, &tm);
    return buf;
}

// Files of a database folder that belong in a backup.
bool backupFile(const std::filesystem::directory_entry& e) {
    std::error_code ec;
    if (!e.is_regular_file(ec)) return false;
    const std::string n = e.path().filename().string();
    return n != ".lock" && n.rfind(Workspace::kSelectionFile, 0) != 0;
}

bool validBackupName(const std::string& n) {
    if (n.empty() || n[0] == '.' || n.size() > 128) return false;
    for (char c : n)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) return false;
    return true;
}

}  // namespace

BackupInfo SessionManager::backup(const std::string& database) {
    namespace fs = std::filesystem;
    std::shared_ptr<DbEntry> e;
    {
        std::lock_guard<std::mutex> g(mu_);
        if (!Workspace::databaseExists(root_, database)) throw DbError("Database '" + database + "' does not exist");
        e = open(database);
    }
    // Waiting for the writer lock means no transaction is half done, so the
    // files after a checkpoint hold exactly the committed data.
    const uint64_t owner = nextSystemOwner_++;
    e->locks.acquire(owner, kWriterResource, LockMode::Exclusive);
    BackupInfo info;
    try {
        std::lock_guard<std::mutex> latch(e->latch);
        Statement cp = CheckpointStmt{};
        e->db->executeStatement(cp);

        const fs::path dir = fs::path(root_) / kBackupDir;
        fs::create_directories(dir);
        std::string name = database + "-" + timestamp("%Y%m%d-%H%M%S");
        for (int n = 2; fs::exists(dir / name); ++n)
            name = database + "-" + timestamp("%Y%m%d-%H%M%S") + "-" + std::to_string(n);
        const fs::path out = dir / name;
        const fs::path tmp = dir / ("." + name + ".partial");
        fs::remove_all(tmp);
        fs::create_directories(tmp);
        for (const auto& f : fs::directory_iterator(Workspace::databasePath(root_, database))) {
            if (!backupFile(f)) continue;
            fs::copy_file(f.path(), tmp / f.path().filename(), fs::copy_options::overwrite_existing);
            info.bytes += fs::file_size(f.path());
            info.files++;
        }
        info.name = name;
        info.database = database;
        info.createdAt = timestamp("%Y-%m-%d %H:%M:%S");
        {
            std::ofstream meta(tmp / kBackupInfo);
            meta << info.database << "\n" << info.createdAt << "\n";
            if (!meta) throw DbError("Cannot write the backup folder");
        }
        fs::rename(tmp, out);  // a backup appears only when complete
    } catch (const fs::filesystem_error& err) {
        e->locks.releaseAll(owner);
        throw DbError(std::string("Backup failed: ") + err.what());
    } catch (...) {
        e->locks.releaseAll(owner);
        throw;
    }
    e->locks.releaseAll(owner);
    return info;
}

std::vector<BackupInfo> SessionManager::backups() const {
    namespace fs = std::filesystem;
    std::vector<BackupInfo> out;
    std::error_code ec;
    for (const auto& d : fs::directory_iterator(fs::path(root_) / kBackupDir, ec)) {
        const std::string n = d.path().filename().string();
        if (!validBackupName(n) || !d.is_directory()) continue;
        BackupInfo b;
        b.name = n;
        std::ifstream meta(d.path() / kBackupInfo);
        if (!meta || !std::getline(meta, b.database)) continue;
        std::getline(meta, b.createdAt);
        for (const auto& f : fs::directory_iterator(d.path(), ec))
            if (f.path().filename() != kBackupInfo && f.is_regular_file()) {
                b.bytes += f.file_size();
                b.files++;
            }
        out.push_back(b);
    }
    std::sort(out.begin(), out.end(), [](const BackupInfo& a, const BackupInfo& b) { return a.name > b.name; });
    return out;
}

QueryResult SessionManager::restore(const std::string& backupName, const std::string& target) {
    namespace fs = std::filesystem;
    if (!validBackupName(backupName)) throw DbError("Invalid backup name '" + backupName + "'");
    const fs::path src = fs::path(root_) / kBackupDir / backupName;
    std::error_code ec;
    if (!fs::exists(src / kBackupInfo, ec)) throw DbError("Backup '" + backupName + "' does not exist");
    if (!Workspace::isValidName(target) || target == Workspace::kMainDatabase)
        throw DbError("Restore needs a new database name (lower-case letters, digits and _), not '" + target + "'");

    std::lock_guard<std::mutex> g(mu_);
    if (Workspace::databaseExists(root_, target) || fs::exists(fs::path(root_) / target, ec))
        throw DbError("Database '" + target + "' already exists; restore into a new name");
    const fs::path tmp = fs::path(root_) / (".restore-" + target);
    try {
        fs::remove_all(tmp);
        fs::create_directories(tmp);
        int files = 0;
        for (const auto& f : fs::directory_iterator(src)) {
            if (f.path().filename() == kBackupInfo || !f.is_regular_file()) continue;
            fs::copy_file(f.path(), tmp / f.path().filename());
            files++;
        }
        {
            std::ofstream marker(tmp / ".minidb_database");
            marker << "MiniDB database\n";
        }
        fs::rename(tmp, fs::path(root_) / target);
        QueryResult r;
        r.message = "Restored backup '" + backupName + "' as database '" + target + "' (" + std::to_string(files) +
                    " files). Use USE " + target + "; to open it.";
        return r;
    } catch (const fs::filesystem_error& err) {
        fs::remove_all(tmp, ec);
        throw DbError(std::string("Restore failed: ") + err.what());
    }
}

}  // namespace minidb
