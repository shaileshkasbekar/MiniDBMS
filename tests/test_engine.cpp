// End-to-end tests: SQL text in, results out, through the whole engine.

#include <filesystem>
#include <random>

#include "engine/database.h"
#include "engine/result_format.h"
#include "test_framework.h"

using namespace minidb;

namespace {

QueryResult q(Database& db, const std::string& sql) { return db.execute(sql); }

Value scalar(Database& db, const std::string& sql) {
    QueryResult r = db.execute(sql);
    if (r.rows.size() != 1 || r.rows[0].size() != 1) MT_FAIL("expected a single value from: " << sql);
    return r.rows[0][0];
}

// Column 0 of every row, as integers.
std::vector<int64_t> ints(const QueryResult& r) {
    std::vector<int64_t> out;
    for (const Row& row : r.rows) out.push_back(row[0].asInt());
    return out;
}

void createUsers(Database& db) {
    db.executeScript(
        "CREATE TABLE users (id INT PRIMARY KEY, name TEXT NOT NULL, age INT, score DOUBLE);"
        "INSERT INTO users VALUES (1, 'Asha', 21, 88.5), (2, 'Rahul', 19, 72.0), (3, 'Meera', 23, 91.25),"
        "                         (4, 'Karan', NULL, 65.0), (5, 'Neha', 21, NULL);");
}

}  // namespace

TEST(create_insert_select_basic) {
    Database db(mtest::freshDir("eng_basic"));
    createUsers(db);
    QueryResult r = q(db, "SELECT * FROM users");
    CHECK(r.columns == std::vector<std::string>({"id", "name", "age", "score"}));
    CHECK_EQ(r.rows.size(), 5u);

    r = q(db, "SELECT name FROM users WHERE id = 3");
    CHECK_EQ(r.rows.size(), 1u);
    CHECK_EQ(r.rows[0][0], Value::Text("Meera"));
    CHECK(r.accessPath.find("INDEX LOOKUP") != std::string::npos);
    CHECK_EQ(r.rowsExamined, 1u);

    r = q(db, "SELECT id FROM users WHERE age = 21 AND score > 80");
    CHECK(ints(r) == std::vector<int64_t>({1}));

    r = q(db, "INSERT INTO users (id, name) VALUES (6, 'Zoya')");
    CHECK_EQ(r.rowsAffected, 1u);
    CHECK(scalar(db, "SELECT age FROM users WHERE id = 6").isNull());
}

TEST(where_null_semantics_and_operators) {
    Database db(mtest::freshDir("eng_null"));
    createUsers(db);
    // NULL never satisfies a comparison (three-valued logic).
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE age > 0"), Value::Int(4));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE NOT age > 20"), Value::Int(1));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE age IS NULL"), Value::Int(1));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE age IS NOT NULL"), Value::Int(4));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE age = NULL"), Value::Int(0));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE age > 100 OR score IS NULL"), Value::Int(1));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE id BETWEEN 2 AND 4"), Value::Int(3));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE id != 2 AND id <> 3"), Value::Int(3));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE name = 'Asha' OR name = 'Neha'"), Value::Int(2));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE name > 'M'"), Value::Int(3));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE (age + 1) * 2 = 44"), Value::Int(2));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE score / 2 > 45"), Value::Int(1));
    CHECK_THROWS_MSG(q(db, "SELECT * FROM users WHERE name > 5"), "cannot compare");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM users WHERE age / 0 = 1"), "Division by zero");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM users WHERE nope = 1"), "Unknown column 'nope'");
}

TEST(order_by_limit_and_aggregates) {
    Database db(mtest::freshDir("eng_order"));
    createUsers(db);
    CHECK(ints(q(db, "SELECT id FROM users ORDER BY age DESC, id")) == std::vector<int64_t>({3, 1, 5, 2, 4}));
    CHECK(ints(q(db, "SELECT id FROM users ORDER BY age")) == std::vector<int64_t>({4, 2, 1, 5, 3}));  // NULL first
    CHECK(ints(q(db, "SELECT id FROM users ORDER BY name LIMIT 2")) == std::vector<int64_t>({1, 4}));
    CHECK_EQ(q(db, "SELECT id FROM users LIMIT 0").rows.size(), 0u);
    CHECK_EQ(q(db, "SELECT id FROM users LIMIT 3").rows.size(), 3u);

    QueryResult r = q(db, "SELECT COUNT(*), COUNT(age), SUM(age), AVG(score), MIN(name), MAX(score) FROM users");
    CHECK(r.columns == std::vector<std::string>({"COUNT(*)", "COUNT(age)", "SUM(age)", "AVG(score)", "MIN(name)",
                                                 "MAX(score)"}));
    CHECK_EQ(r.rows[0][0], Value::Int(5));
    CHECK_EQ(r.rows[0][1], Value::Int(4));
    CHECK_EQ(r.rows[0][2], Value::Int(84));
    CHECK_EQ(r.rows[0][3], Value::Double((88.5 + 72.0 + 91.25 + 65.0) / 4));
    CHECK_EQ(r.rows[0][4], Value::Text("Asha"));
    CHECK_EQ(r.rows[0][5], Value::Double(91.25));

    r = q(db, "SELECT COUNT(*), SUM(age), MAX(age) FROM users WHERE id > 100");
    CHECK_EQ(r.rows[0][0], Value::Int(0));
    CHECK(r.rows[0][1].isNull() && r.rows[0][2].isNull());
    CHECK_THROWS_MSG(q(db, "SELECT id, COUNT(*) FROM users"), "GROUP BY");
    CHECK_THROWS_MSG(q(db, "SELECT SUM(name) FROM users"), "numeric");
}

TEST(update_and_delete) {
    Database db(mtest::freshDir("eng_update"));
    createUsers(db);
    QueryResult r = q(db, "UPDATE users SET age = age + 1, score = 50 WHERE age = 21");
    CHECK_EQ(r.rowsAffected, 2u);
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users WHERE age = 22"), Value::Int(2));
    CHECK_EQ(scalar(db, "SELECT score FROM users WHERE id = 5"), Value::Double(50.0));

    // Grow a row so it has to move inside / between pages; the PK index must follow it.
    std::string longName(2000, 'x');
    q(db, "UPDATE users SET name = '" + longName + "' WHERE id = 2");
    q(db, "UPDATE users SET name = '" + longName + "' WHERE id = 3");
    q(db, "UPDATE users SET name = '" + longName + longName.substr(0, 1500) + "' WHERE id = 1");
    CHECK_EQ(scalar(db, "SELECT name FROM users WHERE id = 3").asText().size(), 2000u);
    CHECK_EQ(scalar(db, "SELECT name FROM users WHERE id = 1").asText().size(), 3500u);
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users"), Value::Int(5));

    r = q(db, "DELETE FROM users WHERE age IS NULL OR id = 1");
    CHECK_EQ(r.rowsAffected, 2u);
    CHECK(ints(q(db, "SELECT id FROM users ORDER BY id")) == std::vector<int64_t>({2, 3, 5}));
    CHECK_EQ(q(db, "SELECT * FROM users WHERE id = 1").rows.size(), 0u);
    r = q(db, "DELETE FROM users");
    CHECK_EQ(r.rowsAffected, 3u);
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users"), Value::Int(0));
    // Keys are free again after delete.
    q(db, "INSERT INTO users VALUES (1, 'again', 30, 1.5)");
    CHECK_EQ(scalar(db, "SELECT name FROM users WHERE id = 1"), Value::Text("again"));
}

TEST(constraints_and_type_checks) {
    Database db(mtest::freshDir("eng_constraints"));
    createUsers(db);
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (1, 'dup', 1, 1)"), "Duplicate value 1");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (NULL, 'x', 1, 1)"), "cannot be NULL");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (9, NULL, 1, 1)"), "cannot be NULL");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES ('9', 'x', 1, 1)"), "Type mismatch");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (9, 'x', 1.5, 1)"), "expected INT");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (9, 'x', 1)"), "Column count");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users (id, nope) VALUES (9, 1)"), "Unknown column");
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (9, 'x', age, 1)"), "not allowed in VALUES");
    CHECK_THROWS_MSG(q(db, "INSERT INTO nope VALUES (1)"), "does not exist");
    // A failing multi-row insert must not insert any of its rows.
    CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (10, 'a', 1, 1), (11, 'b', 1, 1), (10, 'c', 1, 1)"),
                     "Duplicate value 10");
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users"), Value::Int(5));
    // INT values are accepted by DOUBLE columns.
    q(db, "INSERT INTO users VALUES (12, 'int-score', 1, 7)");
    CHECK_EQ(scalar(db, "SELECT score FROM users WHERE id = 12"), Value::Double(7.0));

    // UPDATE uniqueness is checked against the final state.
    CHECK_THROWS_MSG(q(db, "UPDATE users SET id = 2 WHERE id = 1"), "Duplicate value 2");
    q(db, "UPDATE users SET id = id + 100");  // shifts every key; no false conflicts
    CHECK(ints(q(db, "SELECT id FROM users ORDER BY id")) == std::vector<int64_t>({101, 102, 103, 104, 105, 112}));
    CHECK_EQ(scalar(db, "SELECT name FROM users WHERE id = 103"), Value::Text("Meera"));
    CHECK_THROWS_MSG(q(db, "UPDATE users SET name = NULL WHERE id = 101"), "cannot be NULL");

    CHECK_THROWS_MSG(q(db, "CREATE TABLE users (a INT)"), "already exists");
    CHECK_THROWS_MSG(q(db, "CREATE TABLE t2 (a INT, a TEXT)"), "Duplicate column");
    q(db, "CREATE TABLE t2 (a TEXT PRIMARY KEY)");  // TEXT keys use a hashed B+ tree index
    q(db, "INSERT INTO t2 VALUES ('x')");
    CHECK_THROWS_MSG(q(db, "INSERT INTO t2 VALUES ('x')"), "Duplicate value 'x'");
    q(db, "DROP TABLE t2");
    CHECK_THROWS_MSG(q(db, "CREATE TABLE t2 (a INT PRIMARY KEY, b INT PRIMARY KEY)"), "only one PRIMARY KEY");
    q(db, "CREATE TABLE IF NOT EXISTS users (a INT)");  // no error

    q(db, "CREATE TABLE codes (id INT, code INT UNIQUE)");
    q(db, "INSERT INTO codes VALUES (1, 10), (2, NULL), (3, NULL)");  // several NULLs are fine
    CHECK_THROWS_MSG(q(db, "INSERT INTO codes VALUES (4, 10)"), "Duplicate value 10");
}

TEST(secondary_index_and_explain) {
    Database db(mtest::freshDir("eng_index"));
    q(db, "CREATE TABLE t (id INT PRIMARY KEY, grp INT, val INT)");
    std::string sql = "INSERT INTO t VALUES ";
    for (int i = 0; i < 2000; ++i) sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," +
                                         std::to_string(i % 10) + "," + std::to_string(i * 7 % 1000) + ")";
    q(db, sql);

    QueryResult before = q(db, "SELECT id FROM t WHERE val >= 100 AND val < 110 ORDER BY id");
    CHECK(before.accessPath.find("FULL TABLE SCAN") != std::string::npos);
    CHECK_EQ(before.rowsExamined, 2000u);

    QueryResult created = q(db, "CREATE INDEX idx_val ON t (val)");
    CHECK(created.message.find("2000 entries") != std::string::npos);
    QueryResult after = q(db, "SELECT id FROM t WHERE val >= 100 AND val < 110 ORDER BY id");
    CHECK(after.accessPath.find("INDEX RANGE SCAN on t using idx_val (val >= 100 AND val < 110)") != std::string::npos);
    CHECK(ints(after) == ints(before));  // same answer, fewer rows read
    CHECK(after.rowsExamined < 100);

    QueryResult plan = q(db, "EXPLAIN SELECT * FROM t WHERE grp = 3 AND 5 = id ORDER BY val DESC LIMIT 4");
    CHECK_EQ(plan.rows[0][1], Value::Text("INDEX LOOKUP on t using pk_t (id = 5)"));
    CHECK_EQ(plan.rows.size(), 4u);  // access, filter, sort, limit

    // Index stays correct through updates and deletes.
    q(db, "UPDATE t SET val = 5000 WHERE id < 10");
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM t WHERE val = 5000"), Value::Int(10));
    q(db, "DELETE FROM t WHERE val = 5000");
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM t WHERE val = 5000"), Value::Int(0));
    CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM t WHERE val >= 0"), Value::Int(1990));

    CHECK_THROWS_MSG(q(db, "CREATE UNIQUE INDEX uq_grp ON t (grp)"), "Duplicate value");
    CHECK(!std::filesystem::exists(db.dataDir() + "/uq_grp.idx"));
    CHECK_THROWS_MSG(q(db, "CREATE INDEX idx_val ON t (grp)"), "already exists");
    CHECK_THROWS_MSG(q(db, "DROP INDEX pk_t"), "cannot be dropped");
    q(db, "DROP INDEX idx_val");
    CHECK(q(db, "SELECT id FROM t WHERE val = 7").accessPath.find("FULL TABLE SCAN") != std::string::npos);
}

TEST(index_and_full_scan_agree_randomized) {
    Database db(mtest::freshDir("eng_random"));
    q(db, "CREATE TABLE r (id INT PRIMARY KEY, k INT, copy INT)");
    q(db, "CREATE INDEX idx_k ON r (k)");
    std::mt19937 rng(7);
    for (int batch = 0; batch < 20; ++batch) {
        std::string sql = "INSERT INTO r VALUES ";
        for (int i = 0; i < 100; ++i) {
            int id = batch * 100 + i;
            int k = static_cast<int>(rng() % 200) - 100;
            sql += (i ? "," : "") + std::string("(") + std::to_string(id) + "," + std::to_string(k) + "," +
                   std::to_string(k) + ")";
        }
        q(db, sql);
    }
    for (int round = 0; round < 60; ++round) {
        int a = static_cast<int>(rng() % 220) - 110;
        int b = a + static_cast<int>(rng() % 40);
        const char* ops[] = {"=", "<", "<=", ">", ">="};
        std::string op = ops[rng() % 5];
        std::string viaIndex = "SELECT id FROM r WHERE k " + op + " " + std::to_string(a) + " ORDER BY id";
        std::string viaScan = "SELECT id FROM r WHERE copy " + op + " " + std::to_string(a) + " ORDER BY id";
        QueryResult x = q(db, viaIndex), y = q(db, viaScan);
        CHECK(x.accessPath.find("idx_k") != std::string::npos);
        CHECK(ints(x) == ints(y));
        QueryResult rx = q(db, "SELECT id FROM r WHERE k BETWEEN " + std::to_string(a) + " AND " + std::to_string(b) +
                                   " ORDER BY id");
        QueryResult ry = q(db, "SELECT id FROM r WHERE copy BETWEEN " + std::to_string(a) + " AND " +
                                   std::to_string(b) + " ORDER BY id");
        CHECK(ints(rx) == ints(ry));
        // Mutate some rows so the index is exercised under change.
        q(db, "UPDATE r SET k = k + 1, copy = copy + 1 WHERE id BETWEEN " + std::to_string(round * 30) + " AND " +
                  std::to_string(round * 30 + 9));
        q(db, "DELETE FROM r WHERE id = " + std::to_string(round * 31));
    }
}

TEST(data_persists_across_reopen) {
    std::string dir = mtest::freshDir("eng_persist");
    {
        Database db(dir);
        createUsers(db);
        q(db, "CREATE INDEX idx_age ON users (age)");
        q(db, "CREATE TABLE notes (id INT PRIMARY KEY, body TEXT)");
        q(db, "INSERT INTO notes VALUES (1, 'it''s persistent')");
        q(db, "DELETE FROM users WHERE id = 2");
        q(db, "UPDATE users SET score = 99.5 WHERE id = 1");
    }
    {
        Database db(dir);
        CHECK(db.tableNames() == std::vector<std::string>({"notes", "users"}));
        CHECK_EQ(scalar(db, "SELECT COUNT(*) FROM users"), Value::Int(4));
        CHECK_EQ(scalar(db, "SELECT score FROM users WHERE id = 1"), Value::Double(99.5));
        CHECK_EQ(scalar(db, "SELECT body FROM notes WHERE id = 1"), Value::Text("it's persistent"));
        QueryResult r = q(db, "SELECT id FROM users WHERE age = 21 ORDER BY id");
        CHECK(r.accessPath.find("idx_age") != std::string::npos);
        CHECK(ints(r) == std::vector<int64_t>({1, 5}));
        CHECK_THROWS_MSG(q(db, "INSERT INTO users VALUES (3, 'dup', 1, 1)"), "Duplicate");
        q(db, "DROP TABLE notes");
    }
    Database db(dir);
    CHECK(db.tableNames() == std::vector<std::string>({"users"}));
    CHECK(!std::filesystem::exists(dir + "/notes.tbl"));
    CHECK(!std::filesystem::exists(dir + "/pk_notes.idx"));
}

TEST(data_directory_is_locked_while_open) {
    std::string dir = mtest::freshDir("eng_lock");
    {
        Database first(dir);
        q(first, "CREATE TABLE t (a INT)");
        CHECK_THROWS_MSG(Database second(dir), "already open in another MiniDB program");
        q(first, "INSERT INTO t VALUES (1)");  // the first instance is unaffected
    }
    Database reopened(dir);  // lock released when `first` closed
    CHECK_EQ(scalar(reopened, "SELECT COUNT(*) FROM t"), Value::Int(1));
}

TEST(metadata_statements_and_formatting) {
    Database db(mtest::freshDir("eng_meta"));
    createUsers(db);
    QueryResult t = q(db, "SHOW TABLES");
    CHECK_EQ(t.rows.size(), 1u);
    CHECK_EQ(t.rows[0][2], Value::Int(5));
    QueryResult d = q(db, "DESCRIBE users");
    CHECK_EQ(d.rows.size(), 4u);
    CHECK_EQ(d.rows[0][3], Value::Text("PRI"));
    CHECK_EQ(d.rows[1][2], Value::Text("NO"));
    QueryResult ix = q(db, "SHOW INDEXES");
    CHECK_EQ(ix.rows[0][0], Value::Text("pk_users"));
    CHECK_EQ(ix.rows[0][4], Value::Int(5));

    std::string table = formatTable(q(db, "SELECT id, name FROM users WHERE id = 1"));
    CHECK_EQ(table, std::string("+----+------+\n"
                                "| id | name |\n"
                                "+----+------+\n"
                                "|  1 | Asha |\n"
                                "+----+------+\n"));
    CHECK_THROWS_MSG(db.execute("SELECT 1 FROM users; SELECT 2 FROM users"), "one statement");
    CHECK_THROWS_MSG(db.execute("SHOW TABLES; SHOW TABLES"), "one statement");
    CHECK_THROWS_MSG(db.execute("  "), "Empty query");
    CHECK_EQ(db.executeScript("SHOW TABLES; SHOW INDEXES;").size(), 2u);
}

int main() { return mtest::runAll(); }
