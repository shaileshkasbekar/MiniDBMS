#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "engine/database.h"
#include "engine/workspace.h"
#include "txn/lock_manager.h"

namespace minidb {

class SessionManager;

// One client connection (a browser tab, a test thread, ...). It has its own
// current database and its own transaction.
//
// Concurrency model (see docs/UPGRADE_PLAN.md, "Concurrency"):
//  * Each statement locks the tables it uses through the database's
//    LockManager: S for tables it reads, X for tables it changes (including
//    tables reached through ON DELETE CASCADE / SET NULL).
//  * Writes, DDL and BEGIN also take the database's single "transaction" lock
//    (X), so at most one session has a writing transaction at a time (the
//    write-ahead log and recovery work per database). Readers of other tables
//    keep working while that transaction is open; readers of the tables it
//    changed wait until COMMIT or ROLLBACK, so nobody sees uncommitted data.
//  * Locks of an explicit transaction are kept until it ends (strict 2PL);
//    autocommit statements release them at once.
//  * Deadlocks are detected by the lock manager; the victim's transaction is
//    rolled back. Waits longer than the timeout fail with an error.
//  * The engine itself executes one statement at a time per database (a
//    latch); different databases run fully in parallel.
class Session {
public:
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    QueryResult execute(const std::string& sql);  // exactly one statement
    std::vector<QueryResult> executeScript(const std::string& sql);
    QueryResult executeStatement(Statement& stmt);

    // Runs `fn` on the current database while holding its latch (metadata
    // reads for the web API).
    void withDatabase(const std::function<void(Database&)>& fn);
    void use(const std::string& name);

    std::string currentDatabase() const;
    bool inTransaction() const { return explicit_; }
    uint64_t id() const { return id_; }
    const std::string& name() const { return name_; }
    uint64_t statements() const { return statements_; }
    std::chrono::steady_clock::time_point lastActive() const { return lastActive_; }

private:
    friend class SessionManager;
    Session(SessionManager& mgr, uint64_t id, std::string name, std::string database);
    void endTransactionAfterError();
    void releaseLocks();

    SessionManager& mgr_;
    const uint64_t id_;
    const std::string name_;
    std::string database_;
    bool explicit_ = false;
    std::atomic<uint64_t> statements_{0};
    std::chrono::steady_clock::time_point lastActive_;
    mutable std::recursive_mutex mu_;  // one request of a session at a time
};

struct BackupInfo {
    std::string name;      // folder name inside <root>/.backups
    std::string database;  // database it was taken from
    std::string createdAt; // "2026-12-09 14:03:11"
    uint64_t bytes = 0;
    int files = 0;
};

struct SessionInfo {
    uint64_t id;
    std::string name;
    std::string database;
    bool inTransaction;
    uint64_t statements;
    double idleSec;
};

// Owns the open databases of a workspace folder and the sessions using them.
// Thread-safe.
class SessionManager {
public:
    explicit SessionManager(const std::string& rootDir, bool rememberSelection = false,
                            DatabaseOptions options = {});
    ~SessionManager();

    // Returns the session with this name, creating it on first use.
    std::shared_ptr<Session> session(const std::string& name);
    void closeSession(const std::string& name);  // rolls back its open transaction
    std::vector<SessionInfo> sessions() const;

    std::vector<LockInfo> locks(const std::string& database);
    LockStats lockStats(const std::string& database);
    void setLockTimeout(std::chrono::milliseconds t);

    std::vector<std::string> databaseNames() const { return Workspace::listDatabases(root_); }
    bool hasDatabase(const std::string& name) const { return Workspace::databaseExists(root_, name); }
    const std::string& rootDir() const { return root_; }
    const std::string& startupNote() const { return startupNote_; }
    std::string defaultDatabase() const;

    // Online backup: waits for the writing transaction (if any) to finish,
    // checkpoints the database and copies its files to
    // <root>/.backups/<database>-<timestamp>. Returns the backup.
    BackupInfo backup(const std::string& database);
    std::vector<BackupInfo> backups() const;
    // Restores a backup as a NEW database `target` (never overwrites one).
    QueryResult restore(const std::string& backupName, const std::string& target);

    // The tables a statement reads and writes (exposed for tests).
    struct Footprint {
        std::set<std::string> reads, writes;
        bool needsWriter = false;
    };
    static Footprint footprint(const Statement& stmt, const Catalog& catalog);
    static constexpr const char* kWriterResource = "\x01transaction";

private:
    friend class Session;
    struct DbEntry {
        std::unique_ptr<Database> db;
        std::mutex latch;
        LockManager locks;
        int users = 0;  // sessions whose current database this is
    };
    std::shared_ptr<DbEntry> open(const std::string& name);  // caller holds mu_
    void detach(const std::string& name);
    QueryResult databaseStatement(Session& s, Statement& stmt);
    void saveSelection(const std::string& name);

    std::string root_;
    bool remember_;
    DatabaseOptions options_;
    std::string startupNote_;
    std::string default_ = Workspace::kMainDatabase;
    std::chrono::milliseconds lockTimeout_{5000};
    mutable std::mutex mu_;
    std::map<std::string, std::shared_ptr<DbEntry>> dbs_;
    std::map<std::string, std::shared_ptr<Session>> sessions_;
    uint64_t nextId_ = 1;
    std::atomic<uint64_t> nextSystemOwner_{~0ull >> 1};  // lock owners for backups
};

}  // namespace minidb
