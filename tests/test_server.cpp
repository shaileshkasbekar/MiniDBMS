// Tests for the web interface layer: JSON helpers, HTTP parsing, and the
// API handler running real SQL on the engine (no sockets needed).

#include <filesystem>
#include <fstream>

#include "server/http.h"
#include "server/json.h"
#include "server/web_api.h"
#include "test_framework.h"

using namespace minidb;
using namespace minidb::web;
namespace fs = std::filesystem;

namespace {

// The web API serves sessions; requests without a session header use the
// session "default", which this wrapper drives directly.
struct TestWs {
    SessionManager mgr;
    std::shared_ptr<Session> s;
    explicit TestWs(const std::string& dir, bool remember = false) : mgr(dir, remember), s(mgr.session("default")) {}
    operator SessionManager&() { return mgr; }
    QueryResult execute(const std::string& sql) { return s->execute(sql); }
    std::vector<QueryResult> executeScript(const std::string& sql) { return s->executeScript(sql); }
    void use(const std::string& name) { s->use(name); }
    std::string currentName() const { return s->currentDatabase(); }
};


const char* kToken = "0123456789abcdef0123456789abcdef";
const uint16_t kPort = 8080;

std::string makeWebDir() {
    std::string dir = mtest::freshDir("web_assets");
    std::ofstream(dir + "/index.html") << "<meta name=\"minidb-token\" content=\"{{MINIDB_TOKEN}}\">";
    std::ofstream(dir + "/app.js") << "console.log('app');";
    std::ofstream(dir + "/style.css") << "body{}";
    return dir;
}

HttpRequest request(const std::string& method, const std::string& path, const std::string& body = "",
                    bool withToken = true) {
    HttpRequest r;
    r.method = method;
    const size_t q = path.find('?');
    r.path = path.substr(0, q);
    if (q != std::string::npos) r.query = path.substr(q + 1);
    r.headers["host"] = "127.0.0.1:8080";
    if (withToken) r.headers["x-minidb-token"] = kToken;
    if (!body.empty()) r.headers["content-type"] = "application/json";
    r.body = body;
    return r;
}

HttpResponse query(WebApi& api, const std::string& sql) {
    return api.handle(request("POST", "/api/query", "{\"sql\":" + jsonString(sql) + "}"));
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

}  // namespace

TEST(json_string_escaping_and_values) {
    CHECK_EQ(jsonString("a\"b\\c\n\t"), std::string("\"a\\\"b\\\\c\\n\\t\""));
    CHECK_EQ(jsonString(std::string("\x01", 1)), std::string("\"\\u0001\""));
    CHECK_EQ(jsonValue(Value::Null()), std::string("null"));
    CHECK_EQ(jsonValue(Value::Int(-42)), std::string("-42"));
    CHECK_EQ(jsonValue(Value::Int(9007199254740993LL)), std::string("\"9007199254740993\""));
    CHECK_EQ(jsonValue(Value::Double(2.5)), std::string("2.5"));
    CHECK_EQ(jsonValue(Value::Text("<b>")), std::string("\"<b>\""));
}

TEST(json_flat_object_parsing) {
    std::map<std::string, std::string> m;
    std::string err;
    CHECK(parseFlatJsonObject(" { \"sql\" : \"SELECT 'a\\\"b'\\n\", \"x\":\"\\u00e9\\ud83d\\ude00\" } ", m, err));
    CHECK_EQ(m["sql"], std::string("SELECT 'a\"b'\n"));
    CHECK_EQ(m["x"], std::string("\xC3\xA9\xF0\x9F\x98\x80"));  // é and an emoji as UTF-8
    CHECK(parseFlatJsonObject("{}", m, err));
    CHECK(!parseFlatJsonObject("{\"sql\": 5}", m, err));
    CHECK(!parseFlatJsonObject("{\"sql\": \"x\"", m, err));
    CHECK(!parseFlatJsonObject("{\"sql\": \"x\"} trailing", m, err));
    CHECK(!parseFlatJsonObject("[\"x\"]", m, err));
    CHECK(contains(err, "Invalid JSON"));
}

TEST(http_request_parsing) {
    HttpRequest r;
    CHECK(parseHttpRequest("GET /api/schema?table=my%5Ftable&x=1 HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n", r) ==
          ParseStatus::Incomplete);
    CHECK(parseHttpRequest("GET /api/schema?table=my%5Ftable&x=1 HTTP/1.1\r\nHost: 127.0.0.1:8080\r\n\r\n", r) ==
          ParseStatus::Ok);
    CHECK_EQ(r.method, std::string("GET"));
    CHECK_EQ(r.path, std::string("/api/schema"));
    CHECK_EQ(r.queryParam("table"), std::string("my_table"));
    CHECK_EQ(r.header("host"), std::string("127.0.0.1:8080"));

    const std::string post = "POST /api/query HTTP/1.1\r\nContent-Length: 11\r\nX-MiniDB-Token: t\r\n\r\n{\"sql\":\"x\"}";
    CHECK(parseHttpRequest(post.substr(0, post.size() - 3), r) == ParseStatus::Incomplete);
    CHECK(parseHttpRequest(post, r) == ParseStatus::Ok);
    CHECK_EQ(r.body, std::string("{\"sql\":\"x\"}"));
    CHECK_EQ(r.header("x-minidb-token"), std::string("t"));

    CHECK(parseHttpRequest("garbage\r\n\r\n", r) == ParseStatus::Bad);
    CHECK(parseHttpRequest("GET /x HTTP/1.1\r\nContent-Length: 99999999\r\n\r\n", r) == ParseStatus::TooLarge);
    CHECK(parseHttpRequest("GET /x HTTP/1.1\r\nContent-Length: -1\r\n\r\n", r) == ParseStatus::Bad);
    CHECK(parseHttpRequest(std::string(kMaxHeaderBytes + 10, 'a'), r) == ParseStatus::TooLarge);

    HttpResponse resp;
    resp.body = "hi";
    const std::string text = serializeResponse(resp);
    CHECK(contains(text, "HTTP/1.1 200 OK\r\n"));
    CHECK(contains(text, "Content-Length: 2\r\n"));
    CHECK(contains(text, "\r\n\r\nhi"));
}

TEST(api_security_checks) {
    TestWs db(mtest::freshDir("web_security"));
    WebApi api(db, {kToken, makeWebDir(), kPort, 100});

    HttpRequest noToken = request("GET", "/api/stats", "", false);
    CHECK_EQ(api.handle(noToken).status, 401);
    HttpRequest badToken = request("GET", "/api/stats");
    badToken.headers["x-minidb-token"] = "0123456789abcdef0123456789abcdeX";
    CHECK_EQ(api.handle(badToken).status, 401);

    HttpRequest rebinding = request("GET", "/api/stats");
    rebinding.headers["host"] = "evil.example.com:8080";
    CHECK_EQ(api.handle(rebinding).status, 403);
    HttpRequest rebindingPage = request("GET", "/");
    rebindingPage.headers["host"] = "evil.example.com";
    CHECK_EQ(api.handle(rebindingPage).status, 403);  // the token page is protected too

    HttpRequest crossOrigin = request("POST", "/api/query", "{\"sql\":\"SHOW TABLES\"}");
    crossOrigin.headers["origin"] = "http://evil.example.com";
    CHECK_EQ(api.handle(crossOrigin).status, 403);
    HttpRequest sameOrigin = crossOrigin;
    sameOrigin.headers["origin"] = "http://localhost:8080";
    sameOrigin.headers["host"] = "localhost:8080";
    CHECK_EQ(api.handle(sameOrigin).status, 200);

    CHECK_EQ(api.handle(request("GET", "/api/query")).status, 405);
    HttpRequest textPlain = request("POST", "/api/query", "{\"sql\":\"SHOW TABLES\"}");
    textPlain.headers["content-type"] = "text/plain";
    CHECK_EQ(api.handle(textPlain).status, 415);
    CHECK_EQ(api.handle(request("POST", "/api/query", "{\"nosql\":\"x\"}")).status, 400);
    CHECK_EQ(api.handle(request("POST", "/api/query", "not json")).status, 400);
    CHECK_EQ(api.handle(request("GET", "/api/nope")).status, 404);
    CHECK_EQ(api.handle(request("GET", "/api/schema?table=a%20b")).status, 400);
    CHECK_EQ(api.handle(request("GET", "/api/schema?table=missing")).status, 404);
}

TEST(api_serves_whitelisted_static_files) {
    TestWs db(mtest::freshDir("web_static"));
    WebApi api(db, {kToken, makeWebDir(), kPort, 100});
    HttpResponse index = api.handle(request("GET", "/", "", false));
    CHECK_EQ(index.status, 200);
    CHECK(contains(index.body, kToken));  // token injected into the page
    CHECK(contains(index.contentType, "text/html"));
    bool hasCsp = false;
    for (const auto& h : index.headers) hasCsp = hasCsp || h.first == "Content-Security-Policy";
    CHECK(hasCsp);
    CHECK_EQ(api.handle(request("GET", "/app.js", "", false)).status, 200);
    CHECK_EQ(api.handle(request("GET", "/style.css", "", false)).status, 200);
    CHECK_EQ(api.handle(request("GET", "/../CMakeLists.txt", "", false)).status, 404);
    CHECK_EQ(api.handle(request("GET", "/catalog.dat", "", false)).status, 404);
    CHECK_EQ(api.handle(request("DELETE", "/", "", false)).status, 405);
}

TEST(api_runs_sql_on_the_engine) {
    std::string dir = mtest::freshDir("web_sql");
    TestWs db(dir);
    WebApi api(db, {kToken, makeWebDir(), kPort, 3});

    HttpResponse r = query(api,
                           "CREATE TABLE emp (id INT PRIMARY KEY, name TEXT, salary DOUBLE);"
                           "INSERT INTO emp VALUES (1,'Ann \"A\"',5000.5),(2,'Bob',NULL),(3,'Cy',7000),(4,'Di',1),(5,'Ed',2);"
                           "SELECT id, name, salary FROM emp WHERE id <= 2 ORDER BY id;");
    CHECK_EQ(r.status, 200);
    CHECK(contains(r.body, "\"ok\":true"));
    CHECK(contains(r.body, "\"modified\":true"));
    CHECK(contains(r.body, "\"statementCount\":3"));
    CHECK(contains(r.body, "\"kind\":\"CREATE TABLE\""));
    CHECK(contains(r.body, "\"message\":\"5 rows inserted.\""));
    CHECK(contains(r.body, "\"columns\":[\"id\",\"name\",\"salary\"]"));
    CHECK(contains(r.body, "\"rows\":[[1,\"Ann \\\"A\\\"\",5000.5],[2,\"Bob\",null]]"));
    CHECK(contains(r.body, "INDEX RANGE SCAN on emp using pk_emp"));

    // Results larger than maxRows (3 here) are truncated but report the real count.
    r = query(api, "SELECT id FROM emp");
    CHECK(contains(r.body, "\"rowCount\":5,\"truncated\":true,\"rows\":[[1],[2],[3]]"));
    CHECK(contains(r.body, "\"modified\":false"));

    // Syntax error: nothing runs.
    r = query(api, "SELEC * FROM emp");
    CHECK(contains(r.body, "\"ok\":false"));
    CHECK(contains(r.body, "\"errorKind\":\"syntax\""));
    CHECK(contains(r.body, "Syntax error at position 0"));

    // Execution error in statement 2: statement 1 already ran and is reported.
    r = query(api, "INSERT INTO emp VALUES (6,'Fay',1); INSERT INTO emp VALUES (1,'Dup',1); SELECT id FROM emp");
    CHECK(contains(r.body, "\"ok\":false"));
    CHECK(contains(r.body, "\"errorIndex\":1"));
    CHECK(contains(r.body, "\"errorStatement\":\"INSERT\""));
    CHECK(contains(r.body, "Duplicate value 1"));
    CHECK(contains(r.body, "\"message\":\"1 row inserted.\""));
    const QueryResult count = db.execute("SELECT COUNT(*) FROM emp");
    CHECK_EQ(count.rows[0][0], Value::Int(6));

    r = query(api, "   ");
    CHECK(contains(r.body, "The query is empty"));

    r = api.handle(request("GET", "/api/tables"));
    CHECK(contains(r.body, "{\"name\":\"emp\",\"columns\":3,\"rows\":6}"));
    r = api.handle(request("GET", "/api/schema?table=emp"));
    CHECK(contains(r.body, "{\"name\":\"id\",\"type\":\"INT\",\"nullable\":false,\"key\":\"PRI\"}"));
    CHECK(contains(r.body, "{\"name\":\"pk_emp\",\"column\":\"id\",\"unique\":true,\"entries\":6,\"height\":1}"));
    CHECK(contains(r.body, "\"rowCount\":6"));
    r = api.handle(request("GET", "/api/stats"));
    CHECK(contains(r.body, "\"tables\":1"));
    CHECK(contains(r.body, "\"indexes\":1"));
    CHECK(contains(r.body, "\"totalRows\":6"));
    CHECK(contains(r.body, "\"queryErrors\":2"));
    CHECK(contains(r.body, "\"database\":\"main\""));
}

TEST(api_multiple_databases) {
    TestWs ws(mtest::freshDir("web_dbs"));
    WebApi api(ws, {kToken, makeWebDir(), kPort, 100});
    HttpResponse r = query(api, "CREATE DATABASE college; USE college; CREATE TABLE s (id INT);");
    CHECK(contains(r.body, "\"ok\":true"));
    CHECK(contains(r.body, "\"kind\":\"CREATE DATABASE\""));
    CHECK(contains(r.body, "\"kind\":\"USE\""));
    CHECK(contains(r.body, "\"database\":\"college\""));
    r = api.handle(request("GET", "/api/databases"));
    CHECK(contains(r.body, "{\"ok\":true,\"current\":\"college\",\"databases\":[\"main\",\"college\"]}"));
    r = api.handle(request("GET", "/api/tables"));
    CHECK(contains(r.body, "\"name\":\"s\""));
    r = query(api, "SHOW DATABASES");
    CHECK(contains(r.body, "\"columns\":[\"database\",\"current\",\"folder\"]"));
    CHECK(contains(r.body, "\"modified\":false"));
    r = query(api, "USE main");
    r = api.handle(request("GET", "/api/tables"));
    CHECK(!contains(r.body, "\"name\":\"s\""));
}

// A server restart = a new Workspace + WebApi on the same folder. The
// database list must come from disk, and USE must reach the stored data.
TEST(api_databases_survive_a_server_restart) {
    const std::string root = mtest::freshDir("web_restart");
    const std::string web = makeWebDir();
    {
        TestWs ws(root);
        WebApi api(ws, {kToken, web, kPort, 100});
        HttpResponse r = query(api, "CREATE DATABASE college; USE college; CREATE TABLE s (id INT PRIMARY KEY, name TEXT);"
                                    "INSERT INTO s VALUES (7, 'persisted');");
        CHECK(contains(r.body, "\"ok\":true"));
    }  // "server stopped"
    TestWs ws(root);
    WebApi api(ws, {"fedcba9876543210fedcba9876543210", web, kPort, 100});  // new session token
    HttpRequest oldTab = request("GET", "/api/databases");                  // a tab from before the restart
    CHECK_EQ(api.handle(oldTab).status, 401);
    HttpRequest fresh = oldTab;
    fresh.headers["x-minidb-token"] = "fedcba9876543210fedcba9876543210";
    HttpResponse r = api.handle(fresh);
    CHECK(contains(r.body, "\"current\":\"main\",\"databases\":[\"main\",\"college\"]"));
    HttpRequest q = request("POST", "/api/query", "{\"sql\":\"USE college; SELECT name FROM s WHERE id = 7;\"}");
    q.headers["x-minidb-token"] = "fedcba9876543210fedcba9876543210";
    r = api.handle(q);
    CHECK(contains(r.body, "\"ok\":true"));
    CHECK(contains(r.body, "\"rows\":[[\"persisted\"]]"));
    CHECK(contains(r.body, "\"database\":\"college\""));
}

TEST(api_runs_join_queries_through_the_engine) {
    TestWs ws(mtest::freshDir("web_join"));
    WebApi api(ws, {kToken, makeWebDir(), kPort, 100});
    query(api, "CREATE TABLE students (student_id INT PRIMARY KEY, name TEXT, dept_id INT);"
               "CREATE TABLE departments (dept_id INT PRIMARY KEY, dept_name TEXT);"
               "INSERT INTO students VALUES (1, 'Asha', 10), (2, 'Kabir', NULL);"
               "INSERT INTO departments VALUES (10, 'Computer');");
    HttpResponse r = query(api, "SELECT s.name, d.dept_name AS dept FROM students s LEFT JOIN departments d "
                                "ON s.dept_id = d.dept_id ORDER BY s.student_id");
    CHECK(contains(r.body, "\"ok\":true"));
    CHECK(contains(r.body, "\"columns\":[\"s.name\",\"dept\"]"));
    CHECK(contains(r.body, "\"rows\":[[\"Asha\",\"Computer\"],[\"Kabir\",null]]"));  // NULL as JSON null
    CHECK(contains(r.body, "students s LEFT JOIN departments d [hash join]"));
    r = query(api, "SELECT dept_id FROM students s JOIN departments d ON s.dept_id = d.dept_id");
    CHECK(contains(r.body, "\"ok\":false"));
    CHECK(contains(r.body, "is ambiguous"));
}

// ---------------------------------------------------------------------------
// Database selection: every request names the database the page shows.
// ---------------------------------------------------------------------------

namespace {

Value scalar(TestWs& ws, const std::string& sql) { return ws.execute(sql).rows.at(0).at(0); }

HttpResponse queryIn(WebApi& api, const std::string& database, const std::string& sql) {
    return api.handle(request("POST", "/api/query",
                              "{\"sql\":" + jsonString(sql) + ",\"database\":" + jsonString(database) + "}"));
}

std::vector<std::string> tablesOf(TestWs& ws, const std::string& db) {
    const std::string before = ws.currentName();
    ws.use(db);
    std::vector<std::string> names;
    for (const Row& row : ws.execute("SHOW TABLES").rows) names.push_back(row[0].asText());
    ws.use(before);
    return names;
}

}  // namespace

TEST(api_each_request_runs_in_the_database_the_page_shows) {
    TestWs ws(mtest::freshDir("web_select"));
    WebApi api(ws, {kToken, makeWebDir(), kPort, 100});
    ws.executeScript("CREATE DATABASE college; CREATE DATABASE school;"
                     "USE college; CREATE TABLE students (id INT PRIMARY KEY, name TEXT); INSERT INTO students VALUES (1, 'College A');"
                     "USE school;  CREATE TABLE students (id INT PRIMARY KEY, name TEXT); INSERT INTO students VALUES (1, 'School A');"
                     "USE main;");

    // Tab 1 shows "college"; the server is on main -> it switches first.
    HttpResponse r = queryIn(api, "college", "SELECT name FROM students");
    CHECK(contains(r.body, "\"rows\":[[\"College A\"]]"));
    CHECK(contains(r.body, "\"database\":\"college\""));

    // Tab 2 shows "school" and loads its sidebar: the server is now on school.
    r = api.handle(request("GET", "/api/tables?database=school"));
    CHECK(contains(r.body, "\"database\":\"school\""));
    CHECK_EQ(ws.currentName(), std::string("school"));

    // Tab 1 inserts: the row must go to college, not to school.
    r = queryIn(api, "college", "INSERT INTO students VALUES (2, 'College B')");
    CHECK(contains(r.body, "\"ok\":true"));
    CHECK(contains(r.body, "\"database\":\"college\""));
    ws.use("school");
    CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM students"), Value::Int(1));
    ws.use("college");
    CHECK_EQ(scalar(ws, "SELECT COUNT(*) FROM students"), Value::Int(2));

    // Names are case-insensitive, like SQL identifiers.
    r = queryIn(api, "SCHOOL", "SELECT name FROM students");
    CHECK(contains(r.body, "\"rows\":[[\"School A\"]]"));
    // Schema and stats also follow the requested database.
    r = api.handle(request("GET", "/api/schema?table=students&database=college"));
    CHECK(contains(r.body, "\"database\":\"college\"") && contains(r.body, "\"rowCount\":2"));
    r = api.handle(request("GET", "/api/stats?database=main"));
    CHECK(contains(r.body, "\"database\":\"main\""));
    // Without a "database" field the server's current database is used.
    r = api.handle(request("POST", "/api/query", "{\"sql\":\"SHOW TABLES\"}"));
    CHECK(contains(r.body, "\"database\":\"main\""));
}

TEST(api_rejects_missing_invalid_or_locked_databases_without_executing) {
    const std::string root = mtest::freshDir("web_select_errors");
    TestWs ws(root);
    WebApi api(ws, {kToken, makeWebDir(), kPort, 100});
    ws.executeScript("CREATE DATABASE college; CREATE DATABASE tmp; USE college;");

    // A tab still shows "tmp", which another tab dropped.
    ws.executeScript("USE main; DROP DATABASE tmp; USE college;");
    HttpResponse r = queryIn(api, "tmp", "CREATE TABLE must_not_exist (a INT)");
    CHECK_EQ(r.status, 409);
    CHECK(contains(r.body, "\"code\":\"database_missing\""));
    CHECK(contains(r.body, "\"current\":\"college\""));
    CHECK(contains(r.body, "\"databases\":[\"main\",\"college\"]"));
    CHECK(contains(r.body, "Nothing was executed"));
    CHECK(tablesOf(ws, "college").empty() && tablesOf(ws, "main").empty());  // the SQL did not run anywhere

    r = queryIn(api, "../college", "CREATE TABLE must_not_exist (a INT)");
    CHECK_EQ(r.status, 400);
    CHECK(contains(r.body, "\"code\":\"invalid_database\""));
    r = api.handle(request("GET", "/api/tables?database=..%2Fcollege"));
    CHECK_EQ(r.status, 400);

    ws.use("main");
    {
        Database shell((fs::path(root) / "college").string());  // another program holds college
        r = queryIn(api, "college", "CREATE TABLE must_not_exist (a INT)");
        CHECK_EQ(r.status, 409);
        CHECK(contains(r.body, "\"code\":\"database_unavailable\""));
        CHECK(contains(r.body, "already open in another MiniDB program"));
        CHECK_EQ(ws.currentName(), std::string("main"));  // unchanged
    }
    CHECK(tablesOf(ws, "college").empty() && tablesOf(ws, "main").empty());
}

TEST(api_server_restart_resumes_the_selected_database) {
    const std::string root = mtest::freshDir("web_select_restart");
    const std::string web = makeWebDir();
    {
        TestWs ws(root, true);  // as minidb_server does
        WebApi api(ws, {kToken, web, kPort, 100});
        query(api, "CREATE DATABASE college; USE college; CREATE TABLE s (id INT PRIMARY KEY, name TEXT);"
                   "INSERT INTO s VALUES (1, 'kept');");
    }  // server stopped
    TestWs ws(root, true);  // server restarted
    WebApi api(ws, {kToken, web, kPort, 100});
    HttpResponse r = api.handle(request("GET", "/api/databases"));  // a freshly loaded page asks first
    CHECK(contains(r.body, "\"current\":\"college\""));
    r = api.handle(request("POST", "/api/query", "{\"sql\":\"SELECT name FROM s\"}"));
    CHECK(contains(r.body, "\"rows\":[[\"kept\"]]"));
    r = queryIn(api, "main", "SHOW TABLES");  // selecting another database still works
    CHECK(contains(r.body, "\"database\":\"main\""));
    CHECK_EQ(ws.currentName(), std::string("main"));
}

TEST(api_studio_endpoints) {
    std::string dir = mtest::freshDir("web_studio");
    TestWs db(dir);
    WebApi api(db, {kToken, makeWebDir(), kPort, 5000});
    auto post = [&](const std::string& path, const std::string& body) { return api.handle(request("POST", path, body)); };

    std::string ins = "INSERT INTO orders VALUES ";
    for (int i = 0; i < 120; ++i) ins += (i ? ",(" : "(") + std::to_string(i) + "," + std::to_string(i % 9) + ")";
    query(api, "CREATE TABLE customers (id INT PRIMARY KEY, name TEXT);"
               "CREATE TABLE orders (id INT PRIMARY KEY, cust INT REFERENCES customers(id) ON DELETE CASCADE);");
    query(api, "INSERT INTO customers VALUES (0,'a'),(1,'b'),(2,'c'),(3,'d'),(4,'e'),(5,'f'),(6,'g'),(7,'h'),(8,'i')");
    query(api, ins);

    // Visual plan in query results.
    HttpResponse r = query(api, "SELECT * FROM orders WHERE cust = 3");
    CHECK(contains(r.body, "\"plan\":{"));

    // ER diagram data.
    r = api.handle(request("GET", "/api/er"));
    CHECK(contains(r.body, "\"name\":\"orders\""));
    CHECK(contains(r.body, "\"refTable\":\"customers\""));
    CHECK(contains(r.body, "\"onDelete\":\"CASCADE\""));
    CHECK(contains(r.body, "\"pk\":true"));

    // Profiler and index advisor.
    query(api, "SELECT * FROM orders WHERE cust = 4");
    r = api.handle(request("GET", "/api/profile"));
    CHECK(contains(r.body, "WHERE cust = 4"));
    CHECK(contains(r.body, "\"rowsExamined\":120"));
    r = api.handle(request("GET", "/api/recommendations"));
    CHECK(contains(r.body, "\"column\":\"cust\""));
    CHECK(contains(r.body, "CREATE INDEX idx_orders_cust"));

    // Monitoring.
    query(api, "BEGIN; SELECT * FROM customers;");
    r = api.handle(request("GET", "/api/sessions"));
    CHECK(contains(r.body, "\"inTransaction\":true"));
    CHECK(contains(r.body, "\"resource\":\"(write transaction)\""));
    CHECK(contains(r.body, "\"resource\":\"customers\""));
    CHECK(contains(r.body, "\"lockStats\":{"));
    query(api, "ROLLBACK");

    // Export.
    r = post("/api/export", "{\"table\":\"customers\",\"format\":\"csv\"}");
    CHECK(contains(r.body, "\"filename\":\"customers.csv\""));
    CHECK(contains(r.body, "id,name\\r\\n0,a\\r\\n"));
    r = post("/api/export", "{\"sql\":\"SELECT name FROM customers WHERE id = 1\",\"format\":\"json\"}");
    CHECK(contains(r.body, "\\\"name\\\": \\\"b\\\""));
    r = post("/api/export", "{\"sql\":\"DELETE FROM customers\"}");
    CHECK_EQ(r.status, 400);
    CHECK_EQ(query(api, "SELECT COUNT(*) FROM customers").body.find("[[9]]") != std::string::npos, true);

    // Import: all rows or nothing.
    r = post("/api/import", "{\"table\":\"customers\",\"format\":\"csv\",\"data\":\"id,name\\n20,x\\n21,y\\n\"}");
    CHECK(contains(r.body, "\"rows\":2"));
    r = post("/api/import", "{\"table\":\"customers\",\"format\":\"json\",\"data\":\"[{\\\"id\\\":30},{\\\"id\\\":20}]\"}");
    CHECK(contains(r.body, "\"ok\":false"));
    CHECK(contains(r.body, "nothing was imported"));
    CHECK(contains(query(api, "SELECT COUNT(*) FROM customers").body, "[[11]]"));
    r = post("/api/import", "{\"table\":\"nope\",\"data\":\"id\\n1\"}");
    CHECK(contains(r.body, "does not exist"));

    // Backup and restore.
    r = post("/api/backup", "{}");
    CHECK(contains(r.body, "\"ok\":true"));
    r = api.handle(request("GET", "/api/backups"));
    CHECK(contains(r.body, "\"database\":\"main\""));
    const size_t at = r.body.find("\"name\":\"") + 8;
    const std::string name = r.body.substr(at, r.body.find('"', at) - at);
    r = post("/api/restore", "{\"backup\":" + jsonString(name) + ",\"target\":\"restored\"}");
    CHECK(contains(r.body, "\"ok\":true"));
    r = post("/api/restore", "{\"backup\":" + jsonString(name) + ",\"target\":\"restored\"}");
    CHECK(contains(r.body, "already exists"));
    r = api.handle(request("GET", "/api/databases"));
    CHECK(contains(r.body, "\"restored\""));
    CHECK_EQ(api.handle(request("GET", "/api/export")).status, 405);
}

int main() { return mtest::runAll(); }
