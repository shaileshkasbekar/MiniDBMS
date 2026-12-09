// Tests for the extended SQL of the query executor: expressions in the select
// list, GROUP BY / HAVING, DISTINCT, subqueries (scalar, IN, EXISTS,
// correlated, derived tables), WITH / WITH RECURSIVE, window functions,
// UNION / INTERSECT / EXCEPT, views, prepared statements, INSERT ... SELECT,
// column defaults, CASE / LIKE / functions and EXPLAIN ANALYZE.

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

void createSampleData(Database& db) {
    db.executeScript(
        "CREATE TABLE departments (dept_id INT PRIMARY KEY, dept_name TEXT);"
        "INSERT INTO departments VALUES (10, 'Computer'), (20, 'Mechanical'), (30, 'Civil');"
        "CREATE TABLE students (id INT PRIMARY KEY, name TEXT, dept_id INT, marks INT);"
        "INSERT INTO students VALUES (1, 'Asha', 10, 91), (2, 'Ravi', 20, 72), (3, 'Meera', 10, 85),"
        "                            (4, 'Kabir', NULL, 60), (5, 'Zoya', 20, 72), (6, 'Dev', 10, 85);");
}

}  // namespace

// ------------------------------------------------------- select expressions

TEST(select_list_expressions_and_functions) {
    Database db(mtest::freshDir("sql_expr"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT name, marks + 5 AS bonus FROM students WHERE id <= 2 ORDER BY id"),
               {{"Asha", "96"}, {"Ravi", "77"}});
    CHECK_ROWS(q(db, "SELECT UPPER(name), LENGTH(name), name || '!' FROM students WHERE id = 1"),
               {{"ASHA", "4", "Asha!"}});
    CHECK_ROWS(q(db, "SELECT 1 + 2, 7 % 3, COALESCE(NULL, 'x')"), {{"3", "1", "x"}});
    QueryResult r = q(db, "SELECT marks * 2 AS twice, name FROM students WHERE id = 3");
    CHECK_EQ(r.columns.size(), 2u);
    CHECK_EQ(r.columns[0], std::string("twice"));
    CHECK_ROWS(q(db, "SELECT name, CASE WHEN marks >= 85 THEN 'A' WHEN marks >= 70 THEN 'B' ELSE 'C' END "
                     "FROM students ORDER BY id"),
               {{"Asha", "A"}, {"Ravi", "B"}, {"Meera", "A"}, {"Kabir", "C"}, {"Zoya", "B"}, {"Dev", "A"}});
    CHECK_ROWS(q(db, "SELECT name FROM students WHERE name LIKE '%a' ORDER BY name"),
               {{"Asha"}, {"Meera"}, {"Zoya"}});
    CHECK_ROWS(q(db, "SELECT name FROM students WHERE dept_id IN (20, 30) ORDER BY name"), {{"Ravi"}, {"Zoya"}});
    CHECK_ROWS(q(db, "SELECT name FROM students WHERE marks BETWEEN 70 AND 85 ORDER BY id"),
               {{"Ravi"}, {"Meera"}, {"Zoya"}, {"Dev"}});
    CHECK_ROWS(q(db, "SELECT name FROM students ORDER BY marks DESC, name LIMIT 2 OFFSET 1"), {{"Dev"}, {"Meera"}});
    CHECK_ROWS(q(db, "SELECT name, marks FROM students ORDER BY 2, 1 LIMIT 2"), {{"Kabir", "60"}, {"Ravi", "72"}});
}

TEST(distinct_and_null_handling) {
    Database db(mtest::freshDir("sql_distinct"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT DISTINCT dept_id FROM students ORDER BY dept_id"), {{"NULL"}, {"10"}, {"20"}});
    CHECK_ROWS(q(db, "SELECT COUNT(DISTINCT marks), COUNT(dept_id), COUNT(*) FROM students"), {{"4", "5", "6"}});
}

// ---------------------------------------------------------- GROUP BY / HAVING

TEST(group_by_with_aggregates_and_having) {
    Database db(mtest::freshDir("sql_group"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT dept_id, COUNT(*), MAX(marks), MIN(name) FROM students GROUP BY dept_id ORDER BY dept_id"),
               {{"NULL", "1", "60", "Kabir"}, {"10", "3", "91", "Asha"}, {"20", "2", "72", "Ravi"}});
    CHECK_ROWS(q(db, "SELECT dept_id, SUM(marks) AS total FROM students GROUP BY dept_id HAVING COUNT(*) > 1 "
                     "ORDER BY total DESC"),
               {{"10", "261"}, {"20", "144"}});
    CHECK_ROWS(q(db, "SELECT dept_id, AVG(marks) FROM students WHERE dept_id = 20 GROUP BY dept_id"), {{"20", "72.0"}});
    // An expression of the group key, and grouping by an expression.
    CHECK_ROWS(q(db, "SELECT marks / 10 AS band, COUNT(*) FROM students GROUP BY marks / 10 ORDER BY band"),
               {{"6", "1"}, {"7", "2"}, {"8", "2"}, {"9", "1"}});
    // GROUP BY on a join.
    CHECK_ROWS(q(db, "SELECT d.dept_name, COUNT(s.id) FROM departments d LEFT JOIN students s ON s.dept_id = d.dept_id "
                     "GROUP BY d.dept_name ORDER BY d.dept_name"),
               {{"Civil", "0"}, {"Computer", "3"}, {"Mechanical", "2"}});
    // Aggregate over an empty table still gives one row; with GROUP BY, none.
    q(db, "CREATE TABLE empty (a INT)");
    CHECK_ROWS(q(db, "SELECT COUNT(*), SUM(a) FROM empty"), {{"0", "NULL"}});
    CHECK_ROWS(q(db, "SELECT a, COUNT(*) FROM empty GROUP BY a"), {});
}

TEST(group_by_errors) {
    Database db(mtest::freshDir("sql_group_err"));
    createSampleData(db);
    CHECK_THROWS_MSG(q(db, "SELECT name, COUNT(*) FROM students GROUP BY dept_id"), "GROUP BY");
    CHECK_THROWS_MSG(q(db, "SELECT name, COUNT(*) FROM students"), "GROUP BY");
    CHECK_THROWS_MSG(q(db, "SELECT name FROM students WHERE COUNT(*) > 1"), "not allowed in WHERE");
    CHECK_THROWS_MSG(q(db, "SELECT SUM(name) FROM students"), "numeric");
}

// --------------------------------------------------------------- subqueries

TEST(uncorrelated_subqueries) {
    Database db(mtest::freshDir("sql_subq"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT name FROM students WHERE marks = (SELECT MAX(marks) FROM students)"), {{"Asha"}});
    CHECK_ROWS(q(db, "SELECT name FROM students WHERE dept_id IN (SELECT dept_id FROM departments WHERE dept_name "
                     "LIKE 'M%') ORDER BY name"),
               {{"Ravi"}, {"Zoya"}});
    CHECK_ROWS(q(db, "SELECT dept_name FROM departments WHERE dept_id NOT IN (SELECT dept_id FROM students WHERE "
                     "dept_id IS NOT NULL)"),
               {{"Civil"}});
    // NOT IN with a NULL in the list is never true (SQL three-valued logic).
    CHECK_ROWS(q(db, "SELECT dept_name FROM departments WHERE dept_id NOT IN (SELECT dept_id FROM students)"), {});
    CHECK_ROWS(q(db, "SELECT (SELECT COUNT(*) FROM departments), (SELECT name FROM students WHERE id = 2)"),
               {{"3", "Ravi"}});
    CHECK_THROWS_MSG(q(db, "SELECT name FROM students WHERE marks = (SELECT marks FROM students)"), "at most one");
    // Derived table.
    CHECK_ROWS(q(db, "SELECT t.dept_id, t.n FROM (SELECT dept_id, COUNT(*) AS n FROM students GROUP BY dept_id) t "
                     "WHERE t.n > 1 ORDER BY t.dept_id"),
               {{"10", "3"}, {"20", "2"}});
}

TEST(correlated_subqueries_and_exists) {
    Database db(mtest::freshDir("sql_corr"));
    createSampleData(db);
    // Students above their department's average.
    CHECK_ROWS(q(db, "SELECT s.name FROM students s WHERE s.marks > (SELECT AVG(x.marks) FROM students x WHERE "
                     "x.dept_id = s.dept_id) ORDER BY s.name"),
               {{"Asha"}});
    CHECK_ROWS(q(db, "SELECT d.dept_name FROM departments d WHERE EXISTS (SELECT 1 FROM students s WHERE s.dept_id = "
                     "d.dept_id) ORDER BY d.dept_name"),
               {{"Computer"}, {"Mechanical"}});
    CHECK_ROWS(q(db, "SELECT d.dept_name FROM departments d WHERE NOT EXISTS (SELECT 1 FROM students s WHERE "
                     "s.dept_id = d.dept_id)"),
               {{"Civil"}});
    CHECK_ROWS(q(db, "SELECT d.dept_name, (SELECT COUNT(*) FROM students s WHERE s.dept_id = d.dept_id) FROM "
                     "departments d ORDER BY d.dept_id"),
               {{"Computer", "3"}, {"Mechanical", "2"}, {"Civil", "0"}});
}

TEST(subqueries_in_update_delete_insert) {
    Database db(mtest::freshDir("sql_subq_dml"));
    createSampleData(db);
    q(db, "UPDATE students SET marks = marks + 1 WHERE dept_id IN (SELECT dept_id FROM departments WHERE dept_name = "
          "'Computer')");
    CHECK_ROWS(q(db, "SELECT marks FROM students WHERE dept_id = 10 ORDER BY id"), {{"92"}, {"86"}, {"86"}});
    QueryResult d = q(db, "DELETE FROM students WHERE marks < (SELECT AVG(marks) FROM students)");
    CHECK_EQ(d.rowsAffected, 3u);  // Ravi, Kabir, Zoya
    q(db, "CREATE TABLE toppers (id INT PRIMARY KEY, name TEXT)");
    QueryResult ins = q(db, "INSERT INTO toppers SELECT id, name FROM students WHERE marks > 85");
    CHECK_EQ(ins.rowsAffected, 3u);
    CHECK_ROWS(q(db, "SELECT name FROM toppers ORDER BY id"), {{"Asha"}, {"Meera"}, {"Dev"}});
    CHECK_THROWS_MSG(q(db, "INSERT INTO toppers SELECT id FROM students"), "columns");
    CHECK_THROWS_MSG(q(db, "INSERT INTO toppers SELECT id, name FROM students"), "Duplicate");
    CHECK_EQ(q(db, "SELECT COUNT(*) FROM toppers").rows[0][0].asInt(), 3);  // nothing half-inserted
}

// --------------------------------------------------------------------- WITH

TEST(common_table_expressions) {
    Database db(mtest::freshDir("sql_cte"));
    createSampleData(db);
    CHECK_ROWS(q(db, "WITH good AS (SELECT * FROM students WHERE marks >= 85) SELECT name FROM good ORDER BY id"),
               {{"Asha"}, {"Meera"}, {"Dev"}});
    CHECK_ROWS(q(db, "WITH c(d, n) AS (SELECT dept_id, COUNT(*) FROM students GROUP BY dept_id), "
                     "     big AS (SELECT d FROM c WHERE n > 1) "
                     "SELECT dept_name FROM departments WHERE dept_id IN (SELECT d FROM big) ORDER BY dept_name"),
               {{"Computer"}, {"Mechanical"}});
    CHECK_ROWS(q(db, "WITH RECURSIVE nums(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM nums WHERE n < 5) "
                     "SELECT SUM(n), COUNT(*) FROM nums"),
               {{"15", "5"}});
    // Hierarchy walk.
    db.executeScript(
        "CREATE TABLE emp (id INT PRIMARY KEY, name TEXT, boss INT);"
        "INSERT INTO emp VALUES (1, 'CEO', NULL), (2, 'VP', 1), (3, 'Lead', 2), (4, 'Dev', 3), (5, 'Other', NULL);");
    CHECK_ROWS(q(db, "WITH RECURSIVE chain(id, name, lvl) AS (SELECT id, name, 0 FROM emp WHERE id = 1 "
                     "UNION ALL SELECT e.id, e.name, c.lvl + 1 FROM emp e JOIN chain c ON e.boss = c.id) "
                     "SELECT name, lvl FROM chain ORDER BY lvl"),
               {{"CEO", "0"}, {"VP", "1"}, {"Lead", "2"}, {"Dev", "3"}});
}

// ---------------------------------------------------------- window functions

TEST(window_functions) {
    Database db(mtest::freshDir("sql_window"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT name, ROW_NUMBER() OVER (ORDER BY marks DESC, id) FROM students ORDER BY id"),
               {{"Asha", "1"}, {"Ravi", "4"}, {"Meera", "2"}, {"Kabir", "6"}, {"Zoya", "5"}, {"Dev", "3"}});
    CHECK_ROWS(q(db, "SELECT name, RANK() OVER (ORDER BY marks DESC), DENSE_RANK() OVER (ORDER BY marks DESC) "
                     "FROM students ORDER BY marks DESC, id"),
               {{"Asha", "1", "1"}, {"Meera", "2", "2"}, {"Dev", "2", "2"}, {"Ravi", "4", "3"}, {"Zoya", "4", "3"},
                {"Kabir", "6", "4"}});
    CHECK_ROWS(q(db, "SELECT name, ROW_NUMBER() OVER (PARTITION BY dept_id ORDER BY marks DESC, id) AS rn FROM "
                     "students WHERE dept_id IS NOT NULL ORDER BY dept_id, rn"),
               {{"Asha", "1"}, {"Meera", "2"}, {"Dev", "3"}, {"Ravi", "1"}, {"Zoya", "2"}});
    CHECK_ROWS(q(db, "SELECT name, SUM(marks) OVER (PARTITION BY dept_id), COUNT(*) OVER () FROM students WHERE id <= 3 "
                     "ORDER BY id"),
               {{"Asha", "176", "3"}, {"Ravi", "72", "3"}, {"Meera", "176", "3"}});
    // Top student per department through a derived table.
    CHECK_ROWS(q(db, "SELECT name FROM (SELECT name, dept_id, RANK() OVER (PARTITION BY dept_id ORDER BY marks DESC) "
                     "AS r FROM students) t WHERE r = 1 AND dept_id IS NOT NULL ORDER BY name"),
               {{"Asha"}, {"Ravi"}, {"Zoya"}});
    CHECK_THROWS_MSG(q(db, "SELECT name FROM students WHERE ROW_NUMBER() OVER () = 1"), "not allowed in WHERE");
    CHECK_THROWS(q(db, "SELECT ROW_NUMBER() FROM students"));
}

// --------------------------------------------------------- set operations

TEST(union_intersect_except) {
    Database db(mtest::freshDir("sql_setop"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT dept_id FROM students UNION SELECT dept_id FROM departments ORDER BY 1"),
               {{"NULL"}, {"10"}, {"20"}, {"30"}});
    CHECK_EQ(q(db, "SELECT dept_id FROM students UNION ALL SELECT dept_id FROM departments").rows.size(), 9u);
    CHECK_ROWS(q(db, "SELECT dept_id FROM departments INTERSECT SELECT dept_id FROM students ORDER BY dept_id"),
               {{"10"}, {"20"}});
    CHECK_ROWS(q(db, "SELECT dept_id FROM departments EXCEPT SELECT dept_id FROM students"), {{"30"}});
    CHECK_THROWS_MSG(q(db, "SELECT id, name FROM students UNION SELECT dept_id FROM departments"), "column");
}

// ------------------------------------------------------------------- views

TEST(views_are_stored_and_queryable) {
    const std::string dir = mtest::freshDir("sql_views");
    {
        Database db(dir);
        createSampleData(db);
        q(db, "CREATE VIEW toppers AS SELECT id, name, marks FROM students WHERE marks >= 85");
        CHECK_ROWS(q(db, "SELECT name FROM toppers ORDER BY id"), {{"Asha"}, {"Meera"}, {"Dev"}});
        CHECK_ROWS(q(db, "SELECT t.name, d.dept_name FROM toppers t JOIN students s ON s.id = t.id JOIN departments d "
                         "ON d.dept_id = s.dept_id WHERE t.marks > 90"),
                   {{"Asha", "Computer"}});
        CHECK_THROWS_MSG(q(db, "CREATE VIEW toppers AS SELECT 1"), "already exists");
        CHECK_THROWS_MSG(q(db, "CREATE VIEW students AS SELECT 1"), "table named");
        CHECK_THROWS_MSG(q(db, "CREATE TABLE toppers (a INT)"), "view named");
        CHECK_THROWS_MSG(q(db, "CREATE VIEW bad AS SELECT nope FROM students"), "nope");
        CHECK_THROWS_MSG(q(db, "CREATE VIEW dup AS SELECT id, id FROM students"), "two columns");
        q(db, "INSERT INTO students VALUES (7, 'Isha', 30, 99)");
        CHECK_EQ(q(db, "SELECT COUNT(*) FROM toppers").rows[0][0].asInt(), 4);  // a view is not a copy
    }
    {
        Database db(dir);  // survives a restart
        CHECK_EQ(q(db, "SHOW VIEWS").rows.size(), 1u);
        QueryResult d = q(db, "DESCRIBE toppers");
        CHECK_EQ(d.rows.size(), 3u);
        q(db, "CREATE OR REPLACE VIEW toppers AS SELECT name FROM students WHERE marks > 95");
        CHECK_ROWS(q(db, "SELECT * FROM toppers"), {{"Isha"}});
        q(db, "DROP VIEW toppers");
        CHECK_THROWS(q(db, "SELECT * FROM toppers"));
        CHECK_THROWS_MSG(q(db, "DROP VIEW toppers"), "does not exist");
        q(db, "DROP VIEW IF EXISTS toppers");
        q(db, "BEGIN");
        CHECK_THROWS_MSG(q(db, "CREATE VIEW v AS SELECT 1"), "not allowed inside a transaction");
        q(db, "ROLLBACK");
    }
}

// ------------------------------------------------------ prepared statements

TEST(prepared_statements) {
    Database db(mtest::freshDir("sql_prepare"));
    createSampleData(db);
    q(db, "PREPARE by_dept AS SELECT name FROM students WHERE dept_id = ? ORDER BY id");
    CHECK_ROWS(q(db, "EXECUTE by_dept (20)"), {{"Ravi"}, {"Zoya"}});
    CHECK_ROWS(q(db, "EXECUTE by_dept (10)"), {{"Asha"}, {"Meera"}, {"Dev"}});
    q(db, "PREPARE add_student AS INSERT INTO students VALUES ($1, $2, $3, $4)");
    q(db, "EXECUTE add_student (8, 'O''Brien', 30, 50)");
    CHECK_ROWS(q(db, "EXECUTE by_dept (30)"), {{"O'Brien"}});
    CHECK_THROWS_MSG(q(db, "EXECUTE by_dept (1, 2)"), "expects 1 parameter");
    CHECK_THROWS_MSG(q(db, "EXECUTE nope (1)"), "does not exist");
    q(db, "DEALLOCATE by_dept");
    CHECK_THROWS_MSG(q(db, "EXECUTE by_dept (10)"), "does not exist");
    // Parameters are values, never SQL: this is a name, not an injection.
    q(db, "PREPARE find AS SELECT COUNT(*) FROM students WHERE name = ?");
    CHECK_ROWS(q(db, "EXECUTE find ('x'' OR 1=1 --')"), {{"0"}});
}

// ------------------------------------------------------------------ defaults

TEST(column_defaults_fill_missing_values) {
    const std::string dir = mtest::freshDir("sql_default");
    {
        Database db(dir);
        q(db, "CREATE TABLE items (id INT PRIMARY KEY, name TEXT DEFAULT 'unnamed', qty INT DEFAULT 1, note TEXT)");
        q(db, "INSERT INTO items (id) VALUES (1)");
        q(db, "INSERT INTO items (id, qty) VALUES (2, 5)");
    }
    Database db(dir);  // defaults are kept in the catalog
    q(db, "INSERT INTO items (id, name) VALUES (3, 'pen')");
    CHECK_ROWS(q(db, "SELECT * FROM items ORDER BY id"),
               {{"1", "unnamed", "1", "NULL"}, {"2", "unnamed", "5", "NULL"}, {"3", "pen", "1", "NULL"}});
}

// -------------------------------------------------------------- EXPLAIN

TEST(explain_and_explain_analyze) {
    Database db(mtest::freshDir("sql_explain"));
    createSampleData(db);
    QueryResult e = q(db, "EXPLAIN SELECT dept_id, COUNT(*) FROM students WHERE marks > 70 GROUP BY dept_id "
                          "HAVING COUNT(*) > 1 ORDER BY dept_id");
    std::set<std::string> steps;
    for (const Row& r : e.rows) steps.insert(r[0].toString());
    CHECK(steps.count("access"));
    CHECK(steps.count("filter"));
    CHECK(steps.count("group"));
    CHECK(steps.count("having"));
    CHECK(steps.count("sort"));
    QueryResult a = q(db, "EXPLAIN ANALYZE SELECT * FROM students WHERE id = 3");
    CHECK_EQ(a.columns.size(), 4u);
    CHECK_EQ(a.rows.back()[0].toString(), std::string("total"));
    CHECK_EQ(a.rows.back()[2].asInt(), 1);
    CHECK(!a.planJson.empty());
    CHECK(q(db, "SELECT * FROM students").planJson.find("\"op\"") != std::string::npos);
}

// --------------------------------------------- randomized: GROUP BY vs model

TEST(randomized_group_by_matches_model) {
    Database db(mtest::freshDir("sql_random"), DatabaseOptions{false, 64});
    q(db, "CREATE TABLE r (id INT PRIMARY KEY, g INT, v INT)");
    std::mt19937 rng(12345);
    std::map<int64_t, std::pair<int64_t, int64_t>> rows;  // id -> (g, v)
    for (int round = 0; round < 30; ++round) {
        const int op = static_cast<int>(rng() % 3);
        const int64_t id = static_cast<int64_t>(rng() % 60);
        const int64_t g = static_cast<int64_t>(rng() % 5), v = static_cast<int64_t>(rng() % 100);
        if (op == 0 && !rows.count(id)) {
            q(db, "INSERT INTO r VALUES (" + std::to_string(id) + ", " + std::to_string(g) + ", " + std::to_string(v) + ")");
            rows[id] = {g, v};
        } else if (op == 1) {
            q(db, "UPDATE r SET v = v + " + std::to_string(v) + " WHERE g = " + std::to_string(g));
            for (auto& [k, gv] : rows)
                if (gv.first == g) gv.second += v;
        } else if (op == 2 && rng() % 4 == 0) {
            q(db, "DELETE FROM r WHERE id < " + std::to_string(id / 4));
            for (auto it = rows.begin(); it != rows.end();) it = it->first < id / 4 ? rows.erase(it) : std::next(it);
        }
        for (int extra = 0; extra < 4; ++extra) {
            const int64_t nid = static_cast<int64_t>(rng() % 200) + 100;
            if (rows.count(nid)) continue;
            const int64_t ng = static_cast<int64_t>(rng() % 5), nv = static_cast<int64_t>(rng() % 100);
            q(db, "INSERT INTO r VALUES (" + std::to_string(nid) + ", " + std::to_string(ng) + ", " + std::to_string(nv) + ")");
            rows[nid] = {ng, nv};
        }
        const int64_t threshold = static_cast<int64_t>(rng() % 3);
        std::map<int64_t, std::tuple<int64_t, int64_t, int64_t>> model;  // g -> count, sum, max
        for (const auto& [k, gv] : rows) {
            auto& [c, s, m] = model[gv.first];
            if (c == 0 || gv.second > m) m = gv.second;
            ++c;
            s += gv.second;
        }
        Table expected;
        for (const auto& [g, csm] : model) {
            const auto& [c, s, m] = csm;
            if (c > threshold) expected.push_back({std::to_string(g), std::to_string(c), std::to_string(s), std::to_string(m)});
        }
        CHECK_ROWS(q(db, "SELECT g, COUNT(*), SUM(v), MAX(v) FROM r GROUP BY g HAVING COUNT(*) > " +
                             std::to_string(threshold) + " ORDER BY g"),
                   expected);
        // The same through a CTE and a window function must agree.
        Table viaWindow;
        for (const auto& row : expected) viaWindow.push_back({row[0], row[1]});
        CHECK_ROWS(q(db, "WITH w AS (SELECT DISTINCT g, COUNT(*) OVER (PARTITION BY g) AS c FROM r) SELECT g, c FROM w "
                         "WHERE c > " + std::to_string(threshold) + " ORDER BY g"),
                   viaWindow);
    }
}

int main() { return mtest::runAll(); }
