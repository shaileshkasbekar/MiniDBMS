// Tests for SQL JOINs: INNER, LEFT, RIGHT, FULL OUTER, CROSS and self joins,
// aliases, qualified and ambiguous names, multiple joins, WHERE / ORDER BY /
// LIMIT / aggregates on joins, empty tables, errors and EXPLAIN.

#include <random>
#include <set>

#include "engine/database.h"
#include "test_framework.h"

using namespace minidb;

namespace {

using Table = std::vector<std::vector<std::string>>;

// Result rows as text ("NULL" for NULL), for easy comparison.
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

// Sample schema from the assignment, with deliberate edge cases:
//   student 4 has no department (NULL), student 5 points to a missing one (99),
//   department 30 has no students, employee 1 has no manager,
//   employee 6 points to a missing manager (99).
void createSampleData(Database& db) {
    db.executeScript(
        "CREATE TABLE departments (dept_id INT PRIMARY KEY, dept_name TEXT);"
        "INSERT INTO departments VALUES (10, 'Computer'), (20, 'Mechanical'), (30, 'Civil');"
        "CREATE TABLE students (student_id INT PRIMARY KEY, name TEXT, dept_id INT);"
        "INSERT INTO students VALUES (1, 'Asha', 10), (2, 'Ravi', 20), (3, 'Meera', 10), (4, 'Kabir', NULL), (5, 'Zoya', 99);"
        "CREATE TABLE employees (employee_id INT PRIMARY KEY, name TEXT, manager_id INT);"
        "INSERT INTO employees VALUES (1, 'Director', NULL), (2, 'Manager A', 1), (3, 'Manager B', 1),"
        "                             (4, 'Engineer X', 2), (5, 'Engineer Y', 2), (6, 'Intern', 99);"
        "CREATE TABLE courses (course_id INT PRIMARY KEY, dept_id INT, title TEXT);"
        "INSERT INTO courses VALUES (100, 10, 'DBMS'), (101, 10, 'Compilers'), (200, 20, 'Thermodynamics');"
        "CREATE TABLE clubs (club_id INT PRIMARY KEY, dept_id INT, club_name TEXT);"  // stays empty
        "CREATE TABLE events (event_id INT, club_id INT);");                           // stays empty
}

}  // namespace

// ------------------------------------------------------------ the six types

TEST(inner_join_returns_only_matching_rows) {
    Database db(mtest::freshDir("join_inner"));
    createSampleData(db);
    QueryResult r = q(db,
                      "SELECT s.name, d.dept_name FROM students s INNER JOIN departments d "
                      "ON s.dept_id = d.dept_id ORDER BY s.student_id");
    CHECK(r.columns == std::vector<std::string>({"s.name", "d.dept_name"}));
    CHECK_ROWS(r, {{"Asha", "Computer"}, {"Ravi", "Mechanical"}, {"Meera", "Computer"}});
    // Plain JOIN means INNER JOIN.
    CHECK_ROWS(q(db, "SELECT s.name FROM students s JOIN departments d ON s.dept_id = d.dept_id ORDER BY s.name"),
               {{"Asha"}, {"Meera"}, {"Ravi"}});
    CHECK(r.accessPath.find("INNER JOIN departments d [hash join]") != std::string::npos);
}

TEST(left_join_keeps_unmatched_left_rows_with_nulls) {
    Database db(mtest::freshDir("join_left"));
    createSampleData(db);
    const char* expected = "SELECT s.name, d.dept_name FROM students s {} departments d ON s.dept_id = d.dept_id ORDER BY s.student_id";
    for (const char* kw : {"LEFT JOIN", "LEFT OUTER JOIN"}) {
        std::string sql = expected;
        sql.replace(sql.find("{}"), 2, kw);
        QueryResult r = q(db, sql);
        CHECK_ROWS(r, {{"Asha", "Computer"}, {"Ravi", "Mechanical"}, {"Meera", "Computer"}, {"Kabir", "NULL"}, {"Zoya", "NULL"}});
        CHECK(r.rows[3][1].isNull() && r.rows[4][1].isNull());  // real NULLs, not text
    }
}

TEST(right_join_keeps_unmatched_right_rows_with_nulls) {
    Database db(mtest::freshDir("join_right"));
    createSampleData(db);
    for (const char* kw : {"RIGHT JOIN", "RIGHT OUTER JOIN"}) {
        QueryResult r = q(db, std::string("SELECT s.name, d.dept_name FROM students s ") + kw +
                                  " departments d ON s.dept_id = d.dept_id ORDER BY d.dept_id, s.student_id");
        CHECK_ROWS(r, {{"Asha", "Computer"}, {"Meera", "Computer"}, {"Ravi", "Mechanical"}, {"NULL", "Civil"}});
        CHECK(r.rows[3][0].isNull());
    }
}

TEST(full_outer_join_keeps_unmatched_rows_of_both_sides) {
    Database db(mtest::freshDir("join_full"));
    createSampleData(db);
    for (const char* kw : {"FULL OUTER JOIN", "FULL JOIN"}) {
        QueryResult r = q(db, std::string("SELECT s.student_id, s.name, d.dept_id, d.dept_name FROM students s ") + kw +
                                  " departments d ON s.dept_id = d.dept_id ORDER BY s.student_id, d.dept_id");
        CHECK_ROWS(r, {{"NULL", "NULL", "30", "Civil"},  // department without students (NULLs sort first)
                       {"1", "Asha", "10", "Computer"},
                       {"2", "Ravi", "20", "Mechanical"},
                       {"3", "Meera", "10", "Computer"},
                       {"4", "Kabir", "NULL", "NULL"},   // student without department
                       {"5", "Zoya", "NULL", "NULL"}});  // student with a missing department
    }
}

TEST(cross_join_returns_the_cartesian_product) {
    Database db(mtest::freshDir("join_cross"));
    createSampleData(db);
    QueryResult r = q(db, "SELECT COUNT(*) FROM students CROSS JOIN departments");
    CHECK_ROWS(r, {{"15"}});  // 5 students x 3 departments
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM students, departments"), {{"15"}});  // comma syntax
    r = q(db,
          "SELECT s.name, d.dept_name FROM students s CROSS JOIN departments d "
          "WHERE s.student_id <= 2 ORDER BY s.student_id, d.dept_id");
    CHECK_ROWS(r, {{"Asha", "Computer"}, {"Asha", "Mechanical"}, {"Asha", "Civil"},
                   {"Ravi", "Computer"}, {"Ravi", "Mechanical"}, {"Ravi", "Civil"}});
}

TEST(self_join_with_aliases) {
    Database db(mtest::freshDir("join_self"));
    createSampleData(db);
    QueryResult r = q(db,
                      "SELECT e.name, m.name AS manager_name FROM employees e "
                      "LEFT JOIN employees m ON e.manager_id = m.employee_id ORDER BY e.employee_id");
    CHECK(r.columns == std::vector<std::string>({"e.name", "manager_name"}));
    CHECK_ROWS(r, {{"Director", "NULL"},
                   {"Manager A", "Director"},
                   {"Manager B", "Director"},
                   {"Engineer X", "Manager A"},
                   {"Engineer Y", "Manager A"},
                   {"Intern", "NULL"}});  // manager 99 does not exist
    // INNER self join: only employees whose manager exists.
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM employees e JOIN employees m ON e.manager_id = m.employee_id"), {{"4"}});
    // Two levels: employee -> manager -> manager's manager.
    r = q(db,
          "SELECT e.name, m.name, g.name FROM employees e JOIN employees m ON e.manager_id = m.employee_id "
          "JOIN employees g ON m.manager_id = g.employee_id ORDER BY e.employee_id");
    CHECK_ROWS(r, {{"Engineer X", "Manager A", "Director"}, {"Engineer Y", "Manager A", "Director"}});
}

// -------------------------------------------------- names, aliases, columns

TEST(duplicate_column_names_are_qualified_or_rejected_as_ambiguous) {
    Database db(mtest::freshDir("join_dup"));
    createSampleData(db);
    QueryResult r = q(db, "SELECT * FROM students s JOIN departments d ON s.dept_id = d.dept_id WHERE s.student_id = 2");
    // dept_id exists in both tables, so SELECT * labels it with the alias.
    CHECK(r.columns == std::vector<std::string>({"student_id", "name", "s.dept_id", "d.dept_id", "dept_name"}));
    CHECK_ROWS(r, {{"2", "Ravi", "20", "20", "Mechanical"}});
    // t.* selects one table's columns (dept_id is still labelled d.dept_id: it exists in both tables).
    CHECK(q(db, "SELECT d.*, s.name FROM students s JOIN departments d ON s.dept_id = d.dept_id").columns ==
          std::vector<std::string>({"d.dept_id", "dept_name", "s.name"}));
    // Unqualified dept_id is ambiguous everywhere it is used.
    CHECK_THROWS_MSG(q(db, "SELECT dept_id FROM students s JOIN departments d ON s.dept_id = d.dept_id"),
                     "Column 'dept_id' is ambiguous: it exists in s and d. Write s.dept_id or d.dept_id");
    CHECK_THROWS_MSG(q(db, "SELECT s.name FROM students s JOIN departments d ON s.dept_id = d.dept_id WHERE dept_id = 10"),
                     "ambiguous");
    CHECK_THROWS_MSG(q(db, "SELECT s.name FROM students s JOIN departments d ON dept_id = 10"), "ambiguous");
    CHECK_THROWS_MSG(q(db, "SELECT s.name FROM students s JOIN departments d ON s.dept_id = d.dept_id ORDER BY dept_id"),
                     "(in ORDER BY)");
    // A name that exists in only one table needs no qualifier.
    CHECK_ROWS(q(db, "SELECT name, dept_name FROM students s JOIN departments d ON s.dept_id = d.dept_id WHERE student_id = 1"),
               {{"Asha", "Computer"}});
}

TEST(table_aliases_and_table_name_qualifiers) {
    Database db(mtest::freshDir("join_alias"));
    createSampleData(db);
    const Table expected = {{"Asha", "Computer"}};
    // AS alias, bare alias, and no alias (table names as qualifiers).
    CHECK_ROWS(q(db, "SELECT s.name, d.dept_name FROM students AS s JOIN departments AS d ON s.dept_id = d.dept_id WHERE s.student_id = 1"),
               expected);
    CHECK_ROWS(q(db, "SELECT s.name, d.dept_name FROM students s JOIN departments d ON s.dept_id = d.dept_id WHERE s.student_id = 1"),
               expected);
    CHECK_ROWS(q(db, "SELECT students.name, departments.dept_name FROM students JOIN departments "
                     "ON students.dept_id = departments.dept_id WHERE students.student_id = 1"),
               expected);
    // Column aliases with and without AS, and ORDER BY an alias.
    QueryResult r = q(db,
                      "SELECT s.name AS student, d.dept_name dept FROM students s JOIN departments d "
                      "ON s.dept_id = d.dept_id ORDER BY student DESC");
    CHECK(r.columns == std::vector<std::string>({"student", "dept"}));
    CHECK_ROWS(r, {{"Ravi", "Mechanical"}, {"Meera", "Computer"}, {"Asha", "Computer"}});
    // Once a table has an alias, the alias must be used.
    CHECK_THROWS_MSG(q(db, "SELECT students.name FROM students s JOIN departments d ON s.dept_id = d.dept_id"),
                     "has the alias 's' in this query, so write s.name");
    CHECK_THROWS_MSG(q(db, "SELECT x.name FROM students s JOIN departments d ON s.dept_id = d.dept_id"),
                     "Unknown table or alias 'x'");
    CHECK_THROWS_MSG(q(db, "SELECT s.nope FROM students s JOIN departments d ON s.dept_id = d.dept_id"),
                     "Unknown column 's.nope': table 'students' has no column 'nope'");
    CHECK_THROWS_MSG(q(db, "SELECT x.* FROM students s JOIN departments d ON s.dept_id = d.dept_id"),
                     "Unknown table or alias 'x'");
    // The same table twice needs two different aliases.
    CHECK_THROWS_MSG(q(db, "SELECT * FROM employees JOIN employees ON employees.manager_id = employees.employee_id"),
                     "is used twice in FROM");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN departments s ON s.dept_id = s.dept_id"), "is used twice in FROM");
}

// --------------------------------------------------------- multiple joins

TEST(multiple_joins_in_one_query) {
    Database db(mtest::freshDir("join_multi"));
    createSampleData(db);
    QueryResult r = q(db,
                      "SELECT s.name, d.dept_name, c.title FROM students s "
                      "JOIN departments d ON s.dept_id = d.dept_id "
                      "JOIN courses c ON c.dept_id = d.dept_id ORDER BY s.student_id, c.course_id");
    CHECK_ROWS(r, {{"Asha", "Computer", "DBMS"}, {"Asha", "Computer", "Compilers"},
                   {"Ravi", "Mechanical", "Thermodynamics"},
                   {"Meera", "Computer", "DBMS"}, {"Meera", "Computer", "Compilers"}});
    // Mixed join types: students without a department still appear.
    r = q(db,
          "SELECT s.name, d.dept_name, c.title FROM students s "
          "LEFT JOIN departments d ON s.dept_id = d.dept_id "
          "LEFT JOIN courses c ON c.dept_id = d.dept_id WHERE s.student_id >= 3 ORDER BY s.student_id, c.course_id");
    CHECK_ROWS(r, {{"Meera", "Computer", "DBMS"}, {"Meera", "Computer", "Compilers"},
                   {"Kabir", "NULL", "NULL"}, {"Zoya", "NULL", "NULL"}});
    // RIGHT JOIN as the second step keeps Civil (no students, no courses).
    r = q(db,
          "SELECT d.dept_name, s.name, c.title FROM students s JOIN courses c ON c.dept_id = s.dept_id "
          "RIGHT JOIN departments d ON d.dept_id = s.dept_id ORDER BY d.dept_id, s.student_id, c.course_id");
    CHECK_ROWS(r, {{"Computer", "Asha", "DBMS"}, {"Computer", "Asha", "Compilers"},
                   {"Computer", "Meera", "DBMS"}, {"Computer", "Meera", "Compilers"},
                   {"Mechanical", "Ravi", "Thermodynamics"}, {"Civil", "NULL", "NULL"}});
    r = q(db, "SELECT COUNT(*) AS n FROM students s JOIN courses c ON c.dept_id = s.dept_id "
              "RIGHT JOIN departments d ON d.dept_id = s.dept_id WHERE d.dept_id = 30");
    CHECK(r.columns == std::vector<std::string>({"n"}));
    CHECK_ROWS(r, {{"1"}});
    // An ON clause may only use tables listed before it.
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN departments d ON c.dept_id = d.dept_id "
                           "JOIN courses c ON c.dept_id = d.dept_id"),
                     "uses a table that is joined later");
}

// ----------------------------------------------- WHERE / ORDER BY / LIMIT

TEST(join_with_where) {
    Database db(mtest::freshDir("join_where"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT s.name FROM students s JOIN departments d ON s.dept_id = d.dept_id "
                     "WHERE d.dept_name = 'Computer' ORDER BY s.name"),
               {{"Asha"}, {"Meera"}});
    // Anti-join: students whose department is missing.
    CHECK_ROWS(q(db, "SELECT s.name FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id "
                     "WHERE d.dept_id IS NULL ORDER BY s.name"),
               {{"Kabir"}, {"Zoya"}});
    // A condition in ON keeps unmatched left rows; the same condition in WHERE removes them.
    CHECK_ROWS(q(db, "SELECT s.name, d.dept_name FROM students s LEFT JOIN departments d "
                     "ON s.dept_id = d.dept_id AND d.dept_name = 'Computer' ORDER BY s.student_id"),
               {{"Asha", "Computer"}, {"Ravi", "NULL"}, {"Meera", "Computer"}, {"Kabir", "NULL"}, {"Zoya", "NULL"}});
    CHECK_ROWS(q(db, "SELECT s.name FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id "
                     "WHERE d.dept_name = 'Computer' ORDER BY s.student_id"),
               {{"Asha"}, {"Meera"}});
    // Arithmetic, BETWEEN and OR also work across tables.
    CHECK_ROWS(q(db, "SELECT s.name FROM students s JOIN departments d ON s.dept_id = d.dept_id "
                     "WHERE d.dept_id * 2 = 40 OR s.student_id BETWEEN 3 AND 3 ORDER BY s.name"),
               {{"Meera"}, {"Ravi"}});
}

TEST(join_with_order_by_and_limit) {
    Database db(mtest::freshDir("join_order"));
    createSampleData(db);
    const std::string base = "SELECT s.name, d.dept_name FROM students s JOIN departments d ON s.dept_id = d.dept_id ";
    CHECK_ROWS(q(db, base + "ORDER BY d.dept_name DESC, s.name ASC"),
               {{"Ravi", "Mechanical"}, {"Asha", "Computer"}, {"Meera", "Computer"}});
    CHECK_ROWS(q(db, base + "ORDER BY s.name LIMIT 2"), {{"Asha", "Computer"}, {"Meera", "Computer"}});
    CHECK_ROWS(q(db, base + "ORDER BY s.name LIMIT 0"), {});
    CHECK_EQ(q(db, base + "LIMIT 1").rows.size(), 1u);
    // ORDER BY a column that is not selected.
    CHECK_ROWS(q(db, "SELECT s.name FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id ORDER BY d.dept_id DESC, s.name"),
               {{"Ravi"}, {"Asha"}, {"Meera"}, {"Kabir"}, {"Zoya"}});  // NULLs last when descending
}

TEST(aggregates_over_joins) {
    Database db(mtest::freshDir("join_agg"));
    createSampleData(db);
    QueryResult r = q(db,
                      "SELECT COUNT(*), COUNT(d.dept_name), MIN(s.name), MAX(d.dept_id) AS top "
                      "FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id");
    CHECK(r.columns == std::vector<std::string>({"COUNT(*)", "COUNT(d.dept_name)", "MIN(s.name)", "top"}));
    CHECK_ROWS(r, {{"5", "3", "Asha", "20"}});
    CHECK_ROWS(q(db, "SELECT SUM(c.course_id) FROM departments d JOIN courses c ON c.dept_id = d.dept_id "
                     "WHERE d.dept_name = 'Computer'"),
               {{"201"}});
}

// ------------------------------------------------------------ empty tables

TEST(joins_with_empty_tables) {
    Database db(mtest::freshDir("join_empty"));
    createSampleData(db);
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM students s JOIN clubs c ON c.dept_id = s.dept_id"), {{"0"}});
    QueryResult r = q(db, "SELECT s.name, c.club_name FROM students s LEFT JOIN clubs c ON c.dept_id = s.dept_id ORDER BY s.student_id");
    CHECK_EQ(r.rows.size(), 5u);
    for (const Row& row : r.rows) CHECK(row[1].isNull());
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM clubs c RIGHT JOIN students s ON c.dept_id = s.dept_id"), {{"5"}});
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM clubs c FULL OUTER JOIN students s ON c.dept_id = s.dept_id"), {{"5"}});
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM clubs c FULL OUTER JOIN events e ON e.club_id = c.club_id"), {{"0"}});
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM students CROSS JOIN clubs"), {{"0"}});
    CHECK_ROWS(q(db, "SELECT * FROM clubs c LEFT JOIN events e ON e.club_id = c.club_id"), {});
    // Even with no rows, the result has the right (qualified) columns.
    CHECK(q(db, "SELECT * FROM clubs c LEFT JOIN events e ON e.club_id = c.club_id").columns ==
          std::vector<std::string>({"c.club_id", "dept_id", "club_name", "event_id", "e.club_id"}));
}

// ------------------------------------------------- conditions and methods

TEST(non_equality_on_conditions_use_a_nested_loop_join) {
    Database db(mtest::freshDir("join_nonequi"));
    createSampleData(db);
    QueryResult r = q(db, "SELECT s.name, d.dept_name FROM students s JOIN departments d ON s.dept_id < d.dept_id "
                          "WHERE s.student_id = 1 ORDER BY d.dept_id");
    CHECK_ROWS(r, {{"Asha", "Mechanical"}, {"Asha", "Civil"}});
    CHECK(r.accessPath.find("[nested loop join]") != std::string::npos);
    // Text keys work too.
    db.execute("INSERT INTO employees VALUES (7, 'Asha', 1)");
    CHECK_ROWS(q(db, "SELECT s.student_id, e.employee_id FROM students s JOIN employees e ON s.name = e.name"), {{"1", "7"}});
    // INT and DOUBLE keys compare by value (10 = 10.0) in a hash join.
    db.executeScript("CREATE TABLE budgets (dept DOUBLE, amount INT); INSERT INTO budgets VALUES (10.0, 500), (20.5, 7);");
    CHECK_ROWS(q(db, "SELECT d.dept_name, b.amount FROM departments d JOIN budgets b ON d.dept_id = b.dept"), {{"Computer", "500"}});
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN departments d ON s.name = d.dept_id"),
                     "Cannot compare s.name (TEXT) with d.dept_id (INT) in the ON condition");
}

TEST(explain_shows_scans_and_join_methods) {
    Database db(mtest::freshDir("join_explain"));
    createSampleData(db);
    QueryResult e = q(db,
                      "EXPLAIN SELECT s.name FROM students s LEFT JOIN departments d ON s.dept_id = d.dept_id "
                      "CROSS JOIN courses c WHERE c.course_id = 100 ORDER BY s.name LIMIT 3");
    CHECK_ROWS(e, {{"scan", "FULL TABLE SCAN on students s"},
                   {"scan", "FULL TABLE SCAN on departments d"},
                   {"scan", "FULL TABLE SCAN on courses c"},
                   {"join", "LEFT JOIN departments d: hash join on s.dept_id = d.dept_id, condition (s.dept_id = d.dept_id)"},
                   {"join", "CROSS JOIN courses c: nested loop join (every combination of rows)"},
                   {"filter", "(c.course_id = 100)"},
                   {"sort", "s.name ASC"},
                   {"limit", "3"}});
}

TEST(join_syntax_errors) {
    Database db(mtest::freshDir("join_errors"));
    createSampleData(db);
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN departments d"), "expected ON <condition> after INNER JOIN departments");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s LEFT JOIN departments d WHERE s.student_id = 1"), "expected ON <condition>");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s CROSS JOIN departments d ON s.dept_id = d.dept_id"),
                     "CROSS JOIN does not take an ON condition");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s NATURAL JOIN departments d"), "NATURAL JOIN is not supported");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN departments d USING (dept_id)"), "USING (...) is not supported");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s LEFT departments d ON s.dept_id = d.dept_id"), "expected JOIN");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN nowhere n ON s.dept_id = n.id"), "Table 'nowhere' does not exist");
    CHECK_THROWS_MSG(q(db, "SELECT * FROM students s JOIN departments d ON s.nope = d.dept_id"), "Unknown column 's.nope'");
}

// ------------------------------------------------ correctness by comparison

// The hash join must give exactly the same rows as the nested loop join for
// every join type, including NULL keys and duplicate keys.
TEST(hash_join_and_nested_loop_join_agree_randomized) {
    Database db(mtest::freshDir("join_random"));
    db.executeScript("CREATE TABLE a (id INT PRIMARY KEY, k INT); CREATE TABLE b (id INT PRIMARY KEY, k INT);");
    std::mt19937 rng(11);
    for (const char* t : {"a", "b"}) {
        std::string sql = std::string("INSERT INTO ") + t + " VALUES ";
        for (int i = 0; i < 120; ++i) {
            const int r = static_cast<int>(rng() % 25);
            sql += (i ? "," : "") + std::string("(") + std::to_string(i) + "," + (r == 0 ? "NULL" : std::to_string(r % 15)) + ")";
        }
        db.execute(sql);
    }
    for (const char* type : {"JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL OUTER JOIN"}) {
        const std::string pre = std::string("SELECT a.id, b.id FROM a ") + type + " b ON ";
        QueryResult hash = q(db, pre + "a.k = b.k ORDER BY a.id, b.id");
        QueryResult loop = q(db, pre + "a.k <= b.k AND a.k >= b.k ORDER BY a.id, b.id");
        CHECK(hash.accessPath.find("[hash join]") != std::string::npos);
        CHECK(loop.accessPath.find("[nested loop join]") != std::string::npos);
        CHECK(text(hash) == text(loop));
        CHECK(!hash.rows.empty());
    }
    // Sanity check of the sizes against a manual count.
    std::multiset<int64_t> ka, kb;
    for (const Row& row : q(db, "SELECT k FROM a WHERE k IS NOT NULL").rows) ka.insert(row[0].asInt());
    for (const Row& row : q(db, "SELECT k FROM b WHERE k IS NOT NULL").rows) kb.insert(row[0].asInt());
    int64_t pairs = 0;
    for (int64_t k : ka) pairs += static_cast<int64_t>(kb.count(k));
    CHECK_EQ(q(db, "SELECT COUNT(*) FROM a JOIN b ON a.k = b.k").rows[0][0].asInt(), pairs);
}

// ---------------------------------------------------- backward compatibility

TEST(single_table_queries_accept_qualifiers_and_aliases) {
    Database db(mtest::freshDir("join_compat"));
    createSampleData(db);
    QueryResult r = q(db, "SELECT s.name FROM students s WHERE s.student_id = 2");
    CHECK_ROWS(r, {{"Ravi"}});
    CHECK(r.accessPath.find("INDEX LOOKUP on students using pk_students") != std::string::npos);  // index still used
    CHECK_ROWS(q(db, "SELECT students.name FROM students WHERE students.student_id = 1"), {{"Asha"}});
    CHECK_ROWS(q(db, "SELECT name AS n FROM students WHERE dept_id = 10 ORDER BY n DESC"), {{"Meera"}, {"Asha"}});
    db.execute("UPDATE students SET name = 'Asha K' WHERE students.student_id = 1");
    CHECK_ROWS(q(db, "SELECT name FROM students WHERE student_id = 1"), {{"Asha K"}});
    db.execute("DELETE FROM students WHERE students.student_id = 5");
    CHECK_ROWS(q(db, "SELECT COUNT(*) FROM students"), {{"4"}});
    CHECK_THROWS_MSG(q(db, "SELECT x.name FROM students"), "Unknown table or alias 'x'");
    CHECK_THROWS_MSG(q(db, "SELECT nope FROM students"), "Unknown column 'nope' in table 'students'");
}

int main() { return mtest::runAll(); }
