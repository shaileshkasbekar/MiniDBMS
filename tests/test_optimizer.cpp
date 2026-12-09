// Tests for the cost-based optimizer: every join algorithm gives the same
// rows, predicates are pushed down to indexes, join order follows the
// estimates, and statistics change access paths.

#include <algorithm>
#include <random>

#include "engine/database.h"
#include "test_framework.h"

using namespace minidb;

namespace {

using Table = std::vector<std::vector<std::string>>;

Table text(const QueryResult& r) {
    Table t;
    for (const Row& row : r.rows) {
        std::vector<std::string> line;
        for (const Value& v : row) line.push_back(v.toString());
        t.push_back(line);
    }
    return t;
}

Table sorted(Table t) {
    std::sort(t.begin(), t.end());
    return t;
}

QueryResult q(Database& db, const std::string& sql) { return db.execute(sql); }

bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

void fill(Database& db, const std::string& table, int rows, int keys, std::mt19937& rng) {
    std::string sql = "INSERT INTO " + table + " VALUES ";
    for (int i = 0; i < rows; ++i) {
        const int k = static_cast<int>(rng() % static_cast<unsigned>(keys + 1));
        sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," + (k == keys ? "NULL" : std::to_string(k)) +
               ",'t" + std::to_string(k % 7) + "')";
    }
    q(db, sql);
}

}  // namespace

TEST(all_join_algorithms_agree_randomized) {
    Database db(mtest::freshDir("opt_agree"), DatabaseOptions{false, 64});
    db.executeScript(
        "CREATE TABLE a (id INT PRIMARY KEY, k INT, t TEXT);"
        "CREATE TABLE b (id INT PRIMARY KEY, k INT, t TEXT);"
        "CREATE TABLE c (id INT PRIMARY KEY, k INT, t TEXT);"
        "CREATE INDEX b_k ON b (k); CREATE INDEX c_t ON c (t);");
    std::mt19937 rng(77);
    fill(db, "a", 150, 20, rng);
    fill(db, "b", 120, 20, rng);
    fill(db, "c", 60, 20, rng);
    const std::vector<std::string> queries = {
        "SELECT a.id, b.id FROM a JOIN b ON a.k = b.k",
        "SELECT a.id, b.id FROM a JOIN b ON a.k = b.k AND a.t = b.t WHERE a.id < 100",
        "SELECT a.id, b.id, c.id FROM a JOIN b ON a.k = b.k JOIN c ON c.t = b.t WHERE c.id < 20",
        "SELECT a.id, c.id FROM a CROSS JOIN c WHERE a.k = c.k AND c.id > 50",
        "SELECT a.id, b.id FROM a JOIN b ON a.k < b.k WHERE a.id < 10 AND b.id < 10",
        "SELECT b.k, COUNT(*) FROM a JOIN b ON a.k = b.k GROUP BY b.k",
        "SELECT a.id FROM a JOIN (SELECT k FROM b WHERE id < 30) s ON s.k = a.k",
    };
    for (const std::string& sql : queries) {
        db.setJoinStrategy(JoinStrategy::NestedLoop);
        const Table expected = sorted(text(q(db, sql)));
        CHECK(!expected.empty());
        for (JoinStrategy st : {JoinStrategy::Auto, JoinStrategy::Hash, JoinStrategy::SortMerge, JoinStrategy::IndexNestedLoop}) {
            db.setJoinStrategy(st);
            QueryResult r = q(db, sql);
            if (sorted(text(r)) != expected) MT_FAIL("strategy " << joinStrategyName(st) << " differs for: " << sql);
            ++mtest::checkCount();
        }
    }
    db.setJoinStrategy(JoinStrategy::SortMerge);
    CHECK(has(q(db, queries[0]).accessPath, "[sort-merge join]"));
    db.setJoinStrategy(JoinStrategy::IndexNestedLoop);
    CHECK(has(q(db, queries[0]).accessPath, "[index nested loop join]"));
}

TEST(predicates_are_pushed_down_to_indexes) {
    Database db(mtest::freshDir("opt_pushdown"));
    db.executeScript(
        "CREATE TABLE d (id INT PRIMARY KEY, name TEXT);"
        "CREATE TABLE s (id INT PRIMARY KEY, d INT, name TEXT);");
    std::string sql = "INSERT INTO s VALUES ";
    for (int i = 0; i < 500; ++i) sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," + std::to_string(i % 10) + ",'s')";
    q(db, sql);
    q(db, "INSERT INTO d VALUES (0,'zero'),(1,'one'),(2,'two'),(3,'three'),(4,'four'),(5,'5'),(6,'6'),(7,'7'),(8,'8'),(9,'9')");
    QueryResult r = q(db, "SELECT s.id, d.name FROM s JOIN d ON s.d = d.id WHERE s.id = 42");
    CHECK_EQ(r.rows.size(), 1u);
    CHECK_EQ(r.rows[0][1].toString(), std::string("two"));
    // s is read through its primary key, not scanned: few rows examined.
    CHECK(r.rowsExamined <= 12u);
    QueryResult e = q(db, "EXPLAIN SELECT s.id FROM s JOIN d ON s.d = d.id WHERE s.id = 42");
    bool lookup = false;
    for (const Row& row : e.rows) lookup = lookup || has(row[1].toString(), "INDEX LOOKUP on s using pk_s");
    CHECK(lookup);
}

TEST(join_order_and_index_nested_loop_follow_estimates) {
    Database db(mtest::freshDir("opt_order"), DatabaseOptions{false, 256});
    db.executeScript(
        "CREATE TABLE big (id INT PRIMARY KEY, m INT, v INT);"
        "CREATE TABLE mid (id INT PRIMARY KEY, x INT);"
        "CREATE TABLE tiny (id INT PRIMARY KEY, label TEXT);");
    std::string sql = "INSERT INTO big VALUES ";
    for (int i = 0; i < 3000; ++i) sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," + std::to_string(i % 300) + "," + std::to_string(i) + ")";
    q(db, sql);
    sql = "INSERT INTO mid VALUES ";
    for (int i = 0; i < 300; ++i) sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," + std::to_string(i % 3) + ")";
    q(db, sql);
    q(db, "INSERT INTO tiny VALUES (0, 'zero'), (1, 'one')");
    q(db, "ANALYZE");
    const std::string query =
        "SELECT COUNT(*) FROM big b JOIN mid m ON b.m = m.id JOIN tiny t ON m.x = t.id WHERE t.label = 'one'";
    QueryResult r = q(db, query);
    CHECK_EQ(r.rows[0][0].asInt(), 1000);
    // The optimizer starts from the small, filtered table.
    CHECK(r.accessPath.rfind("tiny t", 0) == 0);
    QueryResult e = q(db, "EXPLAIN " + query);
    bool order = false;
    for (const Row& row : e.rows) order = order || row[0].toString() == "join order";
    CHECK(order);
    // A handful of outer rows against a big indexed table: index nested loop.
    QueryResult inl = q(db, "SELECT b.v FROM mid m JOIN big b ON b.id = m.id WHERE m.id < 3");
    CHECK_EQ(inl.rows.size(), 3u);
    CHECK(has(inl.accessPath, "[index nested loop join]") || has(inl.accessPath, "[nested loop join]"));
    CHECK(inl.rowsExamined < 100u);
    // The JSON plan carries estimates and actual row counts.
    CHECK(has(r.planJson, "\"estRows\""));
    CHECK(has(r.planJson, "\"rows\""));
}

TEST(statistics_turn_wide_index_ranges_into_scans) {
    Database db(mtest::freshDir("opt_stats"));
    q(db, "CREATE TABLE t (id INT PRIMARY KEY, v INT)");
    std::string sql = "INSERT INTO t VALUES ";
    for (int i = 0; i < 1000; ++i) sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," + std::to_string(i) + ")";
    q(db, sql);
    // Without statistics the rule-based choice (index) is kept.
    CHECK(has(q(db, "SELECT COUNT(*) FROM t WHERE id > 10").accessPath, "INDEX RANGE SCAN"));
    q(db, "ANALYZE t");
    CHECK(has(q(db, "SELECT COUNT(*) FROM t WHERE id > 10").accessPath, "FULL TABLE SCAN"));
    CHECK(has(q(db, "SELECT COUNT(*) FROM t WHERE id > 990").accessPath, "INDEX RANGE SCAN"));
    CHECK(has(q(db, "SELECT v FROM t WHERE id = 5").accessPath, "INDEX LOOKUP"));
    CHECK_EQ(q(db, "SELECT COUNT(*) FROM t WHERE id > 10").rows[0][0].asInt(), 989);
}

int main() { return mtest::runAll(); }
