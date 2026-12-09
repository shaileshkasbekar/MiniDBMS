#include "server/web_api.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <set>
#include <fstream>
#include <sstream>

#include "engine/data_io.h"
#include "server/json.h"
#include "sql/parser.h"

namespace fs = std::filesystem;

namespace minidb::web {

namespace {

const char* kSecurityHeaders[][2] = {
    {"Content-Security-Policy",
     "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self' data:; connect-src 'self'; "
     "base-uri 'none'; form-action 'none'; frame-ancestors 'none'"},
    {"X-Content-Type-Options", "nosniff"},
    {"X-Frame-Options", "DENY"},
    {"Referrer-Policy", "no-referrer"},
    {"Cache-Control", "no-store"},
};

void addSecurityHeaders(HttpResponse& r) {
    for (const auto& h : kSecurityHeaders) r.headers.emplace_back(h[0], h[1]);
}

// Statements after which the browser does not need to refresh its sidebar.
bool isReadOnly(const std::string& kind) {
    return kind == "SELECT" || kind == "EXPLAIN" || kind == "SHOW TABLES" || kind == "SHOW INDEXES" ||
           kind == "DESCRIBE" || kind == "SHOW DATABASES";
}

std::string number(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", v);
    return buf;
}

// Constant-time comparison so the token cannot be guessed byte by byte.
bool secureEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

bool isIdentifier(const std::string& s) {
    if (s.empty() || s.size() > 128) return false;
    for (char c : s)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
    return !std::isdigit(static_cast<unsigned char>(s[0]));
}

}  // namespace

HttpResponse jsonResponse(int status, const std::string& body) {
    HttpResponse r;
    r.status = status;
    r.contentType = "application/json; charset=utf-8";
    r.body = body;
    addSecurityHeaders(r);
    return r;
}

HttpResponse jsonError(int status, const std::string& message) {
    return jsonResponse(status, "{\"ok\":false,\"error\":" + jsonString(message) + "}");
}

WebApi::WebApi(SessionManager& sessions, WebApiOptions options)
    : mgr_(sessions), opt_(std::move(options)), started_(std::chrono::steady_clock::now()) {}

bool WebApi::hostAllowed(const HttpRequest& req) const {
    const std::string host = req.header("host");
    const std::string port = std::to_string(opt_.port);
    return host == "127.0.0.1:" + port || host == "localhost:" + port;
}

bool WebApi::originAllowed(const HttpRequest& req) const {
    const std::string origin = req.header("origin");
    if (origin.empty()) return true;  // same-origin GETs and non-browser clients
    const std::string port = std::to_string(opt_.port);
    return origin == "http://127.0.0.1:" + port || origin == "http://localhost:" + port;
}

bool WebApi::tokenValid(const HttpRequest& req) const {
    return !opt_.token.empty() && secureEquals(req.header("x-minidb-token"), opt_.token);
}

std::shared_ptr<Session> WebApi::sessionFor(const HttpRequest& req) {
    std::string name = req.header("x-minidb-session");
    bool ok = !name.empty() && name.size() <= 64;
    for (char c : name) ok = ok && (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_');
    return mgr_.session(ok ? "tab-" + name : std::string("default"));
}

HttpResponse WebApi::handle(const HttpRequest& req) {
    if (!hostAllowed(req)) return jsonError(403, "Forbidden: unexpected Host header");

    if (req.path.rfind("/api/", 0) == 0) {
        if (!originAllowed(req)) return jsonError(403, "Forbidden: cross-origin request");
        if (!tokenValid(req))
            return jsonError(401, "Missing or invalid session token. Reload the page (the server may have restarted).");
        std::shared_ptr<Session> session = sessionFor(req);
        if (req.path == "/api/query") {
            if (req.method != "POST") return jsonError(405, "Use POST for /api/query");
            return apiQuery(req, *session);
        }
        if (req.path == "/api/export" || req.path == "/api/import" || req.path == "/api/backup" ||
            req.path == "/api/restore") {
            if (req.method != "POST") return jsonError(405, "Use POST for " + req.path);
            if (req.header("content-type").rfind("application/json", 0) != 0)
                return jsonError(415, "Content-Type must be application/json");
            std::map<std::string, std::string> fields;
            std::string err;
            if (!parseFlatJsonObject(req.body, fields, err)) return jsonError(400, err);
            if (req.path == "/api/restore") return apiRestore(fields);
            if (auto failure = selectDatabase(*session, fields["database"])) return *failure;
            try {
                if (req.path == "/api/export") return apiExport(fields, *session);
                if (req.path == "/api/import") return apiImport(fields, *session);
                return apiBackup(*session);
            } catch (const std::exception& e) {
                return jsonResponse(200, "{\"ok\":false,\"error\":" + jsonString(e.what()) + "}");
            }
        }
        if (req.method != "GET") return jsonError(405, "Use GET for " + req.path);
        if (req.path == "/api/databases") return apiDatabases(*session);
        if (req.path == "/api/backups") return apiBackups();
        static const std::set<std::string> kGet = {"/api/tables",   "/api/schema",          "/api/stats",
                                                   "/api/er",       "/api/profile",         "/api/recommendations",
                                                   "/api/sessions"};
        if (!kGet.count(req.path)) return jsonError(404, "Unknown API endpoint " + req.path);
        // Metadata is always answered for the database the page is showing.
        if (auto failure = selectDatabase(*session, req.queryParam("database"))) return *failure;
        if (req.path == "/api/tables") return apiTables(*session);
        if (req.path == "/api/schema") return apiSchema(req, *session);
        if (req.path == "/api/er") return apiEr(*session);
        if (req.path == "/api/profile") return apiProfile(*session);
        if (req.path == "/api/recommendations") return apiRecommendations(*session);
        if (req.path == "/api/sessions") return apiSessions(*session);
        return apiStats(*session);
    }

    if (req.method != "GET" && req.method != "HEAD") {
        HttpResponse r;
        r.status = 405;
        r.body = "Method not allowed";
        return r;
    }
    if (req.path == "/" || req.path == "/index.html") return serveStatic("index.html", "text/html; charset=utf-8", true);
    if (req.path == "/style.css") return serveStatic("style.css", "text/css; charset=utf-8", false);
    if (req.path == "/app.js") return serveStatic("app.js", "text/javascript; charset=utf-8", false);
    if (req.path == "/favicon.ico") {
        HttpResponse r;
        r.status = 204;
        return r;
    }
    HttpResponse r;
    r.status = 404;
    r.body = "Not found";
    addSecurityHeaders(r);
    return r;
}

HttpResponse WebApi::serveStatic(const std::string& file, const std::string& contentType, bool injectToken) const {
    std::ifstream in(fs::path(opt_.webDir) / file, std::ios::binary);
    HttpResponse r;
    addSecurityHeaders(r);
    if (!in) {
        r.status = 500;
        r.body = "Missing frontend file '" + file + "' in " + opt_.webDir;
        return r;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    r.body = ss.str();
    if (injectToken) {
        const std::string placeholder = "{{MINIDB_TOKEN}}";
        const size_t pos = r.body.find(placeholder);
        if (pos != std::string::npos) r.body.replace(pos, placeholder.size(), opt_.token);
    }
    r.contentType = contentType;
    return r;
}

// ------------------------------------------------------------- /api/query

HttpResponse WebApi::apiQuery(const HttpRequest& req, Session& s) {
    if (req.header("content-type").rfind("application/json", 0) != 0)
        return jsonError(415, "Content-Type must be application/json");
    std::map<std::string, std::string> fields;
    std::string err;
    if (!parseFlatJsonObject(req.body, fields, err)) return jsonError(400, err);
    auto it = fields.find("sql");
    if (it == fields.end()) return jsonError(400, "Request body needs a \"sql\" field");
    // Run the SQL in the database the page is showing (validated first;
    // nothing is executed if that database is gone or unavailable).
    auto dbField = fields.find("database");
    if (dbField != fields.end())
        if (auto failure = selectDatabase(s, dbField->second)) return *failure;

    const auto requestStart = std::chrono::steady_clock::now();
    std::vector<Statement> stmts;
    try {
        stmts = parseSql(it->second);
    } catch (const std::exception& e) {
        ++queryErrors_;
        return jsonResponse(200, "{\"ok\":false,\"error\":" + jsonString(e.what()) +
                                     ",\"errorIndex\":0,\"errorKind\":\"syntax\",\"results\":[]}");
    }
    if (stmts.empty()) return jsonResponse(200, "{\"ok\":false,\"error\":\"The query is empty.\",\"results\":[]}");

    std::string results;
    std::string errorJson;
    bool modified = false;
    for (size_t i = 0; i < stmts.size(); ++i) {
        const std::string kind = statementKind(stmts[i]);
        const auto start = std::chrono::steady_clock::now();
        QueryResult r;
        QueryLogEntry entry;
        entry.sql = it->second;
        entry.statementIndex = i;
        entry.kind = kind;
        entry.database = s.currentDatabase();
        entry.atMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
        try {
            r = s.executeStatement(stmts[i]);
        } catch (const std::exception& e) {
            entry.ok = false;
            entry.error = e.what();
            entry.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            remember(entry);
            ++queryErrors_;
            errorJson = ",\"error\":" + jsonString(e.what()) + ",\"errorIndex\":" + std::to_string(i) +
                        ",\"errorKind\":\"execution\",\"errorStatement\":" + jsonString(kind);
            break;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        ++queriesExecuted_;
        if (!isReadOnly(kind)) modified = true;
        entry.ms = ms;
        entry.rowsExamined = r.rowsExamined;
        entry.rowsReturned = r.rows.size();
        entry.accessPath = r.accessPath;
        entry.database = s.currentDatabase();
        remember(entry);

        std::string j = "{\"index\":" + std::to_string(i) + ",\"kind\":" + jsonString(kind) +
                        ",\"timeMs\":" + number(ms) + ",\"message\":" + jsonString(r.message) +
                        ",\"rowsAffected\":" + std::to_string(r.rowsAffected) +
                        ",\"rowsExamined\":" + std::to_string(r.rowsExamined) +
                        ",\"accessPath\":" + jsonString(r.accessPath) +
                        ",\"hasResultSet\":" + (r.hasResultSet() ? "true" : "false");
        if (!r.planJson.empty()) j += ",\"plan\":" + r.planJson;
        if (r.hasResultSet()) {
            j += ",\"columns\":[";
            for (size_t c = 0; c < r.columns.size(); ++c) j += (c ? "," : "") + jsonString(r.columns[c]);
            j += "],\"rowCount\":" + std::to_string(r.rows.size()) + ",\"truncated\":" +
                 (r.rows.size() > opt_.maxRows ? "true" : "false") + ",\"rows\":[";
            const size_t shown = std::min(r.rows.size(), opt_.maxRows);
            for (size_t row = 0; row < shown; ++row) {
                j += row ? ",[" : "[";
                for (size_t c = 0; c < r.rows[row].size(); ++c) j += (c ? "," : "") + jsonValue(r.rows[row][c]);
                j += "]";
            }
            j += "]";
        }
        j += "}";
        results += (results.empty() ? "" : ",") + j;
    }
    const double totalMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - requestStart).count();
    return jsonResponse(200, std::string("{\"ok\":") + (errorJson.empty() ? "true" : "false") + errorJson +
                                 ",\"modified\":" + (modified ? "true" : "false") +
                                 ",\"statementCount\":" + std::to_string(stmts.size()) +
                                 ",\"database\":" + jsonString(s.currentDatabase()) +
                                 ",\"inTransaction\":" + (s.inTransaction() ? "true" : "false") +
                                 ",\"totalTimeMs\":" + number(totalMs) + ",\"results\":[" + results + "]}");
}

std::optional<HttpResponse> WebApi::selectDatabase(Session& s, std::string requested) {
    if (requested.empty()) return std::nullopt;  // no expectation: use the server's current database
    for (char& c : requested) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (requested == s.currentDatabase()) return std::nullopt;

    auto failure = [&](int status, const char* code, const std::string& message) {
        std::string j = "{\"ok\":false,\"code\":" + jsonString(code) + ",\"error\":" + jsonString(message) +
                        ",\"requested\":" + jsonString(requested) + ",\"current\":" + jsonString(s.currentDatabase()) +
                        ",\"databases\":[";
        const std::vector<std::string> names = mgr_.databaseNames();
        for (size_t i = 0; i < names.size(); ++i) j += (i ? "," : "") + jsonString(names[i]);
        return jsonResponse(status, j + "]}");
    };
    if (!Workspace::isValidName(requested))
        return failure(400, "invalid_database", "Invalid database name '" + requested + "'.");
    if (!mgr_.hasDatabase(requested))
        return failure(409, "database_missing",
                       "Database '" + requested + "' no longer exists (it may have been dropped). Nothing was executed.");
    try {
        s.use(requested);
    } catch (const std::exception& e) {
        return failure(409, "database_unavailable",
                       "Cannot switch to database '" + requested + "': " + e.what() + " Nothing was executed.");
    }
    return std::nullopt;
}

HttpResponse WebApi::apiDatabases(Session& s) {
    std::string j = "{\"ok\":true,\"current\":" + jsonString(s.currentDatabase()) + ",\"databases\":[";
    const std::vector<std::string> names = mgr_.databaseNames();
    for (size_t i = 0; i < names.size(); ++i) j += (i ? "," : "") + jsonString(names[i]);
    return jsonResponse(200, j + "]}");
}

// ------------------------------------------------------- metadata endpoints

HttpResponse WebApi::apiTables(Session& s) {
    QueryResult r;
    s.withDatabase([&](Database& db) { r = db.execute("SHOW TABLES"); });
    std::string j = "{\"ok\":true,\"database\":" + jsonString(s.currentDatabase()) + ",\"tables\":[";
    for (size_t i = 0; i < r.rows.size(); ++i)
        j += (i ? "," : "") + std::string("{\"name\":") + jsonValue(r.rows[i][0]) +
             ",\"columns\":" + jsonValue(r.rows[i][1]) + ",\"rows\":" + jsonValue(r.rows[i][2]) + "}";
    return jsonResponse(200, j + "]}");
}

HttpResponse WebApi::apiSchema(const HttpRequest& req, Session& s) {
    const std::string table = req.queryParam("table");
    if (!isIdentifier(table)) return jsonError(400, "Invalid table name");
    QueryResult desc, idx, tables;
    try {
        s.withDatabase([&](Database& db) {
            desc = db.execute("DESCRIBE " + table);
            idx = db.execute("SHOW INDEXES");
            tables = db.execute("SHOW TABLES");
        });
    } catch (const std::exception& e) {
        return jsonError(404, e.what());
    }
    std::string j = "{\"ok\":true,\"database\":" + jsonString(s.currentDatabase()) + ",\"table\":" + jsonString(table) + ",\"columns\":[";
    for (size_t i = 0; i < desc.rows.size(); ++i) {
        const Row& row = desc.rows[i];
        j += (i ? "," : "") + std::string("{\"name\":") + jsonValue(row[0]) + ",\"type\":" + jsonValue(row[1]) +
             ",\"nullable\":" + (row[2].asText() == "YES" ? "true" : "false") + ",\"key\":" + jsonValue(row[3]) + "}";
    }
    j += "],\"indexes\":[";
    bool first = true;
    for (const Row& row : idx.rows) {
        if (row[1].asText() != table) continue;
        j += (first ? "" : ",") + std::string("{\"name\":") + jsonValue(row[0]) + ",\"column\":" + jsonValue(row[2]) +
             ",\"unique\":" + (row[3].asText() == "YES" ? "true" : "false") + ",\"entries\":" + jsonValue(row[4]) +
             ",\"height\":" + jsonValue(row[5]) + "}";
        first = false;
    }
    int64_t rows = 0;
    for (const Row& row : tables.rows)
        if (row[0].asText() == table) rows = row[2].asInt();
    return jsonResponse(200, j + "],\"rowCount\":" + std::to_string(rows) + "}");
}

HttpResponse WebApi::apiStats(Session& s) {
    QueryResult tables, indexes;
    std::string dbDir;
    PagerStats io;
    uint64_t walBytes = 0, commits = 0, rollbacks = 0;
    s.withDatabase([&](Database& db) {
        tables = db.execute("SHOW TABLES");
        indexes = db.execute("SHOW INDEXES");
        dbDir = db.dataDir();
        io = db.ioStats();
        walBytes = db.transactions().log().sizeBytes();
        commits = db.transactions().stats().commits;
        rollbacks = db.transactions().stats().rollbacks;
    });
    int64_t totalRows = 0;
    for (const Row& row : tables.rows) totalRows += row[2].asInt();

    uintmax_t diskBytes = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dbDir, ec))
        if (entry.is_regular_file(ec)) diskBytes += entry.file_size(ec);

    const double uptime =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    std::string dataDir = fs::absolute(dbDir, ec).string();

    std::string j = "{\"ok\":true,\"engine\":\"MiniDB 1.0 (C++17)\",\"dataDir\":" + jsonString(dataDir) +
                    ",\"database\":" + jsonString(s.currentDatabase()) +
                    ",\"databases\":" + std::to_string(mgr_.databaseNames().size()) +
                    ",\"tables\":" + std::to_string(tables.rows.size()) +
                    ",\"indexes\":" + std::to_string(indexes.rows.size()) +
                    ",\"totalRows\":" + std::to_string(totalRows) + ",\"diskBytes\":" + std::to_string(diskBytes) +
                    ",\"pageSize\":" + std::to_string(PAGE_SIZE) + ",\"diskReads\":" + std::to_string(io.diskReads) +
                    ",\"diskWrites\":" + std::to_string(io.diskWrites) +
                    ",\"cacheHits\":" + std::to_string(io.cacheHits) +
                    ",\"queriesExecuted\":" + std::to_string(queriesExecuted_) +
                    ",\"queryErrors\":" + std::to_string(queryErrors_) + ",\"uptimeSec\":" + number(uptime) +
                    ",\"walBytes\":" + std::to_string(walBytes) + ",\"commits\":" + std::to_string(commits) +
                    ",\"rollbacks\":" + std::to_string(rollbacks) +
                    ",\"sessions\":" + std::to_string(mgr_.sessions().size()) +
                    ",\"inTransaction\":" + (s.inTransaction() ? "true" : "false") + "}";
    return jsonResponse(200, j);
}


// ------------------------------------------------------- Studio endpoints

void WebApi::remember(QueryLogEntry e) {
    std::lock_guard<std::mutex> g(logMu_);
    log_.push_back(std::move(e));
    while (log_.size() > kLogSize) log_.pop_front();
}

HttpResponse WebApi::apiEr(Session& s) {
    std::string j = "{\"ok\":true,\"database\":" + jsonString(s.currentDatabase()) + ",\"tables\":[";
    s.withDatabase([&](Database& db) {
        const Catalog& cat = db.catalog();
        std::map<std::string, int64_t> rows;
        for (const Row& r : db.execute("SHOW TABLES").rows) rows[r[0].asText()] = r[2].asInt();
        bool firstT = true;
        for (const auto& [name, t] : cat.tables) {
            j += (firstT ? "" : ",") + std::string("{\"name\":") + jsonString(name) +
                 ",\"rows\":" + std::to_string(rows[name]) + ",\"columns\":[";
            firstT = false;
            for (size_t c = 0; c < t.columns.size(); ++c) {
                const Column& col = t.columns[c];
                bool fk = false;
                for (const ForeignKey& f : t.foreignKeys) fk = fk || f.column == col.name;
                j += (c ? "," : "") + std::string("{\"name\":") + jsonString(col.name) +
                     ",\"type\":" + jsonString(dataTypeName(col.type)) + ",\"pk\":" + (col.primaryKey ? "true" : "false") +
                     ",\"notNull\":" + (col.notNull || col.primaryKey ? "true" : "false") +
                     ",\"unique\":" + (col.unique ? "true" : "false") + ",\"fk\":" + (fk ? "true" : "false") + "}";
            }
            j += "],\"foreignKeys\":[";
            for (size_t f = 0; f < t.foreignKeys.size(); ++f) {
                const ForeignKey& k = t.foreignKeys[f];
                j += (f ? "," : "") + std::string("{\"name\":") + jsonString(k.name) + ",\"column\":" + jsonString(k.column) +
                     ",\"refTable\":" + jsonString(k.refTable) + ",\"refColumn\":" + jsonString(k.refColumn) +
                     ",\"onDelete\":" + jsonString(fkActionName(k.onDelete)) + "}";
            }
            j += "],\"indexes\":[";
            bool firstI = true;
            for (const auto& [iname, ix] : cat.indexes) {
                if (ix.table != name) continue;
                j += (firstI ? "" : ",") + std::string("{\"name\":") + jsonString(iname) + ",\"unique\":" +
                     (ix.unique ? "true" : "false") + ",\"columns\":[";
                firstI = false;
                const auto cols = ix.keyColumns();
                for (size_t c = 0; c < cols.size(); ++c) j += (c ? "," : "") + jsonString(cols[c]);
                j += "]}";
            }
            j += "]}";
        }
        j += "],\"views\":[";
        bool firstV = true;
        for (const auto& [vname, sql] : cat.views) {
            j += (firstV ? "" : ",") + std::string("{\"name\":") + jsonString(vname) + ",\"sql\":" + jsonString(sql) + "}";
            firstV = false;
        }
    });
    return jsonResponse(200, j + "]}");
}

HttpResponse WebApi::apiProfile(Session& s) {
    std::vector<QueryLogEntry> entries;
    {
        std::lock_guard<std::mutex> g(logMu_);
        entries.assign(log_.begin(), log_.end());
    }
    const std::string db = s.currentDatabase();
    std::string j = "{\"ok\":true,\"database\":" + jsonString(db) + ",\"queries\":[";
    bool first = true;
    for (auto e = entries.rbegin(); e != entries.rend(); ++e) {  // newest first
        if (e->database != db) continue;
        // The statement's own text when the request had several.
        std::string sql = e->sql;
        j += (first ? "" : ",") + std::string("{\"sql\":") + jsonString(sql) +
             ",\"statementIndex\":" + std::to_string(e->statementIndex) + ",\"kind\":" + jsonString(e->kind) +
             ",\"ms\":" + number(e->ms) + ",\"rowsExamined\":" + std::to_string(e->rowsExamined) +
             ",\"rowsReturned\":" + std::to_string(e->rowsReturned) + ",\"accessPath\":" + jsonString(e->accessPath) +
             ",\"ok\":" + (e->ok ? "true" : "false") + ",\"error\":" + jsonString(e->error) +
             ",\"at\":" + std::to_string(e->atMs) + "}";
        first = false;
    }
    return jsonResponse(200, j + "]}");
}

HttpResponse WebApi::apiRecommendations(Session& s) {
    std::vector<QueryLogEntry> entries;
    const std::string db = s.currentDatabase();
    {
        std::lock_guard<std::mutex> g(logMu_);
        for (const QueryLogEntry& e : log_)
            if (e.database == db) entries.push_back(e);
    }
    std::vector<IndexRecommendation> recs;
    s.withDatabase([&](Database& d) { recs = recommendIndexes(d, entries); });
    std::string j = "{\"ok\":true,\"database\":" + jsonString(db) + ",\"recommendations\":[";
    for (size_t i = 0; i < recs.size(); ++i) {
        const IndexRecommendation& r = recs[i];
        j += (i ? "," : "") + std::string("{\"table\":") + jsonString(r.table) + ",\"column\":" + jsonString(r.column) +
             ",\"reason\":" + jsonString(r.reason) + ",\"sql\":" + jsonString(r.sql) +
             ",\"queries\":" + std::to_string(r.queries) + ",\"rowsExamined\":" + std::to_string(r.rowsExamined) +
             ",\"tableRows\":" + std::to_string(r.tableRows) + "}";
    }
    return jsonResponse(200, j + "]}");
}

HttpResponse WebApi::apiSessions(Session& s) {
    const std::string db = s.currentDatabase();
    std::string j = "{\"ok\":true,\"database\":" + jsonString(db) + ",\"you\":" + std::to_string(s.id()) + ",\"sessions\":[";
    const std::vector<SessionInfo> list = mgr_.sessions();
    for (size_t i = 0; i < list.size(); ++i) {
        const SessionInfo& x = list[i];
        j += (i ? "," : "") + std::string("{\"id\":") + std::to_string(x.id) + ",\"name\":" + jsonString(x.name) +
             ",\"database\":" + jsonString(x.database) + ",\"inTransaction\":" + (x.inTransaction ? "true" : "false") +
             ",\"statements\":" + std::to_string(x.statements) + ",\"idleSec\":" + number(x.idleSec) + "}";
    }
    j += "],\"locks\":[";
    const std::vector<LockInfo> locks = mgr_.locks(db);
    for (size_t i = 0; i < locks.size(); ++i) {
        const LockInfo& l = locks[i];
        const std::string res = l.resource == SessionManager::kWriterResource ? "(write transaction)" : l.resource;
        j += (i ? "," : "") + std::string("{\"resource\":") + jsonString(res) + ",\"owner\":" + std::to_string(l.owner) +
             ",\"mode\":" + jsonString(l.mode == LockMode::Exclusive ? "X" : "S") +
             ",\"granted\":" + (l.granted ? "true" : "false") + "}";
    }
    const LockStats st = mgr_.lockStats(db);
    j += "],\"lockStats\":{\"granted\":" + std::to_string(st.granted) + ",\"waits\":" + std::to_string(st.waits) +
         ",\"deadlocks\":" + std::to_string(st.deadlocks) + ",\"timeouts\":" + std::to_string(st.timeouts) + "}}";
    return jsonResponse(200, j);
}

HttpResponse WebApi::apiBackups() {
    std::string j = "{\"ok\":true,\"backups\":[";
    const std::vector<BackupInfo> list = mgr_.backups();
    for (size_t i = 0; i < list.size(); ++i)
        j += (i ? "," : "") + std::string("{\"name\":") + jsonString(list[i].name) +
             ",\"database\":" + jsonString(list[i].database) + ",\"createdAt\":" + jsonString(list[i].createdAt) +
             ",\"bytes\":" + std::to_string(list[i].bytes) + ",\"files\":" + std::to_string(list[i].files) + "}";
    return jsonResponse(200, j + "]}");
}

HttpResponse WebApi::apiExport(const std::map<std::string, std::string>& f, Session& s) {
    auto get = [&](const char* k) {
        auto it = f.find(k);
        return it == f.end() ? std::string() : it->second;
    };
    const std::string format = get("format").empty() ? "csv" : get("format");
    if (format != "csv" && format != "json") return jsonError(400, "format must be csv or json");
    std::string sql = get("sql"), name = get("table");
    if (!name.empty()) {
        if (!isIdentifier(name)) return jsonError(400, "Invalid table name");
        sql = "SELECT * FROM " + name;
    } else {
        if (sql.empty()) return jsonError(400, "Give a \"table\" or a \"sql\" query to export");
        std::vector<Statement> st = parseSql(sql);
        if (st.size() != 1 || statementKind(st[0]) != "SELECT")
            return jsonError(400, "Only one SELECT query can be exported");
        name = "result";
    }
    QueryResult r = s.execute(sql);
    const std::string body = format == "csv" ? toCsv(r) : toJson(r);
    return jsonResponse(200, "{\"ok\":true,\"filename\":" + jsonString(name + "." + format) +
                                 ",\"rows\":" + std::to_string(r.rows.size()) + ",\"content\":" + jsonString(body) + "}");
}

HttpResponse WebApi::apiImport(const std::map<std::string, std::string>& f, Session& s) {
    auto get = [&](const char* k) {
        auto it = f.find(k);
        return it == f.end() ? std::string() : it->second;
    };
    const std::string table = get("table"), format = get("format").empty() ? "csv" : get("format");
    if (!isIdentifier(table)) return jsonError(400, "Invalid table name");
    if (format != "csv" && format != "json") return jsonError(400, "format must be csv or json");
    TableSchema schema;
    bool found = false;
    s.withDatabase([&](Database& db) {
        auto it = db.catalog().tables.find(table);
        if (it != db.catalog().tables.end()) {
            schema = it->second;
            found = true;
        }
    });
    if (!found) throw DbError("Table '" + table + "' does not exist");
    const ImportData data = format == "csv" ? parseCsv(get("data"), schema) : parseJsonRows(get("data"), schema);
    if (data.rows.empty()) throw DbError("The file has no rows to import");
    const std::vector<std::string> inserts = insertStatements(schema, data);

    // All rows or none: one transaction (unless the tab already has one open,
    // in which case the rows become part of it).
    const bool own = !s.inTransaction();
    if (own) s.execute("BEGIN");
    try {
        for (const std::string& sql : inserts) s.execute(sql);
        if (own) s.execute("COMMIT");
    } catch (const std::exception& e) {
        if (own && s.inTransaction()) {
            try {
                s.execute("ROLLBACK");
            } catch (const std::exception&) {
            }
        }
        throw DbError(std::string(e.what()) + (own ? " (nothing was imported)" : ""));
    }
    return jsonResponse(200, "{\"ok\":true,\"rows\":" + std::to_string(data.rows.size()) + ",\"message\":" +
                                 jsonString("Imported " + std::to_string(data.rows.size()) + " rows into " + table +
                                            (own ? "." : " (inside your open transaction; COMMIT to keep them).")) +
                                 ",\"inTransaction\":" + (s.inTransaction() ? "true" : "false") + "}");
}

HttpResponse WebApi::apiBackup(Session& s) {
    if (s.inTransaction())
        throw DbError("COMMIT or ROLLBACK your open transaction before taking a backup");
    const BackupInfo b = mgr_.backup(s.currentDatabase());
    return jsonResponse(200, "{\"ok\":true,\"name\":" + jsonString(b.name) + ",\"bytes\":" + std::to_string(b.bytes) +
                                 ",\"files\":" + std::to_string(b.files) + ",\"message\":" +
                                 jsonString("Backup '" + b.name + "' created (" + std::to_string(b.files) + " files).") + "}");
}

HttpResponse WebApi::apiRestore(const std::map<std::string, std::string>& f) {
    auto get = [&](const char* k) {
        auto it = f.find(k);
        return it == f.end() ? std::string() : it->second;
    };
    try {
        std::string target = get("target");
        for (char& c : target) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const QueryResult r = mgr_.restore(get("backup"), target);
        return jsonResponse(200, "{\"ok\":true,\"database\":" + jsonString(target) + ",\"message\":" + jsonString(r.message) + "}");
    } catch (const std::exception& e) {
        return jsonResponse(200, "{\"ok\":false,\"error\":" + jsonString(e.what()) + "}");
    }
}

}  // namespace minidb::web
