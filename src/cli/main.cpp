// MiniDB interactive shell.
//
//   minidb [data_dir]            interactive prompt (default data_dir: ./data)
//   minidb [data_dir] -e "SQL"   run SQL and exit
//   minidb [data_dir] -f file    run a .sql script and exit

#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "common/paths.h"
#include "engine/workspace.h"
#include "engine/result_format.h"
#include "sql/parser.h"

#ifdef _WIN32
#include <io.h>
#define MINIDB_ISATTY _isatty
#define MINIDB_FILENO _fileno
#else
#include <unistd.h>
#define MINIDB_ISATTY isatty
#define MINIDB_FILENO fileno
#endif

using namespace minidb;

namespace {

const char* kHelp = R"(MiniDB commands
  SQL statements end with ';' and may span several lines.

  CREATE TABLE t (id INT PRIMARY KEY, name TEXT NOT NULL, score DOUBLE, code INT UNIQUE);
  DROP TABLE [IF EXISTS] t;
  CREATE [UNIQUE] INDEX idx ON t (column);      -- INT columns only
  DROP INDEX idx;
  INSERT INTO t [(col, ...)] VALUES (...), (...);
  SELECT * | col [AS name], ... | COUNT(*) | SUM/AVG/MIN/MAX(col) FROM t
         [WHERE condition] [ORDER BY col [ASC|DESC], ...] [LIMIT n];
  SELECT s.name, d.dept_name FROM students s
         [INNER | LEFT | RIGHT | FULL [OUTER]] JOIN departments d ON s.dept_id = d.dept_id
         [CROSS JOIN t2] ...                    -- also FROM a, b  and self joins (two aliases)
  UPDATE t SET col = expr, ... [WHERE condition];
  DELETE FROM t [WHERE condition];
  EXPLAIN SELECT ...;                           -- show the query plan
  SHOW TABLES;   SHOW INDEXES;   DESCRIBE t;

  CREATE DATABASE [IF NOT EXISTS] db;   USE db;   SHOW DATABASES;
  DROP DATABASE [IF EXISTS] db;                 -- 'main' is the default database

  Conditions: = != <> < <= > >= AND OR NOT, BETWEEN a AND b, IS [NOT] NULL,
              arithmetic + - * /, parentheses, 'text', numbers, NULL.

Shell commands
  .help             show this help
  .databases        list databases
  .tables           list tables
  .schema <table>   describe a table
  .timer on|off     show execution time (default on)
  .stats            show page I/O counters since the last .stats
  .read <file>      run SQL statements from a file
  .exit / .quit     leave the shell
)";

class Shell {
public:
    explicit Shell(Workspace& ws) : ws_(ws) {}

    // Runs one or more SQL statements and prints their results.
    // Returns false if any statement failed.
    bool runSql(const std::string& sql) {
        std::vector<Statement> stmts;
        try {
            stmts = parseSql(sql);
        } catch (const std::exception& e) {
            std::cout << "ERROR: " << e.what() << "\n";
            return false;
        }
        for (Statement& stmt : stmts) {
            try {
                auto start = std::chrono::steady_clock::now();
                QueryResult r = ws_.executeStatement(stmt);
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                print(r, ms);
            } catch (const std::exception& e) {
                std::cout << "ERROR: " << e.what() << "\n";
                return false;
            }
        }
        return true;
    }

    // Returns false when the shell should exit.
    bool runMeta(const std::string& line, bool& ok) {
        std::istringstream in(line);
        std::string cmd, arg;
        in >> cmd;
        std::getline(in, arg);  // rest of the line (file paths may contain spaces)
        arg.erase(0, arg.find_first_not_of(" \t"));
        arg.erase(arg.find_last_not_of(" \t;") + 1);
        if (cmd == ".exit" || cmd == ".quit") return false;
        if (cmd == ".help") {
            std::cout << kHelp;
        } else if (cmd == ".databases") {
            ok = runSql("SHOW DATABASES;");
        } else if (cmd == ".tables") {
            ok = runSql("SHOW TABLES;");
        } else if (cmd == ".schema") {
            if (arg.empty()) {
                std::cout << "usage: .schema <table>\n";
            } else {
                ok = runSql("DESCRIBE " + arg + ";");
            }
        } else if (cmd == ".timer") {
            if (arg == "on" || arg == "off") {
                timer_ = arg == "on";
                std::cout << "Timer " << arg << ".\n";
            } else {
                std::cout << "usage: .timer on|off\n";
            }
        } else if (cmd == ".stats") {
            PagerStats s = ws_.current().ioStats();
            std::cout << "page reads from disk: " << s.diskReads << ", page writes to disk: " << s.diskWrites
                      << ", buffer cache hits: " << s.cacheHits << "\n";
            ws_.current().resetIoStats();
        } else if (cmd == ".read") {
            std::ifstream f(arg);
            if (!f) {
                std::cout << "ERROR: cannot open '" << arg << "'\n";
                ok = false;
            } else {
                std::stringstream ss;
                ss << f.rdbuf();
                ok = runSql(ss.str());
            }
        } else {
            std::cout << "Unknown command '" << cmd << "'. Type .help for help.\n";
            ok = false;
        }
        return true;
    }

    void interactive(std::istream& in, bool showPrompt) {
        if (showPrompt) {
            std::cout << "MiniDB 1.0 - a small relational database engine\n"
                      << "Data directory: " << ws_.rootDir() << "   (current database: " << ws_.currentName() << ")\n"
                      << "Type .help for help, .exit to quit.\n";
            if (ws_.current().recoveryReport().ran)
                std::cout << "Crash recovery: " << ws_.current().recoveryReport().summary() << "\n";
        }
        std::string buffer, line;
        bool firstLine = true;
        for (;;) {
            if (showPrompt) {
                // "minidb [main]>" normally, "minidb [main]*>" inside BEGIN ... COMMIT.
                const std::string head = "minidb [" + ws_.currentName() + "]" + (ws_.current().inTransaction() ? "*" : "");
                std::cout << (buffer.empty() ? head + "> " : std::string(head.size() - 2, ' ') + "-> ") << std::flush;
            }
            if (!std::getline(in, line)) break;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (firstLine && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);  // UTF-8 BOM
            firstLine = false;

            if (buffer.empty()) {
                size_t first = line.find_first_not_of(" \t");
                if (first == std::string::npos) continue;
                if (line[first] == '.') {
                    bool ok = true;
                    if (!runMeta(line.substr(first), ok)) break;
                    continue;
                }
            }
            buffer += line + "\n";
            if (statementComplete(buffer)) {
                runSql(buffer);
                buffer.clear();
            }
        }
        if (!buffer.empty() && buffer.find_first_not_of(" \t\r\n") != std::string::npos) runSql(buffer);
        if (showPrompt) std::cout << "Bye.\n";
    }

private:
    // True when the text ends with ';' outside of a string literal or comment.
    static bool statementComplete(const std::string& text) {
        bool inString = false, inComment = false;
        char last = 0;
        for (size_t i = 0; i < text.size(); ++i) {
            char c = text[i];
            if (inComment) {
                if (c == '\n') inComment = false;
                continue;
            }
            if (inString) {
                if (c == '\'') inString = false;  // '' re-enters on the next quote
                continue;
            }
            if (c == '\'') {
                inString = true;
                last = c;
            } else if (c == '-' && i + 1 < text.size() && text[i + 1] == '-') {
                inComment = true;
            } else if (!std::isspace(static_cast<unsigned char>(c))) {
                last = c;
            }
        }
        return !inString && last == ';';
    }

    void print(const QueryResult& r, double ms) {
        std::ostringstream timing;
        if (timer_) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), " (%.3f ms", ms);
            timing << buf;
            if (!r.accessPath.empty())
                timing << ", " << r.rowsExamined << (r.rowsExamined == 1 ? " row" : " rows") << " examined";
            timing << ")";
        }
        if (r.hasResultSet()) {
            std::cout << formatTable(r);
            std::cout << r.rows.size() << (r.rows.size() == 1 ? " row" : " rows") << " in set" << timing.str() << "\n";
        } else {
            std::cout << r.message << timing.str() << "\n";
        }
    }

    Workspace& ws_;
    bool timer_ = true;
};

void usage() {
    std::cout << "usage: minidb [data_dir] [-e \"SQL\"] [-f script.sql]\n"
                 "  data_dir  folder holding the database files (default: <project>\\data)\n"
                 "  -e SQL    execute SQL and exit\n"
                 "  -f FILE   execute a SQL script file and exit\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string dataDir = defaultDataDirectory();
    std::vector<std::pair<char, std::string>> actions;  // ('e', sql) or ('f', path)
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "-e" || a == "-f") && i + 1 < argc) {
            actions.emplace_back(a[1], argv[++i]);
        } else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (!a.empty() && a[0] == '-') {
            usage();
            return 2;
        } else {
            dataDir = a;
        }
    }

    try {
        Workspace ws(dataDir);
        Shell shell(ws);
        if (actions.empty()) {
            bool tty = MINIDB_ISATTY(MINIDB_FILENO(stdin)) != 0;
            shell.interactive(std::cin, tty);
            return 0;
        }
        bool ok = true;
        for (const auto& [kind, text] : actions) {
            if (kind == 'e') {
                ok = shell.runSql(text) && ok;
            } else {
                bool metaOk = true;
                shell.runMeta(".read " + text, metaOk);
                ok = metaOk && ok;
            }
        }
        return ok ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "fatal: " << e.what() << "\n";
        return 1;
    }
}
