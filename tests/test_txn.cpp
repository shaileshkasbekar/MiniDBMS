// Transactions, write-ahead logging and crash recovery.

#include <filesystem>
#include <fstream>
#include <map>
#include <random>

#include "engine/database.h"
#include "engine/workspace.h"
#include "test_framework.h"
#include "txn/wal.h"

using namespace minidb;
namespace fs = std::filesystem;

namespace {

// Fast options for tests: no fsync, and a tiny page cache so that dirty
// pages are evicted (stolen) to the data files in the middle of transactions.
DatabaseOptions smallCache() {
    DatabaseOptions o;
    o.syncCommits = false;
    o.cachePages = 8;
    return o;
}

int64_t count(Database& db, const std::string& table, const std::string& where = "") {
    return db.execute("SELECT COUNT(*) FROM " + table + (where.empty() ? "" : " WHERE " + where)).rows[0][0].asInt();
}

std::string insertRange(const std::string& table, int from, int to) {
    std::string sql = "INSERT INTO " + table + " VALUES ";
    for (int i = from; i < to; ++i)
        sql += (i == from ? "" : ",") + std::string("(") + std::to_string(i) + ", 'row " + std::to_string(i) + "', " +
               std::to_string(i % 7) + ")";
    return sql;
}

// Checks that the table and its primary-key index agree (index lookups find
// exactly the rows a full scan finds).
void checkConsistent(Database& db, const std::string& table, const std::map<int64_t, int64_t>& model) {
    CHECK_EQ(count(db, table), static_cast<int64_t>(model.size()));
    for (const auto& [id, grp] : model) {
        QueryResult r = db.execute("SELECT grp FROM " + table + " WHERE id = " + std::to_string(id));
        if (r.rows.size() != 1) MT_FAIL("id " << id << " found " << r.rows.size() << " times via index");
        CHECK_EQ(r.rows[0][0].asInt(), grp);
    }
}

}  // namespace

TEST(commit_makes_changes_durable) {
    const std::string dir = mtest::freshDir("txn_commit");
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute("BEGIN");
        CHECK(db.inTransaction());
        db.execute(insertRange("t", 0, 300));
        db.execute("UPDATE t SET grp = 99 WHERE id < 10");
        db.execute("DELETE FROM t WHERE id >= 290");
        CHECK_EQ(count(db, "t"), 290);  // a transaction sees its own changes
        db.execute("COMMIT");
        CHECK(!db.inTransaction());
    }
    Database db(dir, smallCache());
    CHECK_EQ(count(db, "t"), 290);
    CHECK_EQ(count(db, "t", "grp = 99"), 10);
}

TEST(rollback_restores_heap_and_indexes) {
    Database db(mtest::freshDir("txn_rollback"), smallCache());
    db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
    db.execute(insertRange("t", 0, 50));
    db.execute("CREATE INDEX t_grp ON t (grp)");
    db.execute("BEGIN");
    db.execute(insertRange("t", 50, 3000));  // splits leaves and the root, steals pages
    db.execute("UPDATE t SET grp = 100 WHERE id < 20");
    db.execute("DELETE FROM t WHERE id BETWEEN 20 AND 29");
    CHECK_EQ(count(db, "t"), 2990);
    db.execute("ROLLBACK");
    std::map<int64_t, int64_t> model;
    for (int i = 0; i < 50; ++i) model[i] = i % 7;
    checkConsistent(db, "t", model);
    CHECK_EQ(count(db, "t", "grp = 100"), 0);
    CHECK_EQ(count(db, "t", "grp = 3"), 7);  // secondary index restored too
    // The rolled-back keys can be inserted again (the unique index forgot them).
    db.execute(insertRange("t", 50, 60));
    CHECK_EQ(count(db, "t"), 60);
}

TEST(autocommit_statement_is_atomic) {
    Database db(mtest::freshDir("txn_auto"), smallCache());
    db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
    db.execute(insertRange("t", 0, 10));
    // Fails validation before writing anything: nothing changes.
    CHECK_THROWS_MSG(db.execute("INSERT INTO t VALUES (100, 'a', 1), (5, 'dup', 1)"), "Duplicate");
    CHECK_EQ(count(db, "t"), 10);
    CHECK(!db.inTransaction());
}

TEST(failed_statement_keeps_explicit_transaction_when_nothing_changed) {
    Database db(mtest::freshDir("txn_failkeep"), smallCache());
    db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
    db.execute("BEGIN");
    db.execute(insertRange("t", 0, 5));
    CHECK_THROWS_MSG(db.execute("INSERT INTO t VALUES (1, 'dup', 1)"), "Duplicate");
    CHECK(db.inTransaction());
    CHECK_THROWS(db.execute("SELECT nope FROM t"));
    CHECK(db.inTransaction());
    db.execute("COMMIT");
    CHECK_EQ(count(db, "t"), 5);
}

TEST(transaction_control_errors) {
    Database db(mtest::freshDir("txn_errors"), smallCache());
    CHECK_THROWS_MSG(db.execute("COMMIT"), "without an active transaction");
    CHECK_THROWS_MSG(db.execute("ROLLBACK"), "without an active transaction");
    db.execute("BEGIN TRANSACTION");
    CHECK_THROWS_MSG(db.execute("BEGIN"), "already active");
    CHECK_THROWS_MSG(db.execute("CREATE TABLE x (a INT)"), "not allowed inside a transaction");
    CHECK_THROWS_MSG(db.execute("CHECKPOINT"), "not allowed inside a transaction");
    db.execute("ROLLBACK WORK");
    db.execute("START TRANSACTION");
    db.execute("COMMIT WORK");
    db.execute("CREATE TABLE x (a INT)");  // fine outside a transaction
}

TEST(workspace_refuses_database_switch_inside_transaction) {
    Workspace ws(mtest::freshDir("txn_ws"));
    ws.execute("CREATE DATABASE other");
    ws.execute("BEGIN");
    CHECK_THROWS_MSG(ws.execute("USE other"), "COMMIT or ROLLBACK first");
    CHECK_THROWS_MSG(ws.execute("CREATE DATABASE third"), "COMMIT or ROLLBACK first");
    CHECK_THROWS_MSG(ws.use("other"), "COMMIT or ROLLBACK first");
    ws.execute("COMMIT");
    ws.execute("USE other");
    CHECK_EQ(ws.currentName(), std::string("other"));
}

TEST(crash_undoes_uncommitted_stolen_pages) {
    const std::string dir = mtest::freshDir("txn_crash_undo");
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute(insertRange("t", 0, 100));
        db.execute("BEGIN");
        db.execute(insertRange("t", 100, 4000));  // far more pages than the 8-page cache
        db.execute("UPDATE t SET grp = 50 WHERE id < 100");
        db.crashForTesting();
    }
    Database db(dir, smallCache());
    CHECK(db.recoveryReport().ran);
    CHECK_EQ(db.recoveryReport().rolledBack, 1u);
    CHECK(db.recoveryReport().pagesUndone > 0);
    std::map<int64_t, int64_t> model;
    for (int i = 0; i < 100; ++i) model[i] = i % 7;
    checkConsistent(db, "t", model);
}

TEST(crash_redoes_committed_work_lost_from_data_files) {
    const std::string dir = mtest::freshDir("txn_crash_redo");
    const std::string tbl = (fs::path(dir) / "t.tbl").string();
    const std::string idx = (fs::path(dir) / "pk_t.idx").string();
    const std::string saved = mtest::freshDir("txn_crash_redo_copy");
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute(insertRange("t", 0, 20));
        db.execute("CHECKPOINT");
        fs::copy_file(tbl, fs::path(saved) / "t.tbl", fs::copy_options::overwrite_existing);
        fs::copy_file(idx, fs::path(saved) / "pk_t.idx", fs::copy_options::overwrite_existing);
        db.execute("BEGIN");
        db.execute(insertRange("t", 20, 1500));
        db.execute("DELETE FROM t WHERE id < 5");
        db.execute("COMMIT");
        db.crashForTesting();
    }
    // Pretend none of the committed data pages reached the disk: only the log did.
    fs::copy_file(fs::path(saved) / "t.tbl", tbl, fs::copy_options::overwrite_existing);
    fs::copy_file(fs::path(saved) / "pk_t.idx", idx, fs::copy_options::overwrite_existing);
    Database db(dir, smallCache());
    CHECK_EQ(db.recoveryReport().committed, 1u);
    CHECK(db.recoveryReport().pagesRedone > 0);
    std::map<int64_t, int64_t> model;
    for (int i = 5; i < 1500; ++i) model[i] = i % 7;
    checkConsistent(db, "t", model);
}

TEST(torn_log_tail_is_ignored) {
    const std::string dir = mtest::freshDir("txn_torn");
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute(insertRange("t", 0, 30));
        db.crashForTesting();
    }
    {  // half a record at the end, as left by a crash in the middle of a write
        std::ofstream out((fs::path(dir) / "wal.log").string(), std::ios::binary | std::ios::app);
        out.write("\x40\x00\x00\x00garbage", 11);
    }
    CHECK(WriteAheadLog::readAll((fs::path(dir) / "wal.log").string()).size() > 0);
    Database db(dir, smallCache());
    CHECK_EQ(count(db, "t"), 30);
}

TEST(wal_records_round_trip_and_detect_corruption) {
    const std::string path = (fs::path(mtest::freshDir("txn_walfmt")) / "wal.log").string();
    {
        WriteAheadLog log(path, false);
        LogRecord r;
        r.type = LogType::PageBefore;
        r.txn = 7;
        r.file = "t.tbl";
        r.page = 3;
        r.image = std::string(PAGE_SIZE, 'x');
        CHECK_EQ(log.append(r), 1u);
        r.type = LogType::Commit;
        r.image.clear();
        CHECK_EQ(log.append(r), 2u);
        log.flush(false);
    }
    std::vector<LogRecord> recs = WriteAheadLog::readAll(path);
    CHECK_EQ(recs.size(), 2u);
    CHECK(recs[0].type == LogType::PageBefore);
    CHECK_EQ(recs[0].file, std::string("t.tbl"));
    CHECK_EQ(recs[0].page, 3u);
    CHECK_EQ(recs[0].image.size(), static_cast<size_t>(PAGE_SIZE));
    CHECK(recs[1].type == LogType::Commit);
    {  // flip one byte inside the second record: it must be rejected
        std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(-3, std::ios::end);
        f.put('Z');
    }
    CHECK_EQ(WriteAheadLog::readAll(path).size(), 1u);
    WriteAheadLog reopened(path, false);  // continues the LSN sequence
    CHECK_EQ(reopened.nextLsn(), 2u);
}

TEST(checkpoint_empties_log_and_clean_close_leaves_no_work) {
    const std::string dir = mtest::freshDir("txn_ckpt");
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute(insertRange("t", 0, 200));
        CHECK(db.transactions().log().sizeBytes() > 4096);
        db.execute("CHECKPOINT");
        CHECK(db.transactions().log().sizeBytes() < 200);
        db.execute(insertRange("t", 200, 210));
    }
    Database db(dir, smallCache());
    CHECK(!db.recoveryReport().ran);  // the destructor checkpointed
    CHECK_EQ(count(db, "t"), 210);
}

TEST(unfinished_transaction_is_rolled_back_on_close) {
    const std::string dir = mtest::freshDir("txn_close");
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute(insertRange("t", 0, 10));
        db.execute("BEGIN");
        db.execute(insertRange("t", 10, 500));
    }
    Database db(dir, smallCache());
    CHECK_EQ(count(db, "t"), 10);
}

// Random workload with random COMMIT / ROLLBACK / crash, checked against an
// in-memory model of the committed state.
TEST(randomized_transactions_with_crashes) {
    const std::string dir = mtest::freshDir("txn_random");
    std::mt19937 rng(20261209);
    std::map<int64_t, int64_t> committed;
    {
        Database db(dir, smallCache());
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, name TEXT, grp INT)");
        db.execute("CREATE INDEX t_grp ON t (grp)");
    }
    for (int round = 0; round < 40; ++round) {
        Database db(dir, smallCache());
        checkConsistent(db, "t", committed);
        std::map<int64_t, int64_t> work = committed;
        db.execute("BEGIN");
        const int ops = 1 + static_cast<int>(rng() % 6);
        for (int k = 0; k < ops; ++k) {
            const int kind = static_cast<int>(rng() % 3);
            if (kind == 0) {  // insert a batch of new keys
                std::string sql = "INSERT INTO t VALUES ";
                const int n = 1 + static_cast<int>(rng() % 120);
                int added = 0;
                for (int i = 0; i < n; ++i) {
                    const int64_t id = static_cast<int64_t>(rng() % 5000);
                    if (work.count(id)) continue;
                    const int64_t grp = static_cast<int64_t>(rng() % 10);
                    work[id] = grp;
                    sql += (added++ ? "," : "") + std::string("(") + std::to_string(id) + ", 'x" +
                           std::string(rng() % 60, 'y') + "', " + std::to_string(grp) + ")";
                }
                if (added) db.execute(sql);
            } else if (kind == 1) {  // update a group
                const int64_t g = static_cast<int64_t>(rng() % 10), ng = static_cast<int64_t>(rng() % 10);
                db.execute("UPDATE t SET grp = " + std::to_string(ng) + " WHERE grp = " + std::to_string(g));
                for (auto& [id, grp] : work)
                    if (grp == g) grp = ng;
            } else {  // delete a key range
                const int64_t lo = static_cast<int64_t>(rng() % 5000);
                db.execute("DELETE FROM t WHERE id >= " + std::to_string(lo) + " AND id < " + std::to_string(lo + 300));
                for (auto it = work.lower_bound(lo); it != work.end() && it->first < lo + 300;) it = work.erase(it);
            }
        }
        const int end = static_cast<int>(rng() % 4);
        if (end == 0) {
            db.execute("ROLLBACK");
        } else if (end == 1) {
            db.crashForTesting();  // uncommitted work is lost
        } else if (end == 2) {
            db.execute("COMMIT");
            committed = work;
            db.crashForTesting();  // committed work must survive
        } else {
            db.execute("COMMIT");
            committed = work;
        }
    }
    Database db(dir, smallCache());
    checkConsistent(db, "t", committed);
}

int main() { return mtest::runAll(); }
