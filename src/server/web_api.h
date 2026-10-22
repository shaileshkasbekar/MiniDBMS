#pragma once

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include "engine/workspace.h"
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
//
// Every call except /api/databases may name the database it is meant for
// (\"database\" in the JSON body, or ?database= for GET). The server validates
// it and switches before doing anything, so a request never runs in a
// different database than the one the page shows.
//
// Security checks: Host header must be this server (blocks DNS rebinding);
// API calls need the X-MiniDB-Token header and, if present, a same-origin
// Origin header (blocks other websites from using the API).
class WebApi {
public:
    WebApi(Workspace& ws, WebApiOptions options);
    HttpResponse handle(const HttpRequest& req);

private:
    bool hostAllowed(const HttpRequest& req) const;
    bool originAllowed(const HttpRequest& req) const;
    bool tokenValid(const HttpRequest& req) const;

    HttpResponse serveStatic(const std::string& file, const std::string& contentType, bool injectToken) const;
    HttpResponse apiQuery(const HttpRequest& req);
    HttpResponse apiTables();
    HttpResponse apiSchema(const HttpRequest& req);
    HttpResponse apiStats();
    HttpResponse apiDatabases();
    // Switches to the database the browser expects (\"database\" field or
    // ?database=). Returns an error response if it is invalid, missing or
    // unavailable; in that case nothing else must be executed.
    std::optional<HttpResponse> selectDatabase(std::string requested);

    Workspace& ws_;
    WebApiOptions opt_;
    std::chrono::steady_clock::time_point started_;
    uint64_t queriesExecuted_ = 0;
    uint64_t queryErrors_ = 0;
};

HttpResponse jsonResponse(int status, const std::string& body);
HttpResponse jsonError(int status, const std::string& message);

}  // namespace minidb::web
