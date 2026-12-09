#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include "engine/advisor.h"
#include "engine/session.h"
#include "server/http.h"

namespace minidb::web {

struct WebApiOptions {
    std::string token;   // per-session secret required on every /api/ call
    std::string webDir;  // folder with index.html, style.css, app.js
    uint16_t port = 8081;
    size_t maxRows = 5000;  // rows sent to the browser per result set
};

// Translates HTTP requests into calls on the existing Database engine.
//
//   GET  /                     dashboard page (session token injected)
//   GET  /style.css, /app.js   static assets (fixed whitelist)
//   POST /api/query            {"sql": "..."} -> results of every statement
//   GET  /api/tables           tables with column and row counts
//   GET  /api/schema?table=t   columns and indexes of one table
//   GET  /api/stats            database and I/O statistics
//   GET  /api/databases        databases in the workspace and the current one
//   GET  /api/er               tables, columns, foreign keys, indexes (ER diagram)
//   GET  /api/profile          recent statements with timings (profiler)
//   GET  /api/recommendations  suggested indexes from the profiled statements
//   GET  /api/sessions         sessions, locks and lock statistics (monitoring)
//   GET  /api/backups          available backups
//   POST /api/export           {"table"|"sql", "format": "csv"|"json"} -> file text
//   POST /api/import           {"table", "format", "data"} -> rows inserted
//   POST /api/backup           backs up the current database
//   POST /api/restore          {"backup", "target"} -> new database
//
// Every call except /api/databases may name the database it is meant for
// (\"database\" in the JSON body, or ?database= for GET). The server validates
// it and switches before doing anything, so a request never runs in a
// different database than the one the page shows.
//
// Sessions: each browser tab sends an X-MiniDB-Session header (a random id);
// requests without one share the session "default". Every session has its own
// current database and transaction (see engine/session.h); requests are
// served by several threads at once.
//
// Security checks: Host header must be this server (blocks DNS rebinding);
// API calls need the X-MiniDB-Token header and, if present, a same-origin
// Origin header (blocks other websites from using the API).
class WebApi {
public:
    WebApi(SessionManager& sessions, WebApiOptions options);
    HttpResponse handle(const HttpRequest& req);

private:
    bool hostAllowed(const HttpRequest& req) const;
    bool originAllowed(const HttpRequest& req) const;
    bool tokenValid(const HttpRequest& req) const;

    HttpResponse serveStatic(const std::string& file, const std::string& contentType, bool injectToken) const;
    std::shared_ptr<Session> sessionFor(const HttpRequest& req);
    HttpResponse apiQuery(const HttpRequest& req, Session& s);
    HttpResponse apiTables(Session& s);
    HttpResponse apiSchema(const HttpRequest& req, Session& s);
    HttpResponse apiStats(Session& s);
    HttpResponse apiDatabases(Session& s);
    HttpResponse apiEr(Session& s);
    HttpResponse apiProfile(Session& s);
    HttpResponse apiRecommendations(Session& s);
    HttpResponse apiSessions(Session& s);
    HttpResponse apiBackups();
    HttpResponse apiExport(const std::map<std::string, std::string>& f, Session& s);
    HttpResponse apiImport(const std::map<std::string, std::string>& f, Session& s);
    HttpResponse apiBackup(Session& s);
    HttpResponse apiRestore(const std::map<std::string, std::string>& f);
    void remember(QueryLogEntry e);
    // Switches to the database the browser expects (\"database\" field or
    // ?database=). Returns an error response if it is invalid, missing or
    // unavailable; in that case nothing else must be executed.
    std::optional<HttpResponse> selectDatabase(Session& s, std::string requested);

    SessionManager& mgr_;
    WebApiOptions opt_;
    std::chrono::steady_clock::time_point started_;
    std::atomic<uint64_t> queriesExecuted_{0};
    std::atomic<uint64_t> queryErrors_{0};
    std::mutex logMu_;
    std::deque<QueryLogEntry> log_;  // profiler ring buffer (newest last)
    static constexpr size_t kLogSize = 500;
};

HttpResponse jsonResponse(int status, const std::string& body);
HttpResponse jsonError(int status, const std::string& message);

}  // namespace minidb::web
