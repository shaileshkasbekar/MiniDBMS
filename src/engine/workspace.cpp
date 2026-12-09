#include "engine/workspace.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>

#include "sql/parser.h"
#include "storage/dir_lock.h"

namespace fs = std::filesystem;

namespace minidb {

namespace {

constexpr const char* kMarkerFile = ".minidb_database";
// DROP DATABASE first renames the folder to this prefix, then deletes it.
constexpr const char* kTrashPrefix = ".dropped-";

// A sub-folder counts as a database if it has our marker or a catalog.
// Hidden names (starting with '.') are never databases; database names are
// SQL identifiers, which cannot start with '.'.
bool isDatabaseFolder(const fs::path& p) {
    std::error_code ec;
    const std::string name = p.filename().string();
    return !name.empty() && name[0] != '.' && fs::is_directory(p, ec) &&
           (fs::exists(p / kMarkerFile, ec) || fs::exists(p / "catalog.dat", ec));
}

bool isEmptyDirectory(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec) && fs::is_empty(p, ec) && !ec;
}

}  // namespace

Workspace::Workspace(const std::string& rootDir, bool rememberSelection)
    : root_(rootDir), currentName_(kMainDatabase), rememberSelection_(rememberSelection) {
    db_ = std::make_unique<Database>(root_);
    cleanupDroppedFolders(root_);

    if (!rememberSelection_) return;
    std::string saved;
    {
        std::ifstream in(fs::path(root_) / kSelectionFile);
        if (!in || !std::getline(in, saved)) return;  // nothing saved yet: start in main
    }
    saved.erase(saved.find_last_not_of(" \t\r\n") + 1);
    if (saved.empty() || saved == kMainDatabase) return;
    if (!isValidName(saved)) {
        startupNote_ = "Ignored an invalid saved database name; using 'main'.";
        saveSelection();
        return;
    }
    if (!exists(saved)) {
        startupNote_ = "The previously selected database '" + saved + "' no longer exists; using 'main'.";
        saveSelection();
        return;
    }
    try {
        use(saved);
        startupNote_ = "Restored the previously selected database '" + saved + "'.";
    } catch (const std::exception& e) {
        // e.g. the shell has it open right now. Keep the saved choice for next time.
        startupNote_ = "Could not reopen the previously selected database '" + saved + "' (" + e.what() +
                       "); using 'main'.";
    }
}

bool Workspace::isValidName(const std::string& name) {
    if (name.empty() || name.size() > 64) return false;
    if (!(std::islower(static_cast<unsigned char>(name[0])) || name[0] == '_')) return false;
    for (char c : name)
        if (!(std::islower(static_cast<unsigned char>(c)) || std::isdigit(static_cast<unsigned char>(c)) || c == '_'))
            return false;
    return true;
}

void Workspace::saveSelection() {
    if (!rememberSelection_) return;
    const fs::path file = fs::path(root_) / kSelectionFile;
    const fs::path tmp = fs::path(root_) / (std::string(kSelectionFile) + ".tmp");
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << currentName_ << "\n";
        if (!out) return;  // not fatal: the selection just won't survive a restart
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(file, ec);
        fs::rename(tmp, file, ec);
    }
}

void Workspace::use(const std::string& name) {
    UseDatabaseStmt s;
    s.name = name;
    useDatabase(s);
}

bool Workspace::hasDatabase(const std::string& name) const { return exists(name); }

std::string Workspace::databasePath(const std::string& root, const std::string& name) {
    return name == kMainDatabase ? root : (fs::path(root) / name).string();
}

bool Workspace::databaseExists(const std::string& root, const std::string& name) {
    // Only valid identifiers can name a database, so a name can never point
    // outside the data folder (e.g. "../x").
    return name == kMainDatabase || (isValidName(name) && isDatabaseFolder(fs::path(root) / name));
}

std::vector<std::string> Workspace::listDatabases(const std::string& root) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root, ec))
        if (isDatabaseFolder(entry.path())) names.push_back(entry.path().filename().string());
    std::sort(names.begin(), names.end());
    names.insert(names.begin(), kMainDatabase);
    return names;
}

void Workspace::cleanupDroppedFolders(const std::string& root) {
    // Finish deleting databases whose DROP was interrupted after the rename
    // (e.g. a file inside was still open). Failures are retried next start.
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(kTrashPrefix, 0) == 0) {
            std::error_code rm;
            fs::remove_all(entry.path(), rm);
        }
    }
}

std::string Workspace::pathFor(const std::string& name) const { return databasePath(root_, name); }
bool Workspace::exists(const std::string& name) const { return databaseExists(root_, name); }
std::vector<std::string> Workspace::databaseNames() const { return listDatabases(root_); }

QueryResult Workspace::execute(const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    if (stmts.empty()) throw DbError("Empty query");
    if (stmts.size() > 1) throw DbError("execute() expects one statement; use executeScript() for several");
    return executeStatement(stmts[0]);
}

std::vector<QueryResult> Workspace::executeScript(const std::string& sql) {
    std::vector<Statement> stmts = parseSql(sql);
    std::vector<QueryResult> results;
    for (Statement& s : stmts) results.push_back(executeStatement(s));
    return results;
}

QueryResult Workspace::executeStatement(Statement& stmt) {
    const bool databaseLevel = std::holds_alternative<CreateDatabaseStmt>(stmt) ||
                               std::holds_alternative<DropDatabaseStmt>(stmt) ||
                               std::holds_alternative<UseDatabaseStmt>(stmt);
    if (databaseLevel && db_->inTransaction())
        throw DbError(statementKind(stmt) + " is not allowed while transaction " +
                      std::to_string(db_->transactionId()) + " is active; COMMIT or ROLLBACK first");
    if (auto* s = std::get_if<CreateDatabaseStmt>(&stmt)) return createDatabase(*s);
    if (auto* s = std::get_if<DropDatabaseStmt>(&stmt)) return dropDatabase(*s);
    if (auto* s = std::get_if<UseDatabaseStmt>(&stmt)) return useDatabase(*s);
    if (std::holds_alternative<ShowDatabasesStmt>(stmt)) return showDatabases();
    return db_->executeStatement(stmt);
}

QueryResult Workspace::createDatabaseFolder(const std::string& root, const CreateDatabaseStmt& s) {
    QueryResult r;
    if (databaseExists(root, s.name)) {
        if (s.ifNotExists) {
            r.message = "Database '" + s.name + "' already exists (skipped).";
            return r;
        }
        throw DbError("Database '" + s.name + "' already exists");
    }
    const fs::path dir = databasePath(root, s.name);
    std::error_code ec;
    const bool reuseEmptyFolder = isEmptyDirectory(dir);
    if (!reuseEmptyFolder) {
        // A non-empty folder that is not a database may hold someone's files: never touch it.
        if (fs::exists(dir, ec))
            throw DbError("Cannot create database '" + s.name + "': a non-empty file or folder named '" + s.name +
                          "' already exists in the data folder");
        if (!fs::create_directory(dir, ec)) throw DbError("Cannot create folder for database '" + s.name + "'");
    }
    {
        std::ofstream marker(dir / kMarkerFile);
        marker << "MiniDB database\n";
        if (!marker) throw DbError("Cannot write to the folder of database '" + s.name + "'");
    }
    r.message = "Database '" + s.name + "' created" +
                std::string(reuseEmptyFolder ? " (in the existing empty folder)" : "") +
                ". Switch to it with: USE " + s.name + ";";
    return r;
}

QueryResult Workspace::createDatabase(const CreateDatabaseStmt& s) { return createDatabaseFolder(root_, s); }

void Workspace::removeDatabaseFolder(const std::string& root, const std::string& name) {
    const fs::path dir = databasePath(root, name);
    // Step 1: rename the folder away. On Windows this fails (and changes
    // nothing) if any program still uses the folder, so a DROP either removes
    // the database completely or leaves it fully intact.
    fs::path trash;
    std::error_code ec;
    for (int i = 0; i < 1000; ++i) {
        trash = fs::path(root) / (std::string(kTrashPrefix) + name + "-" + std::to_string(i));
        if (!fs::exists(trash, ec)) break;
    }
    fs::rename(dir, trash, ec);
    if (ec)
        throw DbError("Cannot drop database '" + name + "': its folder is in use by another program (" +
                      ec.message() + "). Close any terminal, Explorer window or editor that has it open and try again. "
                      "Nothing was deleted.");
    // Step 2: delete the renamed folder. If that fails, the database is
    // already gone from SHOW DATABASES; the leftover is removed on next start.
    fs::remove_all(trash, ec);
}

QueryResult Workspace::dropDatabase(const DropDatabaseStmt& s) {
    QueryResult r;
    if (s.name == kMainDatabase) throw DbError("The default database 'main' cannot be dropped");
    if (!exists(s.name)) {
        if (s.ifExists) {
            r.message = "Database '" + s.name + "' does not exist (skipped).";
            return r;
        }
        throw DbError("Database '" + s.name + "' does not exist");
    }
    const fs::path dir = pathFor(s.name);
    const bool wasCurrent = currentName_ == s.name;
    if (wasCurrent) {
        // Close it and fall back to main, like MySQL leaves you with no
        // database selected; we always keep one open.
        db_ = std::make_unique<Database>(pathFor(kMainDatabase));
        currentName_ = kMainDatabase;
    } else {
        DirectoryLock probe(dir.string());  // throws if another MiniDB program has it open
    }

    try {
        removeDatabaseFolder(root_, s.name);
    } catch (const DbError&) {
        if (wasCurrent) {  // restore the previous state
            try {
                db_ = std::make_unique<Database>(dir.string());
                currentName_ = s.name;
            } catch (const std::exception&) {
            }
        }
        throw;
    }
    if (wasCurrent) saveSelection();
    r.message = "Database '" + s.name + "' dropped." + (wasCurrent ? " Now using 'main'." : "");
    return r;
}

void Workspace::checkUsable(const std::string& root, const std::string& name) {
    if (!isValidName(name))
        throw DbError("Invalid database name '" + name + "' (use letters, digits and _, starting with a letter)");
    if (!databaseExists(root, name)) {
        if (isEmptyDirectory(databasePath(root, name)))
            throw DbError("Database '" + name + "' does not exist: the folder '" + name +
                          "' is empty (no MiniDB marker or catalog). Run CREATE DATABASE " + name +
                          "; to turn it into a database.");
        throw DbError("Database '" + name + "' does not exist (create it with CREATE DATABASE " + name + ";)");
    }
}

QueryResult Workspace::useDatabase(const UseDatabaseStmt& s) {
    QueryResult r;
    checkUsable(root_, s.name);
    if (s.name != currentName_) {
        if (db_->inTransaction())
            throw DbError("Cannot switch to database '" + s.name + "' while transaction " +
                          std::to_string(db_->transactionId()) + " is active in '" + currentName_ +
                          "'; COMMIT or ROLLBACK first");
        auto next = std::make_unique<Database>(pathFor(s.name));  // open first: on error we keep the old one
        db_ = std::move(next);
        currentName_ = s.name;
        saveSelection();
    }
    r.message = "Database changed to '" + s.name + "'.";
    return r;
}

QueryResult Workspace::showDatabases() {
    QueryResult r;
    r.columns = {"database", "current", "folder"};
    for (const std::string& name : databaseNames())
        r.rows.push_back({Value::Text(name), Value::Text(name == currentName_ ? "*" : ""),
                          Value::Text(name == kMainDatabase ? "(data folder)" : name + "/")});
    return r;
}

}  // namespace minidb
