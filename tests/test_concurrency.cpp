// Tests for concurrency: the lock manager (S/X compatibility, FIFO waits,
// upgrades, deadlock detection, timeouts) and multi-session behaviour
// (isolation of uncommitted data, a single writing transaction, deadlock
// victims rolled back, parallel sessions in different databases) with real
// threads, plus a randomized bank-transfer stress test.

#include <atomic>
#include <chrono>
#include <random>
#include <thread>

#include "engine/session.h"
#include "sql/parser.h"
#include "test_framework.h"
#include "txn/lock_manager.h"

using namespace minidb;
using namespace std::chrono_literals;

namespace {

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int64_t scalar(Session& s, const std::string& sql) { return s.execute(sql).rows[0][0].asInt(); }

}  // namespace

// ------------------------------------------------------------ lock manager

TEST(shared_locks_are_compatible_exclusive_waits) {
    LockManager lm(2000ms);
    lm.acquire(1, "t", LockMode::Shared);
    lm.acquire(2, "t", LockMode::Shared);  // S + S: no wait
    CHECK(lm.holds(1, "t", LockMode::Shared));
    std::atomic<bool> got{false};
    std::thread w([&] {
        lm.acquire(3, "t", LockMode::Exclusive);
        got = true;
    });
    sleepMs(100);
    CHECK(!got);  // X waits for both S holders
    lm.releaseAll(1);
    sleepMs(50);
    CHECK(!got);
    lm.releaseAll(2);
    w.join();
    CHECK(got);
    CHECK(lm.holds(3, "t", LockMode::Exclusive));
    // A new S request waits behind the X holder.
    CHECK_THROWS_MSG([&] {
        LockManager quick(100ms);
        quick.acquire(1, "r", LockMode::Exclusive);
        quick.acquire(2, "r", LockMode::Shared);
    }(), "Lock wait timeout");
    lm.releaseAll(3);
    CHECK(lm.snapshot().empty());
    CHECK(lm.stats().waits >= 1u);
}

TEST(upgrade_from_shared_to_exclusive) {
    LockManager lm(1000ms);
    lm.acquire(1, "t", LockMode::Shared);
    lm.acquire(1, "t", LockMode::Exclusive);  // sole holder: immediate
    CHECK(lm.holds(1, "t", LockMode::Exclusive));
    lm.acquire(1, "t", LockMode::Shared);  // already stronger: no change
    lm.releaseAll(1);
    // Two S holders that both upgrade: a deadlock, one is the victim.
    lm.acquire(1, "u", LockMode::Shared);
    lm.acquire(2, "u", LockMode::Shared);
    std::atomic<int> deadlocks{0}, upgrades{0};
    auto upgrade = [&](uint64_t owner) {
        try {
            lm.acquire(owner, "u", LockMode::Exclusive);
            ++upgrades;
            sleepMs(20);
        } catch (const DeadlockError&) {
            ++deadlocks;
        }
        lm.releaseAll(owner);
    };
    std::thread a(upgrade, 1);
    sleepMs(50);
    std::thread b(upgrade, 2);
    a.join();
    b.join();
    CHECK_EQ(deadlocks.load(), 1);
    CHECK_EQ(upgrades.load(), 1);
}

TEST(deadlock_cycle_is_detected) {
    LockManager lm(3000ms);
    lm.acquire(1, "a", LockMode::Exclusive);
    lm.acquire(2, "b", LockMode::Exclusive);
    std::atomic<bool> firstDone{false};
    std::thread t1([&] {
        lm.acquire(1, "b", LockMode::Exclusive);  // waits for 2
        firstDone = true;
        lm.releaseAll(1);
    });
    sleepMs(100);
    // 2 -> a would close the cycle 2 -> 1 -> 2: 2 is the victim, at once.
    const auto start = std::chrono::steady_clock::now();
    CHECK_THROWS_MSG(lm.acquire(2, "a", LockMode::Exclusive), "Deadlock detected");
    CHECK(std::chrono::steady_clock::now() - start < 1000ms);
    lm.releaseAll(2);  // the victim rolls back
    t1.join();
    CHECK(firstDone);
    CHECK_EQ(lm.stats().deadlocks, 1u);
    // A three-way cycle.
    lm.acquire(1, "x", LockMode::Exclusive);
    lm.acquire(2, "y", LockMode::Exclusive);
    lm.acquire(3, "z", LockMode::Exclusive);
    std::thread w1([&] {
        try {
            lm.acquire(1, "y", LockMode::Exclusive);
        } catch (const DeadlockError&) {
        }
        lm.releaseAll(1);
    });
    std::thread w2([&] {
        try {
            lm.acquire(2, "z", LockMode::Exclusive);
        } catch (const DeadlockError&) {
        }
        lm.releaseAll(2);
    });
    sleepMs(100);
    CHECK_THROWS_MSG(lm.acquire(3, "x", LockMode::Exclusive), "Deadlock");
    lm.releaseAll(3);
    w1.join();
    w2.join();
}

// ----------------------------------------------------------------- sessions

TEST(uncommitted_changes_are_invisible_to_other_sessions) {
    SessionManager mgr(mtest::freshDir("conc_isolation"), false, DatabaseOptions{false, 64});
    auto a = mgr.session("a");
    auto b = mgr.session("b");
    a->executeScript(
        "CREATE TABLE acc (id INT PRIMARY KEY, bal INT); INSERT INTO acc VALUES (1, 100);"
        "CREATE TABLE other (id INT); INSERT INTO other VALUES (7);");
    a->execute("BEGIN");
    a->execute("UPDATE acc SET bal = 50 WHERE id = 1");
    CHECK(a->inTransaction());
    CHECK(!b->inTransaction());
    // Other tables are readable while the transaction is open.
    CHECK_EQ(scalar(*b, "SELECT id FROM other"), 7);
    // The changed table waits for COMMIT and then shows the committed value.
    std::atomic<int64_t> seen{-1};
    std::thread reader([&] { seen = scalar(*b, "SELECT bal FROM acc WHERE id = 1"); });
    sleepMs(150);
    CHECK_EQ(seen.load(), -1);
    a->execute("COMMIT");
    reader.join();
    CHECK_EQ(seen.load(), 50);
    // ROLLBACK: the reader sees the old value.
    a->execute("BEGIN");
    a->execute("UPDATE acc SET bal = 0");
    std::thread reader2([&] { seen = scalar(*b, "SELECT bal FROM acc"); });
    sleepMs(100);
    a->execute("ROLLBACK");
    reader2.join();
    CHECK_EQ(seen.load(), 50);
    // COMMIT of another session's transaction is refused.
    a->execute("BEGIN");
    CHECK_THROWS_MSG(b->execute("COMMIT"), "without an active transaction");
    a->execute("COMMIT");
}

TEST(one_writing_transaction_at_a_time_with_timeout) {
    SessionManager mgr(mtest::freshDir("conc_writer"), false, DatabaseOptions{false, 64});
    mgr.setLockTimeout(300ms);
    auto a = mgr.session("a");
    auto b = mgr.session("b");
    a->executeScript("CREATE TABLE t (id INT PRIMARY KEY); CREATE TABLE u (id INT PRIMARY KEY);");
    a->execute("BEGIN");
    a->execute("INSERT INTO t VALUES (1)");
    // A write to another table still waits for the transaction lock.
    CHECK_THROWS_MSG(b->execute("INSERT INTO u VALUES (1)"), "Lock wait timeout");
    CHECK_THROWS_MSG(b->execute("BEGIN"), "Lock wait timeout");
    a->execute("COMMIT");
    b->execute("INSERT INTO u VALUES (1)");  // now free
    CHECK_EQ(scalar(*b, "SELECT COUNT(*) FROM t"), 1);
    bool sawLock = false;
    a->execute("BEGIN");
    a->execute("INSERT INTO t VALUES (2)");
    for (const LockInfo& l : mgr.locks("main")) sawLock = sawLock || (l.resource == "t" && l.mode == LockMode::Exclusive);
    CHECK(sawLock);
    a->execute("ROLLBACK");
    CHECK(mgr.locks("main").empty());
}

TEST(deadlock_between_sessions_rolls_back_the_victim) {
    SessionManager mgr(mtest::freshDir("conc_deadlock"), false, DatabaseOptions{false, 64});
    mgr.setLockTimeout(5000ms);
    auto a = mgr.session("a");
    auto b = mgr.session("b");
    a->executeScript(
        "CREATE TABLE a_tbl (id INT PRIMARY KEY, v INT); INSERT INTO a_tbl VALUES (1, 1);"
        "CREATE TABLE b_tbl (id INT PRIMARY KEY, v INT); INSERT INTO b_tbl VALUES (1, 1);");
    b->execute("BEGIN");
    b->execute("UPDATE b_tbl SET v = 2");  // b: X on b_tbl
    // a reads both tables: gets S on a_tbl, then waits for b_tbl.
    std::atomic<int64_t> joined{-1};
    std::thread reader([&] {
        joined = scalar(*a, "SELECT COUNT(*) FROM a_tbl x JOIN b_tbl y ON x.id = y.id");
    });
    sleepMs(150);
    // b now needs a_tbl, which a holds: cycle. b (the requester) is the victim.
    CHECK_THROWS_MSG(b->execute("UPDATE a_tbl SET v = 3"), "Deadlock detected");
    CHECK(!b->inTransaction());
    reader.join();
    CHECK_EQ(joined.load(), 1);
    // b's first update was rolled back.
    CHECK_EQ(scalar(*a, "SELECT v FROM b_tbl"), 1);
    CHECK(mgr.lockStats("main").deadlocks >= 1u);
}

TEST(sessions_in_different_databases_run_in_parallel) {
    SessionManager mgr(mtest::freshDir("conc_dbs"), false, DatabaseOptions{false, 64});
    auto a = mgr.session("a");
    auto b = mgr.session("b");
    a->execute("CREATE DATABASE shop");
    b->execute("USE shop");
    CHECK_EQ(b->currentDatabase(), std::string("shop"));
    CHECK_EQ(a->currentDatabase(), std::string("main"));
    a->execute("CREATE TABLE t (id INT)");
    b->execute("CREATE TABLE t (id INT, name TEXT)");
    a->execute("BEGIN");
    a->execute("INSERT INTO t VALUES (1)");
    b->execute("INSERT INTO t VALUES (1, 'x')");  // another database: no waiting
    a->execute("COMMIT");
    CHECK_EQ(a->execute("DESCRIBE t").rows.size(), 1u);
    CHECK_EQ(b->execute("DESCRIBE t").rows.size(), 2u);
    CHECK_THROWS_MSG(a->execute("DROP DATABASE shop"), "other session");
    b->execute("USE main");
    a->execute("DROP DATABASE shop");
    CHECK_EQ(mgr.sessions().size(), 2u);
    mgr.closeSession("b");
    CHECK_EQ(mgr.sessions().size(), 1u);
}

TEST(footprint_finds_tables_views_and_cascades) {
    SessionManager mgr(mtest::freshDir("conc_footprint"));
    auto s = mgr.session("s");
    s->executeScript(
        "CREATE TABLE p (id INT PRIMARY KEY);"
        "CREATE TABLE c (id INT PRIMARY KEY, p INT REFERENCES p ON DELETE CASCADE);"
        "CREATE TABLE g (id INT PRIMARY KEY, c INT REFERENCES c ON DELETE CASCADE);"
        "CREATE VIEW vc AS SELECT * FROM c;");
    s->withDatabase([&](Database& db) {
        auto fp = [&](const std::string& sql) {
            std::vector<Statement> st = parseSql(sql);
            return SessionManager::footprint(st[0], db.catalog());
        };
        auto f1 = fp("SELECT * FROM vc WHERE id IN (SELECT id FROM g)");
        CHECK(f1.reads == std::set<std::string>({"c", "g"}));
        CHECK(!f1.needsWriter);
        auto f2 = fp("DELETE FROM p WHERE id = 1");
        CHECK(f2.writes == std::set<std::string>({"p", "c", "g"}));
        CHECK(f2.needsWriter);
        auto f3 = fp("WITH x AS (SELECT * FROM p) SELECT * FROM x");
        CHECK(f3.reads == std::set<std::string>({"p"}));
        auto f4 = fp("INSERT INTO c VALUES (1, 1)");
        CHECK(f4.writes == std::set<std::string>({"c"}));
        CHECK(f4.reads == std::set<std::string>({"p"}));
    });
}

// ------------------------------------------- randomized: concurrent transfers

TEST(concurrent_transfers_keep_the_total_constant) {
    SessionManager mgr(mtest::freshDir("conc_bank"), false, DatabaseOptions{false, 64});
    mgr.setLockTimeout(4000ms);
    {
        auto setup = mgr.session("setup");
        setup->execute("CREATE TABLE acc (id INT PRIMARY KEY, bal INT)");
        std::string sql = "INSERT INTO acc VALUES ";
        for (int i = 0; i < 20; ++i) sql += (i ? "," : "") + std::string("(") + std::to_string(i) + ", 1000)";
        setup->execute(sql);
        mgr.closeSession("setup");
    }
    const int64_t total = 20 * 1000;
    std::atomic<int> committed{0}, retried{0}, badSums{0}, sums{0};
    std::atomic<bool> stop{false};
    auto writer = [&](int w) {
        auto s = mgr.session("writer" + std::to_string(w));
        std::mt19937 rng(static_cast<unsigned>(w * 31 + 7));
        for (int i = 0; i < 25; ++i) {
            const int from = static_cast<int>(rng() % 20), to = static_cast<int>(rng() % 20), amount = static_cast<int>(rng() % 50);
            try {
                s->execute("BEGIN");
                s->execute("UPDATE acc SET bal = bal - " + std::to_string(amount) + " WHERE id = " + std::to_string(from));
                s->execute("UPDATE acc SET bal = bal + " + std::to_string(amount) + " WHERE id = " + std::to_string(to));
                if (rng() % 5 == 0) s->execute("ROLLBACK");
                else {
                    s->execute("COMMIT");
                    ++committed;
                }
            } catch (const DbError&) {
                ++retried;
                if (s->inTransaction()) s->execute("ROLLBACK");
            }
        }
    };
    auto reader = [&](int r) {
        auto s = mgr.session("reader" + std::to_string(r));
        while (!stop) {
            try {
                if (scalar(*s, "SELECT SUM(bal) FROM acc") != total) ++badSums;
                ++sums;
            } catch (const LockTimeoutError&) {
            }
        }
    };
    std::vector<std::thread> threads;
    for (int r = 0; r < 3; ++r) threads.emplace_back(reader, r);
    std::vector<std::thread> writers;
    for (int w = 0; w < 4; ++w) writers.emplace_back(writer, w);
    for (auto& t : writers) t.join();
    stop = true;
    for (auto& t : threads) t.join();
    CHECK_EQ(badSums.load(), 0);  // no reader ever saw half a transfer
    CHECK(sums.load() > 0);
    CHECK(committed.load() > 0);
    auto check = mgr.session("check");
    CHECK_EQ(scalar(*check, "SELECT SUM(bal) FROM acc"), total);
}

int main() { return mtest::runAll(); }
