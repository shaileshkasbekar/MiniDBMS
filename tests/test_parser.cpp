// Tests for the SQL lexer and parser.

#include "sql/lexer.h"
#include "sql/parser.h"
#include "test_framework.h"

using namespace minidb;

namespace {

template <typename T>
T& only(std::vector<Statement>& stmts) {
    if (stmts.size() != 1) MT_FAIL("expected exactly one statement, got " << stmts.size());
    T* s = std::get_if<T>(&stmts[0]);
    if (!s) MT_FAIL("statement has unexpected type");
    return *s;
}

}  // namespace

TEST(lexer_tokens) {
    auto toks = tokenize("SELECT name, 42, 3.5, 'it''s' FROM T1 WHERE x <= -2 -- comment\n;");
    std::vector<std::string> texts;
    for (const Token& t : toks) texts.push_back(t.text);
    std::vector<std::string> expected = {"select", "name", ",", "42", ",", "3.5", ",", "it's", "from", "t1",
                                         "where",  "x",    "<=", "-", "2", ";",   ""};
    CHECK(texts == expected);
    CHECK(toks[3].type == TokenType::Integer);
    CHECK(toks[5].type == TokenType::Float);
    CHECK(toks[7].type == TokenType::String);
    CHECK(toks.back().type == TokenType::End);
    CHECK_THROWS_MSG(tokenize("SELECT 'abc"), "Unterminated string");
    CHECK_THROWS_MSG(tokenize("SELECT #"), "Unexpected character");
    CHECK_THROWS(tokenize("SELECT 12abc"));
}

TEST(parse_create_table) {
    auto stmts = parseSql(
        "CREATE TABLE IF NOT EXISTS Users (id INT PRIMARY KEY, name VARCHAR(50) NOT NULL, "
        "score DOUBLE, code INTEGER UNIQUE);");
    auto& s = only<CreateTableStmt>(stmts);
    CHECK_EQ(s.table, std::string("users"));
    CHECK(s.ifNotExists);
    CHECK_EQ(s.columns.size(), 4u);
    CHECK(s.columns[0].primaryKey && s.columns[0].type == DataType::Int);
    CHECK(s.columns[1].notNull && s.columns[1].type == DataType::Text);
    CHECK(s.columns[2].type == DataType::Double && !s.columns[2].notNull);
    CHECK(s.columns[3].unique);

    auto t = parseSql("create table t (a int, b text, primary key (a))");
    CHECK(only<CreateTableStmt>(t).columns[0].primaryKey);
    CHECK_THROWS_MSG(parseSql("CREATE TABLE t (a BLOB)"), "Unknown data type");
    CHECK_THROWS_MSG(parseSql("CREATE TABLE select (a INT)"), "expected table name");
}

TEST(parse_insert_multi_row) {
    auto stmts = parseSql("INSERT INTO t (a, b) VALUES (1, 'x'), (-2, NULL), (3 + 4, 'z')");
    auto& s = only<InsertStmt>(stmts);
    CHECK_EQ(s.table, std::string("t"));
    CHECK(s.columns == std::vector<std::string>({"a", "b"}));
    CHECK_EQ(s.rows.size(), 3u);
    CHECK(s.rows[1][0]->kind == ExprKind::Literal);
    CHECK_EQ(s.rows[1][0]->literal, Value::Int(-2));  // folded negative literal
    CHECK(s.rows[1][1]->literal.isNull());
    CHECK(s.rows[2][0]->kind == ExprKind::Binary);
}

TEST(parse_select_full) {
    auto stmts = parseSql("SELECT id, name FROM users WHERE age >= 18 AND city = 'Pune' ORDER BY age DESC, id LIMIT 10");
    auto& s = only<SelectStmt>(stmts);
    CHECK_EQ(s.items.size(), 2u);
    CHECK_EQ(s.items[1].column, std::string("name"));
    CHECK(s.where && s.where->kind == ExprKind::Binary && s.where->binop == BinOp::And);
    CHECK_EQ(s.orderBy.size(), 2u);
    CHECK(s.orderBy[0].desc && !s.orderBy[1].desc);
    CHECK(s.limit && *s.limit == 10);
    CHECK(!s.explain);

    auto agg = parseSql("EXPLAIN SELECT COUNT(*), AVG(score), max(age) FROM users");
    auto& a = only<SelectStmt>(agg);
    CHECK(a.explain);
    CHECK(a.items[0].agg == AggFunc::Count && a.items[0].star);
    CHECK_EQ(a.items[1].label(), std::string("AVG(score)"));
    CHECK(a.items[2].agg == AggFunc::Max);
    CHECK_THROWS_MSG(parseSql("SELECT SUM(*) FROM t"), "Only COUNT");
}

TEST(parse_expression_precedence) {
    auto stmts = parseSql("SELECT * FROM t WHERE a = 1 OR b = 2 AND NOT c < 3 + 4 * 5");
    auto& s = only<SelectStmt>(stmts);
    CHECK_EQ(exprToString(*s.where), std::string("((a = 1) OR ((b = 2) AND NOT (c < (3 + (4 * 5)))))"));

    auto between = parseSql("SELECT * FROM t WHERE x BETWEEN 1 AND 5 AND y IS NOT NULL");
    CHECK_EQ(exprToString(*only<SelectStmt>(between).where),
             std::string("(((x >= 1) AND (x <= 5)) AND y IS NOT NULL)"));

    auto parens = parseSql("SELECT * FROM t WHERE (a + 1) * 2 <> -b");
    CHECK_EQ(exprToString(*only<SelectStmt>(parens).where), std::string("(((a + 1) * 2) != -b)"));
}

TEST(parse_update_delete_drop_show) {
    auto u = parseSql("UPDATE t SET a = a + 1, b = 'x' WHERE id = 3");
    auto& us = only<UpdateStmt>(u);
    CHECK_EQ(us.assignments.size(), 2u);
    CHECK(us.where != nullptr);

    auto d = parseSql("DELETE FROM t");
    CHECK(only<DeleteStmt>(d).where == nullptr);

    auto many = parseSql("DROP TABLE IF EXISTS t; DROP INDEX idx_a; CREATE UNIQUE INDEX idx_b ON t (b); "
                         "SHOW TABLES; SHOW INDEXES; DESCRIBE t;;");
    CHECK_EQ(many.size(), 6u);
    CHECK(std::get<DropTableStmt>(many[0]).ifExists);
    CHECK_EQ(std::get<DropIndexStmt>(many[1]).name, std::string("idx_a"));
    CHECK(std::get<CreateIndexStmt>(many[2]).unique);
    CHECK(std::holds_alternative<ShowTablesStmt>(many[3]));
    CHECK(std::holds_alternative<ShowIndexesStmt>(many[4]));
    CHECK_EQ(std::get<DescribeStmt>(many[5]).table, std::string("t"));
}

TEST(parse_database_statements) {
    auto s = parseSql("CREATE DATABASE College; CREATE DATABASE IF NOT EXISTS shop; USE college; SHOW DATABASES; "
                      "DROP DATABASE shop; DROP DATABASE IF EXISTS old");
    CHECK_EQ(s.size(), 6u);
    CHECK_EQ(std::get<CreateDatabaseStmt>(s[0]).name, std::string("college"));
    CHECK(std::get<CreateDatabaseStmt>(s[1]).ifNotExists);
    CHECK_EQ(std::get<UseDatabaseStmt>(s[2]).name, std::string("college"));
    CHECK(std::holds_alternative<ShowDatabasesStmt>(s[3]));
    CHECK_EQ(std::get<DropDatabaseStmt>(s[4]).name, std::string("shop"));
    CHECK(std::get<DropDatabaseStmt>(s[5]).ifExists);
    CHECK_EQ(statementKind(s[0]), std::string("CREATE DATABASE"));
    CHECK_EQ(statementKind(s[2]), std::string("USE"));
    CHECK_THROWS_MSG(parseSql("USE"), "expected database name");
    CHECK_THROWS_MSG(parseSql("CREATE DATABASE select"), "expected database name");
}

TEST(parse_joins_aliases_and_qualified_names) {
    auto stmts = parseSql(
        "SELECT s.name AS student, d.*, COUNT(s.id) n FROM Students AS s "
        "LEFT OUTER JOIN departments d ON s.dept_id = d.dept_id AND d.dept_id > 0 "
        "CROSS JOIN rooms, courses c JOIN extra ON c.id = extra.id "
        "WHERE s.age >= 18 ORDER BY d.dept_name DESC, student LIMIT 5");
    auto& s = only<SelectStmt>(stmts);
    CHECK_EQ(s.table, std::string("students"));
    CHECK_EQ(s.alias, std::string("s"));
    CHECK_EQ(s.items.size(), 3u);
    CHECK(s.items[0].table == "s" && s.items[0].column == "name" && s.items[0].alias == "student");
    CHECK(s.items[1].table == "d" && s.items[1].star && s.items[1].alias.empty());
    CHECK(s.items[2].agg == AggFunc::Count && s.items[2].table == "s" && s.items[2].alias == "n");
    CHECK_EQ(s.items[2].label(), std::string("n"));
    CHECK_EQ(s.joins.size(), 4u);
    CHECK(s.joins[0].type == JoinType::Left && s.joins[0].table == "departments" && s.joins[0].alias == "d");
    CHECK_EQ(exprToString(*s.joins[0].on), std::string("((s.dept_id = d.dept_id) AND (d.dept_id > 0))"));
    CHECK(s.joins[1].type == JoinType::Cross && s.joins[1].table == "rooms" && !s.joins[1].on);
    CHECK(s.joins[2].type == JoinType::Cross && s.joins[2].table == "courses" && s.joins[2].alias == "c");  // comma
    CHECK(s.joins[3].type == JoinType::Inner && s.joins[3].alias.empty());
    CHECK_EQ(exprToString(*s.where), std::string("(s.age >= 18)"));
    CHECK(s.orderBy[0].table == "d" && s.orderBy[0].desc && s.orderBy[1].column == "student");
    for (const char* kw : {"INNER JOIN", "RIGHT JOIN", "RIGHT OUTER JOIN", "FULL JOIN", "FULL OUTER JOIN"}) {
        auto j = parseSql(std::string("SELECT * FROM a ") + kw + " b ON a.x = b.x");
        CHECK_EQ(std::get<SelectStmt>(j[0]).joins.size(), 1u);
    }
    CHECK_THROWS_MSG(parseSql("SELECT * FROM a JOIN b"), "expected ON <condition>");
    CHECK_THROWS_MSG(parseSql("SELECT * FROM a CROSS JOIN b ON a.x = b.x"), "CROSS JOIN does not take an ON");
    CHECK_THROWS_MSG(parseSql("SELECT * FROM a FULL OUTER b ON a.x = b.x"), "expected JOIN");
    CHECK_THROWS_MSG(parseSql("SELECT a. FROM a"), "column name after '.'");
    CHECK_THROWS_MSG(parseSql("SELECT * AS x FROM a"), "expected FROM");  // * cannot have an alias
}

TEST(parse_errors_are_reported) {
    CHECK_THROWS_MSG(parseSql("SELEC * FROM t"), "expected a statement");
    CHECK_THROWS_MSG(parseSql("SELECT * t"), "expected FROM");
    CHECK_THROWS_MSG(parseSql("SELECT * FROM t WHERE"), "near end of input");
    CHECK_THROWS_MSG(parseSql("INSERT INTO t VALUES (1, 2"), "expected ')'");
    CHECK_THROWS_MSG(parseSql("SELECT * FROM t LIMIT -1"), "LIMIT");
    // "FROM t extra" is now a table alias (standard SQL); more words after it are still an error.
    CHECK_THROWS_MSG(parseSql("SELECT * FROM t extra junk"), "';' or end of statement");
    CHECK_THROWS_MSG(parseSql("SELECT 99999999999999999999 FROM t"), "out of range");  // expressions are allowed in SELECT now
    CHECK_THROWS_MSG(parseSql("SELECT * FROM t WHERE a = 99999999999999999999"), "out of range");
    CHECK(parseSql("   ;  -- only a comment\n").empty());
    CHECK_EQ(parseSql("\xEF\xBB\xBFSHOW TABLES;").size(), 1u);  // UTF-8 BOM from Notepad/PowerShell
}

int main() { return mtest::runAll(); }
