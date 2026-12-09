// Tests for schema features: TEXT and composite (hashed) indexes, foreign
// keys with ON DELETE RESTRICT / CASCADE / SET NULL, ALTER TABLE, ANALYZE and
// SHOW STATS, and that all of it survives a restart.

#include <map>
#include <random>
#include <set>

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

std::string show(const Table& t) {
    std::string s;
    for (const auto& row : t) {
        s += "[";
        for (size_t i = 0; i < row.size(); ++i) s += (i ? ", " : "") + row[i];
        s += "] ";
    }
    return s;
}

#define CHECK_ROWS(result, ...)                                                                \
    do {                                                                                       \
        ++mtest::checkCount();                                                                 \
        const Table mt_actual = text(result);                                                  \
        const Table mt_expected = __VA_ARGS__;                                                 \
        if (mt_actual != mt_expected)                                                          \
            MT_FAIL("rows differ\n         got:      " << show(mt_actual) << "\n         expected: " \
                                                       << show(mt_expected));                  \
    } while (0)

QueryResult q(Database& db, const std::string& sql) { return db.execute(sql); }
int64_t count(Database& db, const std::string& table) {
    return q(db, "SELECT COUNT(*) FROM " + table).rows[0][0].asInt();
}

}  // namespace

// ------------------------------------------------------------------ indexes

TEST(text_and_composite_indexes) {
    const std::string dir = mtest::freshDir("schema_index");
    {
        Database db(dir);
        q(db, "CREATE TABLE people (id INT PRIMARY KEY, email TEXT UNIQUE, city TEXT, age INT)");
        q(db, "INSERT INTO people VALUES (1, 'a@x.in', 'Pune', 20), (2, 'b@x.in', 'Nanded', 21), (3, 'c@x.in', 'Pune', 21)");
        CHECK_THROWS_MSG(q(db, "INSERT INTO people VALUES (4, 'a@x.in', 'Mumbai', 30)"), "Duplicate value 'a@x.in'");
        QueryResult r = q(db, "SELECT id FROM people WHERE email = 'b@x.in'");
        CHECK_ROWS(r, {{"2"}});
        CHECK(r.accessPath.find("INDEX LOOKUP") != std::string::npos);
        CHECK(r.accessPath.find("email = 'b@x.in'") != std::string::npos);
        CHECK_EQ(r.rowsExamined, 1u);

        q(db, "CREATE INDEX idx_city_age ON people (city, age)");
        QueryResult c = q(db, "SELECT id FROM people WHERE age = 21 AND city = 'Pune'");
        CHECK_ROWS(c, {{"3"}});
        CHECK(c.accessPath.find("idx_city_age") != std::string::npos);
        CHECK_EQ(c.rowsExamined, 1u);
        // Only part of the key: no index.
        CHECK(q(db, "SELECT id FROM people WHERE city = 'Pune'").accessPath.find("FULL TABLE SCAN") != std::string::npos);
        q(db, "INSERT INTO people VALUES (4, 'd@x.in', 'Pune', 21)");
        CHECK_THROWS_MSG(q(db, "CREATE UNIQUE INDEX uq_ca ON people (city, age)"), "Duplicate value ('Pune', 21)");
        q(db, "DELETE FROM people WHERE id = 4");
        q(db, "UPDATE people SET age = 22 WHERE id = 3");
        CHECK_ROWS(q(db, "SELECT id FROM people WHERE city = 'Pune' AND age = 22"), {{"3"}});
        CHECK_ROWS(q(db, "SELECT id FROM people WHERE city = 'Pune' AND age = 21"), {});
        q(db, "CREATE UNIQUE INDEX uq_ca ON people (city, age)");
        CHECK_THROWS_MSG(q(db, "INSERT INTO people VALUES (5, 'e@x.in', 'Pune', 22)"), "Duplicate value ('Pune', 22)");
        q(db, "INSERT INTO people VALUES (5, 'e@x.in', 'Pune', NULL)");  // NULL keys never collide
        q(db, "INSERT INTO people VALUES (6, 'f@x.in', 'Pune', NULL)");
        q(db, "DELETE FROM people WHERE email = 'f@x.in'");
        CHECK_THROWS_MSG(q(db, "CREATE INDEX bad ON people (city, city)"), "twice");
        CHECK_THROWS_MSG(q(db, "CREATE INDEX bad ON people (nope)"), "Unknown column");
    }
    Database db(dir);  // composite definitions are reloaded from the catalog
    CHECK_ROWS(q(db, "SELECT id FROM people WHERE city = 'Pune' AND age = 22"), {{"3"}});
    CHECK_THROWS_MSG(q(db, "INSERT INTO people VALUES (7, 'g@x.in', 'Pune', 22)"), "Duplicate value");
    bool found = false;
    for (const Row& row : q(db, "SHOW INDEXES").rows)
        if (row[0].toString() == "idx_city_age") found = row[2].toString() == "city, age";
    CHECK(found);
    // The primary key on a TEXT column.
    q(db, "CREATE TABLE codes (code TEXT PRIMARY KEY, label TEXT)");
    q(db, "INSERT INTO codes VALUES ('IT', 'Information Technology'), ('CS', 'Computer Science')");
    CHECK_ROWS(q(db, "SELECT label FROM codes WHERE code = 'IT'"), {{"Information Technology"}});
    CHECK_THROWS_MSG(q(db, "UPDATE codes SET code = 'IT' WHERE code = 'CS'"), "Duplicate value 'IT'");
    CHECK_THROWS_MSG(q(db, "INSERT INTO codes VALUES (NULL, 'x')"), "cannot be NULL");
}

TEST(table_level_unique_constraint) {
    Database db(mtest::freshDir("schema_unique"));
    q(db, "CREATE TABLE enrol (student INT, course INT, grade TEXT, UNIQUE (student, course))");
    q(db, "INSERT INTO enrol VALUES (1, 100, 'A'), (1, 101, 'B'), (2, 100, 'C')");
    CHECK_THROWS_MSG(q(db, "INSERT INTO enrol VALUES (1, 100, 'D')"), "Duplicate value (1, 100)");
    CHECK_THROWS_MSG(q(db, "DROP INDEX uq_enrol_student_course"), "cannot be dropped");
}

// ------------------------------------------------------------ foreign keys

TEST(foreign_keys_check_inserts_and_updates) {
    Database db(mtest::freshDir("schema_fk"));
    db.executeScript(
        "CREATE TABLE departments (dept_id INT PRIMARY KEY, name TEXT);"
        "INSERT INTO departments VALUES (10, 'Computer'), (20, 'Mechanical');"
        "CREATE TABLE students (id INT PRIMARY KEY, name TEXT, dept_id INT REFERENCES departments(dept_id));");
    q(db, "INSERT INTO students VALUES (1, 'Asha', 10), (2, 'Ravi', NULL)");  // NULL is allowed
    CHECK_THROWS_MSG(q(db, "INSERT INTO students VALUES (3, 'Zoya', 99)"), "Foreign key violation");
    CHECK_THROWS_MSG(q(db, "UPDATE students SET dept_id = 30 WHERE id = 1"), "no matching row in departments(dept_id)");
    q(db, "UPDATE students SET dept_id = 20 WHERE id = 2");
    // The parent side: a referenced key may not change or disappear.
    CHECK_THROWS_MSG(q(db, "UPDATE departments SET dept_id = 11 WHERE dept_id = 10"), "still referenced");
    CHECK_THROWS_MSG(q(db, "DELETE FROM departments WHERE dept_id = 10"), "still referenced by students.dept_id");
    CHECK_EQ(count(db, "departments"), 2);
    CHECK_THROWS_MSG(q(db, "DROP TABLE departments"), "references it");
    // Errors when defining a key.
    CHECK_THROWS_MSG(q(db, "CREATE TABLE x (a INT REFERENCES nope(id))"), "does not exist");
    CHECK_THROWS_MSG(q(db, "CREATE TABLE x (a INT REFERENCES departments(name))"), "PRIMARY KEY or UNIQUE");
    CHECK_THROWS_MSG(q(db, "CREATE TABLE x (a TEXT REFERENCES departments(dept_id))"), "type");
    CHECK_THROWS_MSG(q(db, "CREATE TABLE x (a INT NOT NULL REFERENCES departments ON DELETE SET NULL)"), "nullable");
    // REFERENCES without a column means the primary key.
    q(db, "CREATE TABLE staff (id INT PRIMARY KEY, dept INT REFERENCES departments)");
    CHECK_THROWS_MSG(q(db, "INSERT INTO staff VALUES (1, 30)"), "departments(dept_id)");
    // A failed statement inside a transaction does not leave half its rows.
    q(db, "BEGIN");
    CHECK_THROWS(q(db, "INSERT INTO students VALUES (5, 'P', 10), (6, 'Q', 77)"));
    q(db, "COMMIT");
    CHECK_EQ(count(db, "students"), 2);
}

TEST(on_delete_cascade_and_set_null) {
    const std::string dir = mtest::freshDir("schema_cascade");
    {
        Database db(dir);
        db.executeScript(
            "CREATE TABLE customers (id INT PRIMARY KEY, name TEXT);"
            "CREATE TABLE orders (id INT PRIMARY KEY, customer INT REFERENCES customers ON DELETE CASCADE);"
            "CREATE TABLE items (id INT PRIMARY KEY, order_id INT REFERENCES orders(id) ON DELETE CASCADE, qty INT);"
            "CREATE TABLE notes (id INT PRIMARY KEY, customer INT, FOREIGN KEY (customer) REFERENCES customers(id) "
            "  ON DELETE SET NULL);"
            "INSERT INTO customers VALUES (1, 'A'), (2, 'B');"
            "INSERT INTO orders VALUES (10, 1), (11, 1), (12, 2);"
            "INSERT INTO items VALUES (100, 10, 1), (101, 10, 2), (102, 11, 1), (103, 12, 5);"
            "INSERT INTO notes VALUES (1000, 1), (1001, 2);");
    }
    Database db(dir);  // foreign keys are kept in the catalog
    QueryResult d = q(db, "DELETE FROM customers WHERE id = 1");
    CHECK_EQ(d.rowsAffected, 1u);
    CHECK(d.message.find("5 related rows deleted by ON DELETE CASCADE") != std::string::npos);
    CHECK(d.message.find("1 related row set to NULL") != std::string::npos);
    CHECK_ROWS(q(db, "SELECT id FROM orders"), {{"12"}});
    CHECK_ROWS(q(db, "SELECT id FROM items"), {{"103"}});
    CHECK_ROWS(q(db, "SELECT id, customer FROM notes ORDER BY id"), {{"1000", "NULL"}, {"1001", "2"}});
    // The indexes followed the cascade.
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM items WHERE id = 100"), {{"0"}});
    // Undo with ROLLBACK, like any other change.
    q(db, "BEGIN");
    q(db, "DELETE FROM customers");
    CHECK_EQ(count(db, "items"), 0);
    q(db, "ROLLBACK");
    CHECK_EQ(count(db, "items"), 1);
    CHECK_EQ(count(db, "customers"), 1);
}

TEST(self_referencing_foreign_key) {
    Database db(mtest::freshDir("schema_selfref"));
    q(db, "CREATE TABLE emp (id INT PRIMARY KEY, name TEXT, boss INT REFERENCES emp(id) ON DELETE CASCADE)");
    q(db, "INSERT INTO emp VALUES (1, 'CEO', NULL), (2, 'VP', 1), (3, 'Lead', 2)");  // parent in the same statement
    q(db, "INSERT INTO emp VALUES (4, 'Dev', 3), (5, 'Other', 1)");
    CHECK_THROWS_MSG(q(db, "INSERT INTO emp VALUES (6, 'X', 42)"), "Foreign key violation");
    q(db, "DELETE FROM emp WHERE id = 2");  // VP, Lead and Dev go
    CHECK_ROWS(q(db, "SELECT name FROM emp ORDER BY id"), {{"CEO"}, {"Other"}});
    q(db, "CREATE TABLE cat (id INT PRIMARY KEY, parent INT REFERENCES cat(id))");
    q(db, "INSERT INTO cat VALUES (1, NULL), (2, 1)");
    CHECK_THROWS_MSG(q(db, "DELETE FROM cat WHERE id = 1"), "still referenced");
    q(db, "DELETE FROM cat");  // parent and child together: allowed
    CHECK_EQ(count(db, "cat"), 0);
}

// ------------------------------------------------------------- ALTER TABLE

TEST(alter_table_add_drop_rename) {
    const std::string dir = mtest::freshDir("schema_alter");
    {
        Database db(dir);
        db.executeScript(
            "CREATE TABLE s (id INT PRIMARY KEY, name TEXT, marks INT);"
            "INSERT INTO s VALUES (1, 'Asha', 90), (2, 'Ravi', 70);"
            "CREATE INDEX idx_marks ON s (marks);");
        q(db, "ALTER TABLE s ADD COLUMN city TEXT DEFAULT 'Nanded'");
        q(db, "ALTER TABLE s ADD year INT");
        CHECK_ROWS(q(db, "SELECT * FROM s ORDER BY id"), {{"1", "Asha", "90", "Nanded", "NULL"},
                                                         {"2", "Ravi", "70", "Nanded", "NULL"}});
        q(db, "INSERT INTO s (id, name) VALUES (3, 'Meera')");
        CHECK_ROWS(q(db, "SELECT city FROM s WHERE id = 3"), {{"Nanded"}});
        CHECK_THROWS_MSG(q(db, "ALTER TABLE s ADD COLUMN must INT NOT NULL"), "needs a DEFAULT");
        CHECK_THROWS_MSG(q(db, "ALTER TABLE s ADD COLUMN name TEXT"), "already exists");
        CHECK_THROWS_MSG(q(db, "ALTER TABLE s ADD COLUMN k INT DEFAULT 'x'"), "does not match");
        // Indexes still work after the rewrite (row ids changed).
        QueryResult byMarks = q(db, "SELECT name FROM s WHERE marks = 70");
        CHECK_ROWS(byMarks, {{"Ravi"}});
        CHECK(byMarks.accessPath.find("idx_marks") != std::string::npos);
        CHECK_ROWS(q(db, "SELECT name FROM s WHERE id = 1"), {{"Asha"}});

        CHECK_THROWS_MSG(q(db, "ALTER TABLE s DROP COLUMN marks"), "idx_marks");
        CHECK_THROWS_MSG(q(db, "ALTER TABLE s DROP COLUMN id"), "PRIMARY KEY");
        q(db, "ALTER TABLE s DROP COLUMN year");
        q(db, "ALTER TABLE s RENAME COLUMN marks TO score");
        CHECK_ROWS(q(db, "SELECT name FROM s WHERE score > 80"), {{"Asha"}});
        CHECK_THROWS_MSG(q(db, "SELECT marks FROM s"), "marks");
        q(db, "ALTER TABLE s RENAME TO students");
        CHECK_THROWS(q(db, "SELECT * FROM s"));
        q(db, "BEGIN");
        CHECK_THROWS_MSG(q(db, "ALTER TABLE students ADD x INT"), "not allowed inside a transaction");
        q(db, "ROLLBACK");
    }
    Database db(dir);
    CHECK_ROWS(q(db, "SELECT id, name, score, city FROM students ORDER BY id"),
               {{"1", "Asha", "90", "Nanded"}, {"2", "Ravi", "70", "Nanded"}, {"3", "Meera", "NULL", "Nanded"}});
    CHECK_THROWS_MSG(q(db, "INSERT INTO students (id, name) VALUES (1, 'dup')"), "Duplicate value 1");
    QueryResult ix = q(db, "SHOW INDEXES");
    std::set<std::string> names;
    for (const Row& r : ix.rows) names.insert(r[0].toString() + "/" + r[1].toString() + "/" + r[2].toString());
    CHECK(names.count("pk_students/students/id"));
    CHECK(names.count("idx_marks/students/score"));
}

TEST(alter_table_foreign_keys) {
    Database db(mtest::freshDir("schema_alter_fk"));
    db.executeScript(
        "CREATE TABLE d (id INT PRIMARY KEY);"
        "CREATE TABLE e (id INT PRIMARY KEY, d INT);"
        "INSERT INTO d VALUES (1), (2);"
        "INSERT INTO e VALUES (1, 1), (2, 9);");
    CHECK_THROWS_MSG(q(db, "ALTER TABLE e ADD FOREIGN KEY (d) REFERENCES d(id)"), "Cannot add foreign key");
    q(db, "UPDATE e SET d = 2 WHERE id = 2");
    q(db, "ALTER TABLE e ADD CONSTRAINT fk_ed FOREIGN KEY (d) REFERENCES d(id) ON DELETE CASCADE");
    CHECK_THROWS_MSG(q(db, "INSERT INTO e VALUES (3, 7)"), "Foreign key violation");
    q(db, "DELETE FROM d WHERE id = 2");
    CHECK_ROWS(q(db, "SELECT id FROM e"), {{"1"}});
    CHECK_THROWS_MSG(q(db, "ALTER TABLE d DROP COLUMN id"), "PRIMARY KEY");
    // Renaming the parent keeps the reference.
    q(db, "ALTER TABLE d RENAME TO dept");
    CHECK_THROWS_MSG(q(db, "INSERT INTO e VALUES (3, 7)"), "dept(id)");
    q(db, "ALTER TABLE dept RENAME COLUMN id TO dept_id");
    CHECK_THROWS_MSG(q(db, "INSERT INTO e VALUES (3, 7)"), "dept(dept_id)");
    q(db, "INSERT INTO dept VALUES (7)");
    q(db, "INSERT INTO e VALUES (3, 7)");
    // Dropping the child column drops its foreign key.
    q(db, "ALTER TABLE e DROP COLUMN d");
    q(db, "DROP TABLE dept");
}

// ---------------------------------------------------------------- ANALYZE

TEST(analyze_collects_statistics) {
    const std::string dir = mtest::freshDir("schema_analyze");
    {
        Database db(dir);
        q(db, "CREATE TABLE t (id INT PRIMARY KEY, g TEXT, v DOUBLE)");
        for (int i = 1; i <= 50; ++i)
            q(db, "INSERT INTO t VALUES (" + std::to_string(i) + ", '" + std::string(1, static_cast<char>('a' + i % 5)) +
                      "', " + (i % 10 == 0 ? std::string("NULL") : std::to_string(i) + ".5") + ")");
        CHECK(q(db, "SHOW STATS").message.find("ANALYZE") != std::string::npos);
        QueryResult a = q(db, "ANALYZE");
        CHECK_ROWS(a, {{"t", "50", "3"}});
    }
    Database db(dir);  // statistics are saved in the catalog
    CHECK_ROWS(q(db, "SHOW STATS t"), {{"t", "id", "50", "50", "0", "1", "50"},
                                       {"t", "g", "50", "5", "0", "a", "e"},
                                       {"t", "v", "50", "45", "5", "1.5", "49.5"}});
    CHECK_THROWS_MSG(q(db, "ANALYZE nope"), "does not exist");
}

// ------------------------------------------- randomized: cascades vs model

TEST(randomized_cascades_match_model) {
    Database db(mtest::freshDir("schema_random"), DatabaseOptions{false, 32});
    db.executeScript(
        "CREATE TABLE p (id INT PRIMARY KEY, tag TEXT UNIQUE);"
        "CREATE TABLE c (id INT PRIMARY KEY, p INT REFERENCES p ON DELETE CASCADE, note TEXT);"
        "CREATE TABLE n (id INT PRIMARY KEY, p INT REFERENCES p ON DELETE SET NULL);");
    std::mt19937 rng(2024);
    std::set<int64_t> parents;
    std::map<int64_t, int64_t> children, nullable;  // id -> parent (-1 = NULL)
    int64_t nextId = 1;
    for (int round = 0; round < 200; ++round) {
        const int op = static_cast<int>(rng() % 10);
        if (op < 3) {
            const int64_t id = static_cast<int64_t>(rng() % 40);
            const bool dup = parents.count(id) > 0;
            try {
                q(db, "INSERT INTO p VALUES (" + std::to_string(id) + ", 'tag" + std::to_string(id) + "')");
                CHECK(!dup);
                parents.insert(id);
            } catch (const DbError&) {
                CHECK(dup);
            }
        } else if (op < 7) {
            const int64_t pid = static_cast<int64_t>(rng() % 40);
            const bool ok = parents.count(pid) > 0;
            const bool toNullable = op == 6;
            const int64_t id = nextId++;
            try {
                q(db, std::string("INSERT INTO ") + (toNullable ? "n" : "c") + " VALUES (" + std::to_string(id) + ", " +
                          std::to_string(pid) + (toNullable ? ")" : ", 'x')"));
                CHECK(ok);
                (toNullable ? nullable : children)[id] = pid;
            } catch (const DbError&) {
                CHECK(!ok);
            }
        } else {
            const int64_t pid = static_cast<int64_t>(rng() % 40);
            q(db, "DELETE FROM p WHERE tag = 'tag" + std::to_string(pid) + "'");
            parents.erase(pid);
            for (auto it = children.begin(); it != children.end();)
                it = it->second == pid ? children.erase(it) : std::next(it);
            for (auto& [id, p] : nullable)
                if (p == pid) p = -1;
        }
        if (round % 20 == 19) {
            CHECK_EQ(count(db, "p"), static_cast<int64_t>(parents.size()));
            CHECK_EQ(count(db, "c"), static_cast<int64_t>(children.size()));
            Table expected;
            for (const auto& [id, p] : nullable) expected.push_back({std::to_string(id), p < 0 ? "NULL" : std::to_string(p)});
            CHECK_ROWS(q(db, "SELECT id, p FROM n ORDER BY id"), expected);
            // Every child still has its parent (no orphans).
            CHECK_ROWS(q(db, "SELECT COUNT(*) FROM c WHERE p NOT IN (SELECT id FROM p)"), {{"0"}});
        }
    }
}

int main() { return mtest::runAll(); }
