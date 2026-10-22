#include "server/web_api.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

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

WebApi::WebApi(Workspace& ws, WebApiOptions options)
    : ws_(ws), opt_(std::move(options)), started_(std::chrono::steady_clock::now()) {}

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

HttpResponse WebApi::handle(const HttpRequest& req) {
    if (!hostAllowed(req)) return jsonError(403, "Forbidden: unexpected Host header");

    if (req.path.rfind("/api/", 0) == 0) {
        if (!originAllowed(req)) return jsonError(403, "Forbidden: cross-origin request");
        if (!tokenValid(req))
            return jsonError(401, "Missing or invalid session token. Reload the page (the server may have restarted).");
        if (req.path == "/api/query") {
            if (req.method != "POST") return jsonError(405, "Use POST for /api/query");
            return apiQuery(req);
        }
        if (req.method != "GET") return jsonError(405, "Use GET for " + req.path);
        if (req.path == "/api/databases") return apiDatabases();
        if (req.path != "/api/tables" && req.path != "/api/schema" && req.path != "/api/stats")
            return jsonError(404, "Unknown API endpoint " + req.path);
        // Metadata is always answered for the database the page is showing.
        if (auto failure = selectDatabase(req.queryParam("database"))) return *failure;
        if (req.path == "/api/tables") return apiTables();
        if (req.path == "/api/schema") return apiSchema(req);
        return apiStats();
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

HttpResponse WebApi::apiQuery(const HttpRequest& req) {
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
        if (auto failure = selectDatabase(dbField->second)) return *failure;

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
        try {
            r = ws_.executeStatement(stmts[i]);
        } catch (const std::exception& e) {
            ++queryErrors_;
            errorJson = ",\"error\":" + jsonString(e.what()) + ",\"errorIndex\":" + std::to_string(i) +
                        ",\"errorKind\":\"execution\",\"errorStatement\":" + jsonString(kind);
            break;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        ++queriesExecuted_;
        if (!isReadOnly(kind)) modified = true;

        std::string j = "{\"index\":" + std::to_string(i) + ",\"kind\":" + jsonString(kind) +
                        ",\"timeMs\":" + number(ms) + ",\"message\":" + jsonString(r.message) +
                        ",\"rowsAffected\":" + std::to_string(r.rowsAffected) +
                        ",\"rowsExamined\":" + std::to_string(r.rowsExamined) +
                        ",\"accessPath\":" + jsonString(r.accessPath) +
                        ",\"hasResultSet\":" + (r.hasResultSet() ? "true" : "false");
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
                                 ",\"database\":" + jsonString(ws_.currentName()) +
                                 ",\"totalTimeMs\":" + number(totalMs) + ",\"results\":[" + results + "]}");
}

std::optional<HttpResponse> WebApi::selectDatabase(std::string requested) {
    if (requested.empty()) return std::nullopt;  // no expectation: use the server's current database
    for (char& c : requested) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (requested == ws_.currentName()) return std::nullopt;

    auto failure = [&](int status, const char* code, const std::string& message) {
        std::string j = "{\"ok\":false,\"code\":" + jsonString(code) + ",\"error\":" + jsonString(message) +
                        ",\"requested\":" + jsonString(requested) + ",\"current\":" + jsonString(ws_.currentName()) +
                        ",\"databases\":[";
        const std::vector<std::string> names = ws_.databaseNames();
        for (size_t i = 0; i < names.size(); ++i) j += (i ? "," : "") + jsonString(names[i]);
        return jsonResponse(status, j + "]}");
    };
    if (!Workspace::isValidName(requested))
        return failure(400, "invalid_database", "Invalid database name '" + requested + "'.");
    if (!ws_.hasDatabase(requested))
        return failure(409, "database_missing",
                       "Database '" + requested + "' no longer exists (it may have been dropped). Nothing was executed.");
    try {
        ws_.use(requested);
    } catch (const std::exception& e) {
        return failure(409, "database_unavailable",
                       "Cannot switch to database '" + requested + "': " + e.what() + " Nothing was executed.");
    }
    return std::nullopt;
}

HttpResponse WebApi::apiDatabases() {
    std::string j = "{\"ok\":true,\"current\":" + jsonString(ws_.currentName()) + ",\"databases\":[";
    const std::vector<std::string> names = ws_.databaseNames();
    for (size_t i = 0; i < names.size(); ++i) j += (i ? "," : "") + jsonString(names[i]);
    return jsonResponse(200, j + "]}");
}

// ------------------------------------------------------- metadata endpoints

HttpResponse WebApi::apiTables() {
    QueryResult r = ws_.current().execute("SHOW TABLES");
    std::string j = "{\"ok\":true,\"database\":" + jsonString(ws_.currentName()) + ",\"tables\":[";
    for (size_t i = 0; i < r.rows.size(); ++i)
        j += (i ? "," : "") + std::string("{\"name\":") + jsonValue(r.rows[i][0]) +
             ",\"columns\":" + jsonValue(r.rows[i][1]) + ",\"rows\":" + jsonValue(r.rows[i][2]) + "}";
    return jsonResponse(200, j + "]}");
}

HttpResponse WebApi::apiSchema(const HttpRequest& req) {
    const std::string table = req.queryParam("table");
    if (!isIdentifier(table)) return jsonError(400, "Invalid table name");
    QueryResult desc;
    try {
        desc = ws_.current().execute("DESCRIBE " + table);
    } catch (const std::exception& e) {
        return jsonError(404, e.what());
    }
    std::string j = "{\"ok\":true,\"database\":" + jsonString(ws_.currentName()) + ",\"table\":" + jsonString(table) + ",\"columns\":[";
    for (size_t i = 0; i < desc.rows.size(); ++i) {
        const Row& row = desc.rows[i];
        j += (i ? "," : "") + std::string("{\"name\":") + jsonValue(row[0]) + ",\"type\":" + jsonValue(row[1]) +
             ",\"nullable\":" + (row[2].asText() == "YES" ? "true" : "false") + ",\"key\":" + jsonValue(row[3]) + "}";
    }
    j += "],\"indexes\":[";
    QueryResult idx = ws_.current().execute("SHOW INDEXES");
    bool first = true;
    for (const Row& row : idx.rows) {
        if (row[1].asText() != table) continue;
        j += (first ? "" : ",") + std::string("{\"name\":") + jsonValue(row[0]) + ",\"column\":" + jsonValue(row[2]) +
             ",\"unique\":" + (row[3].asText() == "YES" ? "true" : "false") + ",\"entries\":" + jsonValue(row[4]) +
             ",\"height\":" + jsonValue(row[5]) + "}";
        first = false;
    }
    int64_t rows = 0;
    for (const Row& row : ws_.current().execute("SHOW TABLES").rows)
        if (row[0].asText() == table) rows = row[2].asInt();
    return jsonResponse(200, j + "],\"rowCount\":" + std::to_string(rows) + "}");
}

HttpResponse WebApi::apiStats() {
    QueryResult tables = ws_.current().execute("SHOW TABLES");
    QueryResult indexes = ws_.current().execute("SHOW INDEXES");
    int64_t totalRows = 0;
    for (const Row& row : tables.rows) totalRows += row[2].asInt();

    uintmax_t diskBytes = 0;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(ws_.current().dataDir(), ec))
        if (entry.is_regular_file(ec)) diskBytes += entry.file_size(ec);

    const PagerStats io = ws_.current().ioStats();
    const double uptime =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    std::string dataDir = fs::absolute(ws_.current().dataDir(), ec).string();

    std::string j = "{\"ok\":true,\"engine\":\"MiniDB 1.0 (C++17)\",\"dataDir\":" + jsonString(dataDir) +
                    ",\"database\":" + jsonString(ws_.currentName()) +
                    ",\"databases\":" + std::to_string(ws_.databaseNames().size()) +
                    ",\"tables\":" + std::to_string(tables.rows.size()) +
                    ",\"indexes\":" + std::to_string(indexes.rows.size()) +
                    ",\"totalRows\":" + std::to_string(totalRows) + ",\"diskBytes\":" + std::to_string(diskBytes) +
                    ",\"pageSize\":" + std::to_string(PAGE_SIZE) + ",\"diskReads\":" + std::to_string(io.diskReads) +
                    ",\"diskWrites\":" + std::to_string(io.diskWrites) +
                    ",\"cacheHits\":" + std::to_string(io.cacheHits) +
                    ",\"queriesExecuted\":" + std::to_string(queriesExecuted_) +
                    ",\"queryErrors\":" + std::to_string(queryErrors_) + ",\"uptimeSec\":" + number(uptime) + "}";
    return jsonResponse(200, j);
}

}  // namespace minidb::web
