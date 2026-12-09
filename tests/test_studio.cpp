// Tests for the engine pieces behind MiniDB Studio: CSV/JSON import and
// export, the index advisor, and online backup / restore.

#include <filesystem>
#include <random>

#include "engine/advisor.h"
#include "engine/data_io.h"
#include "engine/session.h"
#include "test_framework.h"

using namespace minidb;
namespace fs = std::filesystem;

namespace {

TableSchema peopleSchema() {
    TableSchema t;
    t.name = "people";
    Column id;
    id.name = "id";
    id.type = DataType::Int;
    id.primaryKey = true;
    Column name;
    name.name = "name";
    name.type = DataType::Text;
    Column score;
    score.name = "score";
    score.type = DataType::Double;
    t.columns = {id, name, score};
    return t;
}

QueryLogEntry logged(const std::string& sql, const QueryResult& r) {
    QueryLogEntry e;
    e.sql = sql;
    e.kind = "SELECT";
    e.rowsExamined = r.rowsExamined;
    e.accessPath = r.accessPath;
    return e;
}

}  // namespace

TEST(csv_export_quotes_and_nulls) {
    QueryResult r;
    r.columns = {"id", "name", "score"};
    r.rows = {{Value::Int(1), Value::Text("Asha, \"A\""), Value::Double(2.5)},
              {Value::Int(2), Value::Null(), Value::Null()},
              {Value::Int(3), Value::Text(""), Value::Int(7)}};
    CHECK_EQ(toCsv(r), std::string("id,name,score\r\n1,\"Asha, \"\"A\"\"\",2.5\r\n2,,\r\n3,\"\",7\r\n"));
    const std::string j = toJson(r);
    CHECK(j.find("{\"id\": 1, \"name\": \"Asha, \\\"A\\\"\", \"score\": 2.5}") != std::string::npos);
    CHECK(j.find("{\"id\": 2, \"name\": null, \"score\": null}") != std::string::npos);
}

TEST(csv_import_parses_types_quotes_and_reports_bad_lines) {
    const TableSchema t = peopleSchema();
    ImportData d = parseCsv("\xEF\xBB\xBFName,ID,score\r\n\"Lee, \"\"Jo\"\"\",1,3.5\n\"multi\nline\",2,\n,3,-1\n\n", t);
    CHECK_EQ(d.columns.size(), size_t(3));
    CHECK_EQ(d.columns[0], size_t(1));
    CHECK_EQ(d.columns[1], size_t(0));
    CHECK_EQ(d.rows.size(), size_t(3));
    CHECK_EQ(d.rows[0][0].asText(), std::string("Lee, \"Jo\""));
    CHECK_EQ(d.rows[0][1].asInt(), int64_t(1));
    CHECK(d.rows[1][0].asText() == "multi\nline");
    CHECK(d.rows[1][2].isNull());
    CHECK(d.rows[2][0].isNull());
    CHECK_THROWS_MSG(parseCsv("id,name\nx,y\n", t), "line 2");
    CHECK_THROWS_MSG(parseCsv("id,name\n1\n", t), "1 fields, but the header has 2");
    CHECK_THROWS_MSG(parseCsv("id,nope\n1,2\n", t), "'nope'");
    CHECK_THROWS_MSG(parseCsv("id,id\n1,2\n", t), "twice");
    CHECK_THROWS_MSG(parseCsv("id,name\n1,\"open\n", t), "not closed");
    CHECK_THROWS(parseCsv("", t));

    const std::vector<std::string> sql = insertStatements(t, d, 2);
    CHECK_EQ(sql.size(), size_t(2));
    CHECK(sql[0].find("INSERT INTO people (name, id, score) VALUES ('Lee, \"Jo\"', 1, 3.5)") == 0);
}

TEST(json_import_parses_objects) {
    const TableSchema t = peopleSchema();
    ImportData d = parseJsonRows(R"([{"id": 1, "name": "Aé\"b"}, {"ID": 2, "score": 1e2, "name": null}])", t);
    CHECK_EQ(d.columns.size(), size_t(3));
    CHECK_EQ(d.rows.size(), size_t(2));
    CHECK_EQ(d.rows[0][1].asText(), std::string("A\xC3\xA9\"b"));
    CHECK(d.rows[0][2].isNull());  // missing key
    CHECK(d.rows[1][1].isNull());
    CHECK_EQ(d.rows[1][2].asDouble(), 100.0);
    CHECK_THROWS_MSG(parseJsonRows(R"([{"id": "x"}])", t), "not an INT");
    CHECK_THROWS_MSG(parseJsonRows(R"([{"id": {"a":1}}])", t), "nested");
    CHECK_THROWS(parseJsonRows(R"({"id": 1})", t));
    CHECK_THROWS(parseJsonRows(R"([{"id": 1}] x)", t));
    CHECK(parseJsonRows("[]", t).rows.empty());
}

TEST(export_then_import_round_trips_random_data) {
    std::string dir = mtest::freshDir("studio_roundtrip");
    SessionManager mgr(dir);
    auto s = mgr.session("t");
    s->execute("CREATE TABLE people (id INT PRIMARY KEY, name TEXT, score DOUBLE)");
    s->execute("CREATE TABLE copy (id INT PRIMARY KEY, name TEXT, score DOUBLE)");
    std::mt19937 rng(7);
    const std::string alphabet = "ab ,\"'\n\\x";
    std::string ins = "INSERT INTO people VALUES ";
    for (int i = 0; i < 200; ++i) {
        std::string name;
        const int len = static_cast<int>(rng() % 6);
        for (int k = 0; k < len; ++k) name += alphabet[rng() % alphabet.size()];
        std::string lit = "'";
        for (char c : name) lit += c == '\'' ? std::string("''") : std::string(1, c);
        lit += "'";
        if (rng() % 7 == 0) lit = "NULL";
        ins += (i ? ", (" : "(") + std::to_string(i) + ", " + lit + ", " +
               (rng() % 5 == 0 ? std::string("NULL") : std::to_string(static_cast<int>(rng() % 1000)) + ".25") + ")";
    }
    s->execute(ins);
    const QueryResult original = s->execute("SELECT * FROM people ORDER BY id");

    TableSchema schema;
    s->withDatabase([&](Database& db) { schema = db.catalog().tables.at("copy"); });
    for (int format = 0; format < 2; ++format) {
        s->execute("DELETE FROM copy");
        const ImportData d =
            format == 0 ? parseCsv(toCsv(original), schema) : parseJsonRows(toJson(original), schema);
        for (const std::string& sql : insertStatements(schema, d, 37)) s->execute(sql);
        const QueryResult back = s->execute("SELECT * FROM copy ORDER BY id");
        CHECK_EQ(back.rows.size(), original.rows.size());
        bool same = true;
        for (size_t i = 0; i < back.rows.size(); ++i)
            for (size_t c = 0; c < 3; ++c) same = same && back.rows[i][c] == original.rows[i][c];
        CHECK(same);
    }
}

TEST(index_advisor_suggests_columns_of_scanned_tables) {
    std::string dir = mtest::freshDir("studio_advisor");
    Database db(dir);
    db.execute("CREATE TABLE orders (id INT PRIMARY KEY, customer INT, amount INT)");
    db.execute("CREATE TABLE customers (id INT PRIMARY KEY, city TEXT)");
    std::string ins = "INSERT INTO orders VALUES ";
    for (int i = 0; i < 300; ++i) ins += (i ? ",(" : "(") + std::to_string(i) + "," + std::to_string(i % 40) + "," + std::to_string(i * 3) + ")";
    db.execute(ins);
    ins = "INSERT INTO customers VALUES ";
    for (int i = 0; i < 60; ++i) ins += (i ? ",(" : "(") + std::to_string(i) + ",'c" + std::to_string(i % 5) + "')";
    db.execute(ins);

    std::vector<QueryLogEntry> log;
    for (const std::string sql : {"SELECT * FROM orders WHERE amount > 500", "SELECT * FROM orders WHERE amount = 9",
                                  "SELECT * FROM orders WHERE id = 5", "SELECT * FROM customers WHERE city = 'c1'"})
        log.push_back(logged(sql, db.execute(sql)));

    std::vector<IndexRecommendation> recs = recommendIndexes(db, log);
    CHECK(!recs.empty());
    CHECK_EQ(recs[0].table, std::string("orders"));
    CHECK_EQ(recs[0].column, std::string("amount"));
    CHECK_EQ(recs[0].queries, 2);
    CHECK(recs[0].sql.find("CREATE INDEX") == 0);
    for (const auto& r : recs) CHECK(!(r.table == "orders" && r.column == "id"));  // already the primary key

    // After creating the index the same workload needs nothing new.
    db.execute(recs[0].sql);
    log.clear();
    for (const std::string sql : {"SELECT * FROM orders WHERE amount > 500", "SELECT * FROM orders WHERE amount = 9"})
        log.push_back(logged(sql, db.execute(sql)));
    for (const auto& r : recommendIndexes(db, log)) CHECK(!(r.table == "orders" && r.column == "amount"));
}

TEST(backup_and_restore_into_a_new_database) {
    std::string dir = mtest::freshDir("studio_backup");
    SessionManager mgr(dir);
    auto s = mgr.session("a");
    s->execute("CREATE DATABASE shop");
    s->use("shop");
    s->execute("CREATE TABLE items (id INT PRIMARY KEY, name TEXT)");
    s->execute("CREATE INDEX ix_name ON items (name)");
    s->execute("INSERT INTO items VALUES (1,'pen'),(2,'ink')");

    const BackupInfo b = mgr.backup("shop");
    CHECK(b.files >= 3);
    CHECK(b.name.rfind("shop-", 0) == 0);
    s->execute("DELETE FROM items WHERE id = 1");  // changes after the backup are not in it

    // A writing transaction delays the backup; it then contains only committed data.
    auto other = mgr.session("b");
    other->use("shop");
    other->execute("BEGIN");
    other->execute("INSERT INTO items VALUES (9,'uncommitted')");
    mgr.setLockTimeout(std::chrono::milliseconds(200));
    CHECK_THROWS(mgr.backup("shop"));
    other->execute("ROLLBACK");

    const std::vector<BackupInfo> list = mgr.backups();
    CHECK_EQ(list.size(), size_t(1));
    CHECK_EQ(list[0].database, std::string("shop"));
    CHECK(!mgr.hasDatabase(".backups"));
    CHECK(mgr.databaseNames().size() == 2);  // main, shop

    const QueryResult r = mgr.restore(b.name, "shop_copy");
    CHECK(r.message.find("shop_copy") != std::string::npos);
    s->use("shop_copy");
    const QueryResult rows = s->execute("SELECT id, name FROM items ORDER BY id");
    CHECK_EQ(rows.rows.size(), size_t(2));
    CHECK(s->execute("SELECT * FROM items WHERE name = 'ink'").accessPath.find("ix_name") != std::string::npos);

    CHECK_THROWS_MSG(mgr.restore(b.name, "shop"), "already exists");
    CHECK_THROWS_MSG(mgr.restore(b.name, "main"), "new database name");
    CHECK_THROWS_MSG(mgr.restore("../x", "y"), "Invalid backup");
    CHECK_THROWS_MSG(mgr.restore("nope", "y"), "does not exist");
    CHECK_THROWS(mgr.backup("missing"));

    // Main can be backed up too (only its own files, not other databases).
    s->use("main");
    s->execute("CREATE TABLE t (id INT)");
    const BackupInfo m = mgr.backup("main");
    mgr.restore(m.name, "main_copy");
    s->use("main_copy");
    CHECK_EQ(s->execute("SHOW TABLES").rows.size(), size_t(1));
}

int main() { return mtest::runAll(); }
