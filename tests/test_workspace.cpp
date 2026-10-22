// Tests for multiple databases: CREATE DATABASE, USE, SHOW DATABASES, DROP DATABASE.

#include <filesystem>
#include <fstream>

#include "engine/workspace.h"
#include "test_framework.h"

using namespace minidb;
namespace fs = std::filesystem;

namespace {

// Returns the single value of a query (copied, so no reference to a temporary).
Value scalar(Workspace& ws, const std::string& sql) { return ws.execute(sql).rows.at(0).at(0); }

std::vector<std::string> column0(const QueryResult& r) {
    std::vector<std::string> out;
    for (const Row& row : r.rows) out.push_back(row[0].toString());
    return out;
}

}  // namespace

TEST(starts_in_main_and_lists_databases) {
    std::string root = mtest::freshDir("ws_basic");
    Workspace ws(root);
    CHECK_EQ(ws.currentName(), std::string("main"));
    QueryResult r = ws.execute("SHOW DATABASES");
    CHECK(r.columns == std::vector<std::string>({"database", "current", "folder"}));
    CHECK(column0(r) == std::vector<std::string>({"main"}));
    CHECK_EQ(r.rows[0][1], Value::Text("*"));
}

TEST(create_use_and_isolation) {
    std::string root = mtest::freshDir("ws_isolation");
    Workspace ws(root);
    ws.executeScript("CREATE TABLE t (a INT); INSERT INTO t VALUES (1);");  // in main

    QueryResult r = ws.execute("CREATE DATABASE college");
    CHECK(r.message.find("created") != std::string::npos);
    CHECK(fs::is_directory(fs::path(root) / "college"));
    CHECK_THROWS_MSG(ws.execute("CREATE DATABASE college"), "already exists");
    ws.execute("CREATE DATABASE IF NOT EXISTS college");  // no error
    CHECK_THROWS_MSG(ws.execute("CREATE DATABASE main"), "already exists");

    ws.execute("USE college");
    CHECK_EQ(ws.currentName(), std::string("college"));
    CHECK(ws.execute("SHOW TABLES").rows.empty());  // a fresh, separate database
    ws.executeScript("CREATE TABLE t (a INT, b TEXT); INSERT INTO t VALUES (7, 'x'), (8, 'y');");
    CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM t"), Value::Int(2));

    ws.execute("USE main");
    QueryResult mainT = ws.execute("SELECT * FROM t");
    CHECK_EQ(mainT.columns.size(), 1u);  // main's table t is untouched
    CHECK_EQ(mainT.rows.size(), 1u);

    CHECK_THROWS_MSG(ws.execute("USE nowhere"), "does not exist");
    CHECK_EQ(ws.currentName(), std::string("main"));  // a failed USE keeps the current database

    QueryResult dbs = ws.execute("SHOW DATABASES");
    CHECK(column0(dbs) == std::vector<std::string>({"main", "college"}));
    CHECK_EQ(dbs.rows[0][1], Value::Text("*"));
}

TEST(use_inside_a_script_switches_following_statements) {
    Workspace ws(mtest::freshDir("ws_script"));
    auto results = ws.executeScript(
        "CREATE DATABASE shop; USE shop; CREATE TABLE items (id INT PRIMARY KEY); "
        "INSERT INTO items VALUES (1), (2), (3); SELECT COUNT(*) FROM items;");
    CHECK_EQ(results.size(), 5u);
    CHECK_EQ(results[4].rows[0][0], Value::Int(3));
    CHECK_EQ(ws.currentName(), std::string("shop"));
}

TEST(databases_persist_across_restart) {
    std::string root = mtest::freshDir("ws_persist");
    {
        Workspace ws(root);
        ws.executeScript("CREATE DATABASE hr; USE hr; CREATE TABLE emp (id INT PRIMARY KEY, name TEXT);"
                         "INSERT INTO emp VALUES (1, 'Asha');");
    }
    Workspace ws(root);
    CHECK_EQ(ws.currentName(), std::string("main"));  // every session starts in main
    CHECK(ws.databaseNames() == std::vector<std::string>({"main", "hr"}));
    ws.execute("USE hr");
    CHECK_EQ(scalar(ws, "SELECT name FROM emp WHERE id = 1"), Value::Text("Asha"));
}

TEST(drop_database) {
    std::string root = mtest::freshDir("ws_drop");
    Workspace ws(root);
    ws.executeScript("CREATE DATABASE a; CREATE DATABASE b; USE b; CREATE TABLE t (x INT);");
    CHECK_THROWS_MSG(ws.execute("DROP DATABASE main"), "cannot be dropped");
    CHECK_THROWS_MSG(ws.execute("DROP DATABASE zzz"), "does not exist");
    ws.execute("DROP DATABASE IF EXISTS zzz");  // no error

    ws.execute("DROP DATABASE a");
    CHECK(!fs::exists(fs::path(root) / "a"));
    CHECK_EQ(ws.currentName(), std::string("b"));

    QueryResult r = ws.execute("DROP DATABASE b");  // dropping the current one returns to main
    CHECK(r.message.find("Now using 'main'") != std::string::npos);
    CHECK_EQ(ws.currentName(), std::string("main"));
    CHECK(!fs::exists(fs::path(root) / "b"));
    CHECK(ws.databaseNames() == std::vector<std::string>({"main"}));
}

TEST(drop_refused_while_another_program_uses_it) {
    std::string root = mtest::freshDir("ws_drop_locked");
    Workspace ws(root);
    ws.execute("CREATE DATABASE busy");
    {
        Database other((fs::path(root) / "busy").string());  // e.g. a second shell or server
        CHECK_THROWS_MSG(ws.execute("DROP DATABASE busy"), "already open in another MiniDB program");
        CHECK_THROWS_MSG(ws.execute("USE busy"), "already open in another MiniDB program");
    }
    ws.execute("DROP DATABASE busy");
    CHECK(!fs::exists(fs::path(root) / "busy"));
}

TEST(non_database_folders_are_ignored_and_never_touched) {
    std::string root = mtest::freshDir("ws_ignore");
    const fs::path folder = fs::path(root) / "random_folder";
    fs::create_directories(folder);
    std::ofstream(folder / "notes.txt") << "someone's file";
    fs::create_directories(fs::path(root) / ".hidden");
    std::ofstream(fs::path(root) / ".hidden" / ".minidb_database") << "x";  // hidden names are never databases
    Workspace ws(root);
    CHECK(ws.databaseNames() == std::vector<std::string>({"main"}));
    CHECK_THROWS_MSG(ws.execute("USE random_folder"), "does not exist");
    CHECK_THROWS_MSG(ws.execute("CREATE DATABASE random_folder"), "non-empty file or folder");
    CHECK(fs::exists(folder / "notes.txt"));          // the user's file is untouched
    CHECK(!fs::exists(folder / ".minidb_database"));  // and the folder was not converted
}

// ---------------------------------------------------------------------------
// Regression tests for the bugs "USE fails after CREATE DATABASE" and
// "databases disappear after a restart".
// ---------------------------------------------------------------------------

// Root cause 1: a DROP DATABASE whose folder delete failed left an empty
// folder behind. It was invisible, USE said "does not exist", and CREATE said
// "a folder with that name exists". CREATE now takes over an empty folder.
TEST(create_database_reuses_an_empty_leftover_folder) {
    std::string root = mtest::freshDir("ws_empty_leftover");
    fs::create_directories(fs::path(root) / "db");  // like the leftover data\db
    Workspace ws(root);
    CHECK(ws.databaseNames() == std::vector<std::string>({"main"}));
    CHECK_THROWS_MSG(ws.execute("USE db"), "is empty");
    QueryResult r = ws.execute("CREATE DATABASE db");
    CHECK(r.message.find("existing empty folder") != std::string::npos);
    ws.executeScript("USE db; CREATE TABLE t (id INT PRIMARY KEY); INSERT INTO t VALUES (1);");
    CHECK_EQ(ws.currentName(), std::string("db"));
    CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM t"), Value::Int(1));
    CHECK(ws.databaseNames() == std::vector<std::string>({"main", "db"}));
}

#ifdef _WIN32
// Root cause 1 (prevention): when another program uses a file in the
// database folder, DROP must fail WITHOUT deleting anything. Previously the
// files were deleted first and only the folder removal failed.
TEST(drop_is_all_or_nothing_when_the_folder_is_in_use) {
    std::string root = mtest::freshDir("ws_drop_in_use");
    Workspace ws(root);
    ws.executeScript("CREATE DATABASE college; USE college; CREATE TABLE s (id INT PRIMARY KEY, name TEXT);"
                     "INSERT INTO s VALUES (1, 'Asha'), (2, 'Ravi'); USE main;");
    const fs::path dir = fs::path(root) / "college";
    {
        std::ifstream holder(dir / "s.tbl", std::ios::binary);  // e.g. an editor or antivirus has it open
        CHECK(holder.is_open());
        CHECK_THROWS_MSG(ws.execute("DROP DATABASE college"), "Nothing was deleted");
        CHECK(fs::exists(dir / "s.tbl") && fs::exists(dir / "catalog.dat") && fs::exists(dir / ".minidb_database"));
        CHECK(ws.databaseNames() == std::vector<std::string>({"main", "college"}));

        ws.execute("USE college");  // dropping the CURRENT database while in use also keeps it
        CHECK_THROWS_MSG(ws.execute("DROP DATABASE college"), "Nothing was deleted");
        CHECK_EQ(ws.currentName(), std::string("college"));
        CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM s"), Value::Int(2));
    }
    ws.execute("DROP DATABASE college");  // works once nothing holds the folder
    CHECK(!fs::exists(dir));
    CHECK_EQ(ws.currentName(), std::string("main"));
    ws.execute("CREATE DATABASE college");  // and the name is immediately reusable
    CHECK(ws.execute("USE college").message.find("college") != std::string::npos);
}
#endif

TEST(leftover_dropped_folders_are_cleaned_up_on_startup) {
    std::string root = mtest::freshDir("ws_trash");
    const fs::path trash = fs::path(root) / ".dropped-old-0";
    fs::create_directories(trash);
    std::ofstream(trash / ".minidb_database") << "x";
    std::ofstream(trash / "catalog.dat") << "MINIDB_CATALOG 1\n";
    Workspace ws(root);
    CHECK(!fs::exists(trash));
    CHECK(ws.databaseNames() == std::vector<std::string>({"main"}));
}

// Isolation: two databases with identically named tables must never share data.
TEST(same_table_name_in_two_databases_is_fully_isolated) {
    std::string root = mtest::freshDir("ws_isolation_crud");
    Workspace ws(root);
    ws.executeScript(
        "CREATE DATABASE college; CREATE DATABASE school;"
        "USE college; CREATE TABLE students (id INT PRIMARY KEY, name TEXT, marks INT);"
        "INSERT INTO students VALUES (1, 'Asha', 80), (2, 'Ravi', 70), (3, 'Meera', 90);"
        "USE school; CREATE TABLE students (id INT PRIMARY KEY, name TEXT, marks INT);"
        "INSERT INTO students VALUES (1, 'Kabir', 55);");

    // SELECT sees only the current database.
    CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM students"), Value::Int(1));
    CHECK_EQ(scalar(ws, "SELECT name FROM students WHERE id = 1"), Value::Text("Kabir"));
    // UPDATE and DELETE in school do not touch college.
    ws.executeScript("UPDATE students SET marks = 99 WHERE id = 1; DELETE FROM students WHERE id = 1;"
                     "INSERT INTO students VALUES (2, 'Diya', 65);");
    ws.execute("USE college");
    CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM students"), Value::Int(3));
    CHECK_EQ(scalar(ws, "SELECT name FROM students WHERE id = 1"), Value::Text("Asha"));
    CHECK_EQ(scalar(ws, "SELECT marks FROM students WHERE id = 1"), Value::Int(80));
    CHECK_EQ(scalar(ws, "SELECT name FROM students WHERE id = 2"), Value::Text("Ravi"));
    // The same primary-key value may exist in both databases (separate indexes).
    ws.executeScript("UPDATE students SET marks = marks + 5 WHERE id = 2; DELETE FROM students WHERE id = 3;");
    ws.execute("USE school");
    CHECK_EQ(scalar(ws, "SELECT name FROM students WHERE id = 2"), Value::Text("Diya"));
    CHECK_EQ(scalar(ws, "SELECT marks FROM students WHERE id = 2"), Value::Int(65));
    // 'main' has no students table at all.
    ws.execute("USE main");
    CHECK_THROWS_MSG(ws.execute("SELECT * FROM students"), "does not exist");
    // Each database has its own files.
    CHECK(fs::exists(fs::path(root) / "college" / "students.tbl"));
    CHECK(fs::exists(fs::path(root) / "school" / "students.tbl"));
    CHECK(!fs::exists(fs::path(root) / "students.tbl"));
}

// Persistence: shut the engine down and reopen it; databases, schemas,
// records and indexes must all still be there.
TEST(databases_schemas_and_records_survive_a_restart) {
    std::string root = mtest::freshDir("ws_restart");
    {
        Workspace ws(root);
        ws.executeScript(
            "CREATE TABLE settings (k INT PRIMARY KEY, v TEXT); INSERT INTO settings VALUES (1, 'main-data');"
            "CREATE DATABASE college; USE college;"
            "CREATE TABLE students (id INT PRIMARY KEY, name TEXT NOT NULL, cgpa DOUBLE);"
            "CREATE INDEX idx_students_id ON students (id);"
            "INSERT INTO students VALUES (101, 'Aarav', 8.7), (102, 'Diya', 9.1);"
            "UPDATE students SET cgpa = 9.5 WHERE id = 102; DELETE FROM students WHERE id = 101;"
            "INSERT INTO students VALUES (103, 'Kabir', NULL);"
            "CREATE DATABASE empty_db;");
    }  // engine shut down: every file closed
    Workspace ws(root);
    CHECK(ws.databaseNames() == std::vector<std::string>({"main", "college", "empty_db"}));
    CHECK_EQ(scalar(ws, "SELECT v FROM settings WHERE k = 1"), Value::Text("main-data"));
    ws.execute("USE college");
    QueryResult desc = ws.execute("DESCRIBE students");
    CHECK_EQ(desc.rows.size(), 3u);
    CHECK_EQ(desc.rows[0][3], Value::Text("PRI"));
    CHECK_EQ(desc.rows[1][2], Value::Text("NO"));  // NOT NULL kept
    QueryResult rows = ws.execute("SELECT id, name, cgpa FROM students ORDER BY id");
    CHECK_EQ(rows.rows.size(), 2u);
    CHECK_EQ(rows.rows[0][1], Value::Text("Diya"));
    CHECK_EQ(rows.rows[0][2], Value::Double(9.5));
    CHECK(rows.rows[1][2].isNull());
    CHECK(ws.execute("SELECT name FROM students WHERE id = 103").accessPath.find("INDEX") != std::string::npos);
    CHECK_THROWS_MSG(ws.execute("INSERT INTO students VALUES (102, 'Dup', 1.0)"), "Duplicate");
    ws.execute("USE empty_db");  // a database without tables also survives
    CHECK(ws.execute("SHOW TABLES").rows.empty());
}

// ---------------------------------------------------------------------------
// Remembered selection (used by the web server): the server is the single
// source of truth for the active database, and it survives restarts.
// ---------------------------------------------------------------------------

namespace {

std::string savedSelection(const std::string& root) {
    std::ifstream in(fs::path(root) / Workspace::kSelectionFile);
    std::string s;
    std::getline(in, s);
    return s;
}

void writeSelection(const std::string& root, const std::string& name) {
    std::ofstream(fs::path(root) / Workspace::kSelectionFile) << name << "\n";
}

}  // namespace

TEST(server_restart_resumes_the_selected_database) {
    std::string root = mtest::freshDir("ws_remember");
    {
        Workspace server(root, true);
        server.executeScript("CREATE DATABASE college; USE college; CREATE TABLE s (id INT PRIMARY KEY, name TEXT);"
                             "INSERT INTO s VALUES (1, 'Asha');");
        CHECK_EQ(savedSelection(root), std::string("college"));
    }  // server stopped
    {
        Workspace server(root, true);  // server restarted
        CHECK_EQ(server.currentName(), std::string("college"));
        CHECK(server.startupNote().find("Restored") != std::string::npos);
        CHECK_EQ(scalar(server, "SELECT name FROM s WHERE id = 1"), Value::Text("Asha"));  // queries hit college
    }
    {
        Workspace shell(root);  // the CLI does not use or change the remembered selection
        CHECK_EQ(shell.currentName(), std::string("main"));
        shell.execute("USE college");
        shell.execute("USE main");
    }
    CHECK_EQ(savedSelection(root), std::string("college"));
    Workspace server(root, true);
    CHECK_EQ(server.currentName(), std::string("college"));
}

TEST(remembered_selection_is_validated_before_use) {
    std::string root = mtest::freshDir("ws_remember_validate");
    { Workspace(root).execute("CREATE DATABASE college"); }

    writeSelection(root, "gone");  // database deleted since the last run
    {
        Workspace server(root, true);
        CHECK_EQ(server.currentName(), std::string("main"));
        CHECK(server.startupNote().find("no longer exists") != std::string::npos);
    }
    CHECK_EQ(savedSelection(root), std::string("main"));  // stale choice cleaned up

    writeSelection(root, "../outside");  // tampered file must never escape the data folder
    {
        Workspace server(root, true);
        CHECK_EQ(server.currentName(), std::string("main"));
        CHECK(server.startupNote().find("invalid") != std::string::npos);
    }

    writeSelection(root, "college");
    {
        Database shellHoldsIt((fs::path(root) / "college").string());  // e.g. the shell is using college
        Workspace server(root, true);
        CHECK_EQ(server.currentName(), std::string("main"));
        CHECK(server.startupNote().find("Could not reopen") != std::string::npos);
    }
    CHECK_EQ(savedSelection(root), std::string("college"));  // kept for the next start
    Workspace server(root, true);
    CHECK_EQ(server.currentName(), std::string("college"));
}

TEST(dropping_the_selected_database_resets_the_remembered_selection) {
    std::string root = mtest::freshDir("ws_remember_drop");
    {
        Workspace server(root, true);
        server.executeScript("CREATE DATABASE tmp; USE tmp; DROP DATABASE tmp;");
        CHECK_EQ(server.currentName(), std::string("main"));
    }
    CHECK_EQ(savedSelection(root), std::string("main"));
    Workspace server(root, true);
    CHECK_EQ(server.currentName(), std::string("main"));
    CHECK(server.startupNote().empty());
}

TEST(use_validates_the_database_name) {
    Workspace ws(mtest::freshDir("ws_use_validate"));
    ws.execute("CREATE DATABASE college");
    CHECK_THROWS_MSG(ws.use("../college"), "Invalid database name");
    CHECK_THROWS_MSG(ws.use(""), "Invalid database name");
    CHECK_THROWS_MSG(ws.use("College"), "Invalid database name");  // the API lower-cases names first
    CHECK_THROWS_MSG(ws.use("nope"), "does not exist");
    CHECK_EQ(ws.currentName(), std::string("main"));  // every failed switch keeps the current database
    ws.use("college");
    CHECK_EQ(ws.currentName(), std::string("college"));
    CHECK(!ws.hasDatabase("..") && !ws.hasDatabase("nope") && ws.hasDatabase("main") && ws.hasDatabase("college"));
}

int main() { return mtest::runAll(); }
