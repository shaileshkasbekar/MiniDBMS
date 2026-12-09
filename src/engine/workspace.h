#pragma once

#include <memory>
#include <string>
#include <vector>

#include "engine/database.h"
#include "sql/ast.h"

namespace minidb {

// A workspace is a root folder that can hold several databases (like a MySQL
// data directory):
//
//   data/                 database "main" (the root folder itself)
//     catalog.dat, *.tbl, *.idx
//     college/            database "college"  (CREATE DATABASE college)
//       .minidb_database  marker file
//       catalog.dat, *.tbl, *.idx
//
// It handles CREATE DATABASE, DROP DATABASE, USE and SHOW DATABASES itself and
// passes every other statement to the currently selected Database.
class Workspace {
public:
    static constexpr const char* kMainDatabase = "main";
    // File in the root folder that remembers the selected database between
    // runs (only when rememberSelection is enabled, i.e. for the web server).
    static constexpr const char* kSelectionFile = ".minidb_selected";

    // Opens "main". With rememberSelection = true, the database selected in
    // the previous run is reopened instead, after validating that its name is
    // legal, it still exists and no other program has it open; otherwise it
    // falls back to "main" and startupNote() explains why.
    explicit Workspace(const std::string& rootDir, bool rememberSelection = false);

    QueryResult execute(const std::string& sql);  // exactly one statement
    std::vector<QueryResult> executeScript(const std::string& sql);
    QueryResult executeStatement(Statement& stmt);

    // Switches to `name` (validated like USE). Throws DbError on failure and
    // keeps the previous database open.
    void use(const std::string& name);
    bool hasDatabase(const std::string& name) const;
    static bool isValidName(const std::string& name);  // lower-case SQL identifier

    Database& current() { return *db_; }
    const std::string& currentName() const { return currentName_; }
    const std::string& rootDir() const { return root_; }
    const std::string& startupNote() const { return startupNote_; }
    std::vector<std::string> databaseNames() const;  // "main" first, then alphabetical

    // Folder operations shared with SessionManager (multi-session server).
    static std::string databasePath(const std::string& root, const std::string& name);
    static bool databaseExists(const std::string& root, const std::string& name);
    static std::vector<std::string> listDatabases(const std::string& root);
    static QueryResult createDatabaseFolder(const std::string& root, const CreateDatabaseStmt& s);
    // Throws a helpful DbError if `name` cannot be opened with USE.
    static void checkUsable(const std::string& root, const std::string& name);
    // Renames the folder away, then deletes it. Throws (and changes nothing)
    // if the folder is in use.
    static void removeDatabaseFolder(const std::string& root, const std::string& name);
    static void cleanupDroppedFolders(const std::string& root);

private:
    void saveSelection();
    QueryResult createDatabase(const CreateDatabaseStmt& s);
    QueryResult dropDatabase(const DropDatabaseStmt& s);
    QueryResult useDatabase(const UseDatabaseStmt& s);
    QueryResult showDatabases();

    std::string pathFor(const std::string& name) const;
    bool exists(const std::string& name) const;

    std::string root_;
    std::string currentName_;
    bool rememberSelection_ = false;
    std::string startupNote_;
    std::unique_ptr<Database> db_;
};

}  // namespace minidb
