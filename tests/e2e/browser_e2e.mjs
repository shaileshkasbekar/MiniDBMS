// End-to-end browser test for MiniDB Studio.
//
// Starts minidb_server on a fresh temporary database, drives a real headless
// Chrome/Edge through the Chrome DevTools Protocol (no npm packages needed),
// types SQL into the editor, clicks "Run Query", and checks the results the
// page displays. Finally it stops the server and reads the data back with the
// minidb.exe CLI to prove the C++ engine stored it.
//
//   node tests/e2e/browser_e2e.mjs [--build build] [--browser path] [--shots dir]

import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..", "..");
const args = Object.fromEntries(
  process.argv.slice(2).reduce((acc, a, i, all) => (a.startsWith("--") ? [...acc, [a.slice(2), all[i + 1]]] : acc), [])
);
const buildDir = path.resolve(root, args.build || "build");
const exe = (name) => path.join(buildDir, process.platform === "win32" ? `${name}.exe` : name);
const shotsDir = path.resolve(root, args.shots || path.join("build", "e2e-screenshots"));
const SERVER_PORT = 8098;
const DEBUG_PORT = 9333;

const browserPath =
  args.browser ||
  [
    "C:/Program Files/Google/Chrome/Application/chrome.exe",
    "C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe",
    "C:/Program Files/Microsoft/Edge/Application/msedge.exe",
    "/usr/bin/google-chrome",
    "/usr/bin/chromium",
  ].find((p) => fs.existsSync(p));

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let passed = 0;
function check(cond, what) {
  if (!cond) throw new Error(`CHECK FAILED: ${what}`);
  passed++;
  console.log(`  ok  ${what}`);
}

async function waitUntil(fn, what, timeoutMs = 8000) {
  const end = Date.now() + timeoutMs;
  let last;
  while (Date.now() < end) {
    try {
      last = await fn();
      if (last) return last;
    } catch (e) {
      last = e;
    }
    await sleep(100);
  }
  throw new Error(`Timed out waiting for: ${what} (last: ${last})`);
}

// ------------------------------------------------------------ CDP client

class Cdp {
  constructor(wsUrl) {
    this.ws = new WebSocket(wsUrl);
    this.nextId = 1;
    this.pending = new Map();
    this.listeners = [];
    this.ws.onmessage = (ev) => {
      const msg = JSON.parse(ev.data);
      if (msg.id && this.pending.has(msg.id)) {
        const { resolve, reject } = this.pending.get(msg.id);
        this.pending.delete(msg.id);
        msg.error ? reject(new Error(msg.error.message)) : resolve(msg.result);
      } else if (msg.method) {
        this.listeners.forEach((l) => l(msg));
      }
    };
  }
  open() {
    return new Promise((resolve, reject) => {
      this.ws.onopen = resolve;
      this.ws.onerror = reject;
    });
  }
  send(method, params = {}) {
    const id = this.nextId++;
    this.ws.send(JSON.stringify({ id, method, params }));
    return new Promise((resolve, reject) => this.pending.set(id, { resolve, reject }));
  }
  async eval(expression) {
    const r = await this.send("Runtime.evaluate", { expression, awaitPromise: true, returnByValue: true });
    if (r.exceptionDetails) throw new Error(`page error: ${r.exceptionDetails.exception?.description || r.exceptionDetails.text}`);
    return r.result.value;
  }
  async click(selector) {
    const box = await this.eval(`(() => { const r = document.querySelector(${JSON.stringify(selector)}).getBoundingClientRect();
      return { x: r.x + r.width / 2, y: r.y + r.height / 2 }; })()`);
    for (const type of ["mousePressed", "mouseReleased"])
      await this.send("Input.dispatchMouseEvent", { type, x: box.x, y: box.y, button: "left", clickCount: 1 });
  }
  async typeInto(selector, text) {
    await this.eval(`(() => { const e = document.querySelector(${JSON.stringify(selector)}); e.focus(); e.select(); })()`);
    await this.send("Input.dispatchKeyEvent", { type: "keyDown", key: "Delete", code: "Delete", windowsVirtualKeyCode: 46 });
    await this.send("Input.dispatchKeyEvent", { type: "keyUp", key: "Delete", code: "Delete", windowsVirtualKeyCode: 46 });
    await this.send("Input.insertText", { text });
  }
  async screenshot(file) {
    const { data } = await this.send("Page.captureScreenshot", { format: "png" });
    fs.writeFileSync(file, Buffer.from(data, "base64"));
    console.log(`  screenshot -> ${path.relative(root, file)}`);
  }
}

// ------------------------------------------------------------------ main

async function main() {
  if (!browserPath) throw new Error("No Chrome/Edge found; pass --browser <path>");
  fs.mkdirSync(shotsDir, { recursive: true });
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "minidb-e2e-"));
  const dataDir = path.join(tmp, "data");
  const children = [];
  let cdp = null;
  const cleanup = () => children.forEach((c) => c.exitCode === null && c.kill());
  process.on("exit", cleanup);

  try {
    // 1. Start the C++ server on a fresh database.
    let serverLog = "";
    const startServer = () => {
      const s = spawn(exe("minidb_server"), ["--data", dataDir, "--port", String(SERVER_PORT), "--web", path.join(root, "web")]);
      children.push(s);
      s.stdout.on("data", (d) => (serverLog += d));
      s.stderr.on("data", (d) => (serverLog += d));
      return s;
    };
    let server = startServer();
    const base = `http://127.0.0.1:${SERVER_PORT}/`;
    await waitUntil(async () => (await fetch(base)).ok, "server to start");
    console.log(`server started (${base})`);

    // 2. Start the headless browser and attach to its page.
    const browser = spawn(browserPath, [
      "--headless=new", `--remote-debugging-port=${DEBUG_PORT}`, `--user-data-dir=${path.join(tmp, "profile")}`,
      "--no-first-run", "--no-default-browser-check", "--disable-gpu", "--window-size=1440,900", "about:blank",
    ]);
    children.push(browser);
    const target = await waitUntil(async () => {
      const list = await (await fetch(`http://127.0.0.1:${DEBUG_PORT}/json/list`)).json();
      return list.find((t) => t.type === "page");
    }, "browser debug endpoint");
    cdp = new Cdp(target.webSocketDebuggerUrl);
    await cdp.open();
    const pageErrors = [];
    cdp.listeners.push((m) => {
      if (m.method === "Runtime.exceptionThrown") pageErrors.push(m.params.exceptionDetails.exception?.description || "exception");
      // Expected: one 401 after the server restart (old token) and one 409 (dropped database).
      if (m.method === "Log.entryAdded" && m.params.entry.level === "error" && !/status of 40[19]/.test(m.params.entry.text))
        pageErrors.push(m.params.entry.text);
      if (m.method === "Runtime.consoleAPICalled" && m.params.type === "error") pageErrors.push(JSON.stringify(m.params.args));
    });
    await cdp.send("Runtime.enable");
    await cdp.send("Log.enable");
    await cdp.send("Page.enable");
    await cdp.send("Emulation.setDeviceMetricsOverride", { width: 1440, height: 900, deviceScaleFactor: 1, mobile: false });
    console.log(`browser: ${path.basename(browserPath)}\n`);

    // 3. Load the dashboard.
    console.log("Dashboard loads and connects:");
    await cdp.send("Page.navigate", { url: base });
    await waitUntil(() => cdp.eval(`document.getElementById("conn").dataset.state === "ok"`), "connected state");
    check(true, "connection indicator shows 'Connected'");
    await waitUntil(() => cdp.eval(`document.getElementById("tableList").textContent.includes("No tables yet")`), "sidebar loaded");
    check(true, "sidebar shows empty database");
    check((await cdp.eval(`document.querySelectorAll("#stats .stat").length`)) >= 10, "statistics panel rendered");

    // 4. Type SQL, click Run, read the real results from the page.
    console.log("\nRun multi-statement SQL through the C++ engine:");
    const sql =
      "CREATE TABLE students (roll_no INT PRIMARY KEY, name TEXT NOT NULL, branch TEXT, cgpa DOUBLE);\n" +
      "INSERT INTO students VALUES (101, 'Aarav', 'CSE', 8.7), (102, 'Diya', 'IT', 9.1), (103, 'Kabir <b>', NULL, 7.45);\n" +
      "SELECT roll_no, name, branch, cgpa FROM students WHERE cgpa > 7 ORDER BY cgpa DESC;";
    await cdp.typeInto("#sql", sql);
    check((await cdp.eval(`document.getElementById("sql").value`)) === sql, "SQL typed into the editor");
    check(
      (await cdp.eval(`[...document.querySelectorAll("#highlight .tok-keyword")].map(e => e.textContent).join(" ")`)).startsWith("CREATE TABLE"),
      "syntax highlighting marks keywords"
    );
    check((await cdp.eval(`document.querySelectorAll("#highlight .tok-string").length`)) >= 5, "syntax highlighting marks strings");
    // The coloured layer must line up exactly with the (transparent) textarea text.
    const widths = await cdp.eval(`(() => {
      const ta = document.getElementById("sql"), s = getComputedStyle(ta);
      const ctx = document.createElement("canvas").getContext("2d");
      ctx.font = s.fontSize + " " + s.fontFamily;
      const line = ta.value.split("\\n")[0];
      const r = document.createRange(), code = document.getElementById("highlight");
      r.setStart(code, 0); r.setEnd(code, 0);
      let len = 0, end = null;
      const walker = document.createTreeWalker(code, NodeFilter.SHOW_TEXT);
      while (walker.nextNode()) { const n = walker.currentNode; if (len + n.length >= line.length) { end = [n, line.length - len]; break; } len += n.length; }
      r.setEnd(end[0], end[1]);
      return { overlay: r.getBoundingClientRect().width, textarea: ctx.measureText(line).width };
    })()`);
    check(Math.abs(widths.overlay - widths.textarea) < 1, `highlight layer aligned with textarea (${widths.overlay.toFixed(1)} vs ${widths.textarea.toFixed(1)} px)`);
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`!!document.querySelector("#resultBody table.grid")`), "result table");
    const grid = await cdp.eval(`({
      headers: [...document.querySelectorAll("#resultBody th")].map(t => t.textContent),
      rows: [...document.querySelectorAll("#resultBody tbody tr")].map(tr => [...tr.children].slice(1).map(td => td.textContent)),
      nullCells: document.querySelectorAll("#resultBody td.null").length,
      injected: document.querySelectorAll("#resultBody b").length,
      tabs: [...document.querySelectorAll("#resultTabs .tab")].map(t => t.textContent),
      rowsMetric: document.getElementById("mRows").textContent,
      timeMetric: document.getElementById("mTime").textContent,
      plan: document.getElementById("mPlan").textContent,
    })`);
    check(JSON.stringify(grid.headers) === JSON.stringify(["#", "roll_no", "name", "branch", "cgpa"]), "result columns displayed");
    check(
      JSON.stringify(grid.rows) ===
        JSON.stringify([["102", "Diya", "IT", "9.1"], ["101", "Aarav", "CSE", "8.7"], ["103", "Kabir <b>", "NULL", "7.45"]]),
      "result rows match engine output (sorted by cgpa DESC)"
    );
    check(grid.nullCells === 1, "NULL rendered as a NULL cell");
    check(grid.injected === 0, "HTML in data is shown as text, not executed");
    check(grid.tabs.join("|") === "1 · CREATE TABLE|2 · INSERT|3 · SELECT", "one tab per statement");
    check(grid.rowsMetric === "3", "rows returned metric");
    check(/ms$/.test(grid.timeMetric), `execution time metric (${grid.timeMetric})`);
    check(grid.plan.startsWith("FULL TABLE SCAN"), "access path metric");
    await cdp.screenshot(path.join(shotsDir, "1-results.png"));

    await cdp.click("#resultTabs .tab:nth-child(2)");
    check((await cdp.eval(`document.querySelector("#resultBody .message-box").textContent`)).includes("3 rows inserted."), "INSERT tab shows engine message");

    // 5. Sidebar lists the new table; clicking shows its schema.
    console.log("\nSidebar and schema inspector:");
    await waitUntil(() => cdp.eval(`!!document.querySelector('.table-item[data-table="students"]')`), "students in sidebar");
    check((await cdp.eval(`document.querySelector('.table-item[data-table="students"] .badge').textContent`)) === "3", "sidebar shows row count");
    await cdp.click('.table-item[data-table="students"]');
    await waitUntil(() => cdp.eval(`!document.getElementById("schemaPanel").hidden && document.querySelectorAll("#schemaBody .schema-cols li").length > 4`), "schema panel");
    const schema = await cdp.eval(`document.getElementById("schemaBody").textContent`);
    check(schema.includes("roll_no") && schema.includes("PRI") && schema.includes("NOT NULL") && schema.includes("pk_students"), "schema shows columns, keys and B+ tree index");

    // 6. Index + EXPLAIN via Ctrl+Enter.
    console.log("\nKeyboard shortcut, index, EXPLAIN:");
    await cdp.typeInto("#sql", "CREATE INDEX idx_cgpa_dummy ON students (roll_no);\nSELECT name FROM students WHERE roll_no = 102;");
    await cdp.send("Input.dispatchKeyEvent", { type: "keyDown", key: "Enter", code: "Enter", windowsVirtualKeyCode: 13, modifiers: 2 });
    await cdp.send("Input.dispatchKeyEvent", { type: "keyUp", key: "Enter", code: "Enter", windowsVirtualKeyCode: 13, modifiers: 2 });
    await waitUntil(() => cdp.eval(`document.getElementById("mPlan").textContent.startsWith("INDEX LOOKUP")`), "index lookup plan");
    check((await cdp.eval(`document.querySelector("#resultBody tbody td:nth-child(2)").textContent`)) === "Diya", "Ctrl+Enter runs query; point lookup result");
    check((await cdp.eval(`document.getElementById("mExamined").textContent`)) === "1", "index lookup examined 1 row");

    // 7. Clear error messages.
    console.log("\nError handling:");
    await cdp.typeInto("#sql", "SELECT * FROM missing_table;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`!document.getElementById("errorBox").hidden`), "error box");
    let err = await cdp.eval(`document.getElementById("errorBox").textContent`);
    check(err.includes("Table 'missing_table' does not exist"), `execution error shown: "${err}"`);
    check(!err.includes("null"), "error box contains no stray 'null' text");

    await cdp.typeInto("#sql", "SELEC name FROM students;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("errorBox").textContent.includes("Syntax error")`), "syntax error");
    err = await cdp.eval(`document.getElementById("errorBox").textContent`);
    check(err.includes("nothing was executed") && err.includes("position 0"), "syntax error shown with position");

    await cdp.typeInto("#sql", "INSERT INTO students VALUES (104, 'Ishita', 'CSE', 8.95);\nINSERT INTO students VALUES (101, 'Dup', 'IT', 5.0);");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("errorBox").textContent.includes("Duplicate")`), "duplicate error");
    err = await cdp.eval(`document.getElementById("errorBox").textContent`);
    check(err.includes("statement 2 of 2") && err.includes("ran successfully"), "multi-statement error explains what ran");
    await cdp.screenshot(path.join(shotsDir, "2-error.png"));

    // 8. History and statistics.
    console.log("\nHistory and statistics:");
    const history = await cdp.eval(`[...document.querySelectorAll("#history .history-item")].map(h => ({ sql: h.querySelector(".h-sql").textContent, fail: !!h.querySelector(".h-dot.fail") }))`);
    check(history.length === 5, `history has 5 entries (${history.length})`);
    check(history[0].fail && history[1].fail && history[2].fail && !history[3].fail, "history marks failed queries");
    await cdp.click("#history li:nth-child(4) .history-item");
    check((await cdp.eval(`document.getElementById("sql").value`)).startsWith("CREATE INDEX"), "clicking history loads the query");
    await waitUntil(() => cdp.eval(`[...document.querySelectorAll("#stats .stat")].some(s => s.textContent === "4Total rows")`), "stats total rows");
    const stats = await cdp.eval(`[...document.querySelectorAll("#stats .stat")].map(s => s.textContent)`);
    check(stats.includes("1Tables") && stats.includes("2B+ tree indexes") && stats.includes("3Failed queries"), `statistics reflect engine (${stats.slice(0, 6).join(", ")})`);

    // 9. Preview rows from the schema panel; check the final layout.
    await cdp.click('.table-item[data-table="students"]');
    await waitUntil(() => cdp.eval(`!!document.querySelector("#schemaBody .btn.primary")`), "preview button");
    await cdp.click("#schemaBody .btn.primary");
    await waitUntil(() => cdp.eval(`document.querySelectorAll("#resultBody tbody tr").length === 4`), "preview rows");
    check(true, "'Preview rows' runs SELECT * and shows 4 rows");
    await cdp.screenshot(path.join(shotsDir, "3-preview.png"));

    // 10. Multiple databases: CREATE DATABASE / USE / SHOW DATABASES and the selector.
    console.log("\nMultiple databases:");
    check((await cdp.eval(`document.getElementById("dbSelect").value`)) === "main", "database selector starts at 'main'");
    await cdp.typeInto("#sql", "CREATE DATABASE college;\nUSE college;\nCREATE TABLE courses (id INT PRIMARY KEY, title TEXT);\nINSERT INTO courses VALUES (1, 'DBMS'), (2, 'Compilers');");
    await cdp.click("#runBtn");
    await waitUntil(
      () => cdp.eval(`document.getElementById("dbSelect").value === "college" && !!document.querySelector('.table-item[data-table="courses"]')`),
      "switch to college"
    );
    check(true, "CREATE DATABASE + USE switched the dashboard to 'college'");
    check(await cdp.eval(`!document.querySelector('.table-item[data-table="students"]')`), "college shows only its own tables");
    check((await cdp.eval(`document.getElementById("dbName").textContent`)) === "college", "sidebar title shows the current database");
    await cdp.eval(`(() => { const s = document.getElementById("dbSelect"); s.value = "main"; s.dispatchEvent(new Event("change")); })()`);
    await waitUntil(
      () => cdp.eval(`document.getElementById("dbName").textContent === "main" && !!document.querySelector('.table-item[data-table="students"]')`),
      "back to main"
    );
    check(true, "selector runs USE main and shows main's tables again");
    await cdp.typeInto("#sql", "SHOW DATABASES;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.querySelector("#resultBody th:nth-child(2)")?.textContent === "database"`), "SHOW DATABASES result");
    const dbRows = await cdp.eval(`[...document.querySelectorAll("#resultBody tbody tr")].map(tr => [...tr.children].slice(1, 3).map(td => td.textContent).join(":"))`);
    check(dbRows.join(",") === "main:*,college:", `SHOW DATABASES lists both, marks current (${dbRows.join(", ")})`);
    await cdp.screenshot(path.join(shotsDir, "5-databases.png"));

    // 10b. JOIN typed in the editor, executed by the C++ engine, shown in the result grid.
    console.log("\nJOIN queries:");
    await cdp.typeInto(
      "#sql",
      "CREATE TABLE branches (branch TEXT, hod TEXT);\nINSERT INTO branches VALUES ('CSE', 'Dr. Rao'), ('ME', 'Dr. Shah');\n" +
        "SELECT s.name, b.hod AS head FROM students s\nLEFT JOIN branches b ON s.branch = b.branch\nORDER BY s.roll_no;"
    );
    check((await cdp.eval(`[...document.querySelectorAll("#highlight .tok-keyword")].map(e => e.textContent).join(" ")`)).includes("LEFT JOIN"),
      "JOIN keywords are highlighted");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("mPlan").textContent.includes("JOIN")`), "join result");
    const joinGrid = await cdp.eval(`({
      headers: [...document.querySelectorAll("#resultBody th")].map(t => t.textContent),
      rows: [...document.querySelectorAll("#resultBody tbody tr")].map(tr => [...tr.children].slice(1).map(td => td.textContent)),
      nulls: document.querySelectorAll("#resultBody td.null").length,
      plan: document.getElementById("mPlan").textContent,
    })`);
    check(JSON.stringify(joinGrid.headers) === JSON.stringify(["#", "s.name", "head"]), "JOIN result columns (qualified name + AS alias)");
    check(
      JSON.stringify(joinGrid.rows) === JSON.stringify([["Aarav", "Dr. Rao"], ["Diya", "NULL"], ["Kabir <b>", "NULL"], ["Ishita", "Dr. Rao"]]),
      "LEFT JOIN rows from the engine, unmatched rows as NULL"
    );
    check(joinGrid.nulls === 2, "NULLs of the outer join shown as NULL cells");
    check(joinGrid.plan === "students s LEFT JOIN branches b [hash join]", `access path shows the join method (${joinGrid.plan})`);
    await cdp.typeInto("#sql", "SELECT branch FROM students s JOIN branches b ON s.branch = b.branch;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("errorBox").textContent.includes("ambiguous")`), "ambiguous error");
    check(true, "ambiguous column in a JOIN shows a clear error");
    await cdp.screenshot(path.join(shotsDir, "6-join.png"));

    // 11. Same table name in two databases, then a server restart while the page stays open.
    console.log("\nIsolation and server restart:");
    await cdp.eval(`(() => { const s = document.getElementById("dbSelect"); s.value = "college"; s.dispatchEvent(new Event("change")); })()`);
    await waitUntil(() => cdp.eval(`document.getElementById("dbName").textContent === "college"`), "switch to college");
    await cdp.typeInto("#sql", "CREATE TABLE students (roll_no INT PRIMARY KEY, name TEXT);\nINSERT INTO students VALUES (101, 'College-only student');\nSELECT roll_no, name FROM students;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.querySelector("#resultBody tbody td:nth-child(3)")?.textContent === "College-only student"`), "college students");
    check((await cdp.eval(`document.querySelectorAll("#resultBody tbody tr").length`)) === 1, "college.students has its own data (1 row; main.students has 4)");

    server.kill();
    await sleep(500);
    server = startServer();
    await waitUntil(async () => (await fetch(base)).ok, "server to restart");
    check(true, "server restarted (the open page now holds an old session token)");
    await cdp.typeInto("#sql", "SELECT roll_no, name FROM students;");
    await cdp.eval(`window.__beforeRestart = true`);  // disappears when the page reloads
    await cdp.click("#runBtn");  // gets 401 -> the page reloads itself with the new token
    await waitUntil(() => cdp.eval(`window.__beforeRestart === undefined`), "automatic page reload", 12000);
    check(true, "page reloaded itself after the 401 (stale session token)");
    await waitUntil(
      () => cdp.eval(`document.getElementById("conn").dataset.state === "ok" && document.getElementById("dbSelect").value === "college"
                      && document.getElementById("dbName").textContent === "college"`),
      "page reconnects and restores college",
      12000
    );
    check(true, "after the restart the page shows 'college', the server's own restored selection");
    check(serverLog.includes("Restored the previously selected database 'college'"), "server log: restored 'college' from its saved selection");
    check(
      (await cdp.eval(`[...document.getElementById("dbSelect").options].map(o => o.value).join(",")`)) === "main,college",
      "database list after restart comes from the backend (main, college)"
    );
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.querySelector("#resultBody tbody td:nth-child(3)")?.textContent === "College-only student"`), "college data after restart");
    check(true, "college.students data is still there after the restart");

    // 12. Refreshing the dashboard keeps the selection (it comes from the server).
    console.log("\nDashboard refresh, other tabs, dropped databases:");
    await cdp.eval(`window.__beforeRefresh = true`);
    await cdp.send("Page.reload");
    await waitUntil(() => cdp.eval(`window.__beforeRefresh === undefined`), "page refresh");
    await waitUntil(() => cdp.eval(`document.getElementById("conn").dataset.state === "ok" && document.getElementById("dbName").textContent === "college"`), "college after refresh");
    check(true, "after F5 the dashboard still shows 'college'");

    // 13. Another tab switches the server to main; this page still shows college,
    //     so its next query must run in college (the request names the database).
    const token = await cdp.eval(`document.querySelector('meta[name="minidb-token"]').content`);
    const otherTab = async (sql) =>
      (await fetch(base + "api/query", { method: "POST", headers: { "X-MiniDB-Token": token, "Content-Type": "application/json" }, body: JSON.stringify({ sql }) })).json();
    // Each tab is its own server session (X-MiniDB-Session header); requests
    // without the header use the shared "default" session.
    const pageSession = await cdp.eval(`sessionStorage.getItem("minidb.session")`);
    const serverCurrent = async (session) =>
      (await (await fetch(base + "api/databases", { headers: { "X-MiniDB-Token": token, ...(session ? { "X-MiniDB-Session": session } : {}) } })).json()).current;
    await otherTab("USE main;");
    check((await serverCurrent()) === "main", "another tab switched its own session to 'main'");
    check((await serverCurrent(pageSession)) === "college", "this tab's session still uses 'college'");
    await cdp.typeInto("#sql", "SELECT roll_no, name FROM students;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("mTime").textContent !== "—" && !!document.querySelector("#resultBody tbody td:nth-child(3)")`), "query result");
    check(
      (await cdp.eval(`document.querySelector("#resultBody tbody td:nth-child(3)").textContent`)) === "College-only student" &&
        (await cdp.eval(`document.querySelectorAll("#resultBody tbody tr").length`)) === 1,
      "this page's query still ran in 'college' (not in main, which the other tab selected)"
    );
    check((await serverCurrent(pageSession)) === "college" && (await cdp.eval(`document.getElementById("dbName").textContent`)) === "college",
      "server and page agree on 'college' afterwards");

    // 14. Another tab cannot drop a database this tab is using (each tab is a
    //     session); once this tab leaves it, the drop works and the list updates.
    await cdp.typeInto("#sql", "CREATE DATABASE tmpdb;\nUSE tmpdb;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("dbName").textContent === "tmpdb"`), "switch to tmpdb");
    const refused = await otherTab("USE main; DROP DATABASE tmpdb;");
    check(!refused.ok && String(refused.error).includes("using it"), `drop refused while this tab uses it: "${refused.error}"`);
    await cdp.typeInto("#sql", "CREATE TABLE should_not_exist (a INT);");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`!!document.querySelector('.table-item[data-table="should_not_exist"]')`), "table created in tmpdb");
    check(true, "this tab's statement ran in its own database 'tmpdb'");
    await cdp.typeInto("#sql", "USE main;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("dbName").textContent === "main"`), "back to main");
    const dropped = await otherTab("DROP DATABASE tmpdb;");
    check(dropped.ok, "another tab can drop 'tmpdb' once no session uses it");
    await cdp.typeInto("#sql", "SHOW TABLES;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`![...document.getElementById("dbSelect").options].some(o => o.value === "tmpdb")`), "page follows server");
    check(true, "'tmpdb' removed from this page's database list");
    const mainTables = await otherTab("SHOW TABLES;");
    check(!JSON.stringify(mainTables.results).includes("should_not_exist"), "the CREATE TABLE did not touch 'main'");
    await cdp.typeInto("#sql", "SELECT COUNT(*) FROM students;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.querySelector("#resultBody tbody td:nth-child(2)")?.textContent === "4"`), "main students count");
    check(true, "main.students still has its own 4 rows (no data mixed between databases)");

    // 15. Studio tools: plan view, ER diagram, profiler, advisor, transactions, backups, monitor.
    console.log("\nStudio tools:");
    const big = Array.from({ length: 120 }, (_, i) => `(${i}, ${i % 6})`).join(", ");
    await cdp.typeInto("#sql", `CREATE TABLE dept (id INT PRIMARY KEY, title TEXT);\nINSERT INTO dept VALUES (0,'a'),(1,'b'),(2,'c'),(3,'d'),(4,'e'),(5,'f');\nCREATE TABLE staff (id INT PRIMARY KEY, dept INT REFERENCES dept(id) ON DELETE CASCADE);\nINSERT INTO staff VALUES ${big};\nSELECT * FROM staff WHERE dept = 3;`);
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.querySelectorAll("#resultBody tbody tr").length === 20 && !document.getElementById("viewSwitch").hidden`), "staff result and plan toggle");
    await cdp.click('#viewSwitch .view-btn[data-view="plan"]');
    await waitUntil(() => cdp.eval(`!!document.querySelector("#resultBody .plan-tree .plan-node")`), "plan tree");
    check((await cdp.eval(`document.querySelector("#resultBody .plan").textContent`)).includes("staff"), "visual query plan shows the operator tree");
    await cdp.screenshot(path.join(shotsDir, "7-plan.png"));
    await cdp.click('#viewSwitch .view-btn[data-view="grid"]');

    const openTool = async (name, ready) => {
      await cdp.click(`.tool-btn[data-tool="${name}"]`);
      await waitUntil(() => cdp.eval(`!document.getElementById("modal").hidden && (${ready})`), `${name} tool`);
    };
    const closeTool = () => cdp.click("#modalClose");

    await openTool("er", `!!document.querySelector("#modalBody svg.er .er-link")`);
    check((await cdp.eval(`document.querySelectorAll("#modalBody .er-table").length`)) >= 3, "ER diagram draws tables and FK links");
    await cdp.screenshot(path.join(shotsDir, "8-er.png"));
    await closeTool();

    await openTool("profile", `document.querySelector("#modalBody").textContent.includes("WHERE dept = 3")`);
    check(true, "profiler lists the executed statements");
    await closeTool();

    await openTool("advisor", `document.querySelector("#modalBody").textContent.includes("staff.dept")`);
    await cdp.click("#modalBody .rec .btn.primary");
    await waitUntil(() => cdp.eval(`document.getElementById("resultBody").textContent.includes("Index")`), "index created");
    check(true, "index advisor suggests staff.dept and creates it with one click");
    await closeTool();

    await cdp.click("#beginBtn");
    await waitUntil(() => cdp.eval(`!document.getElementById("txnState").hidden && !document.getElementById("commitBtn").disabled`), "transaction open");
    await cdp.typeInto("#sql", "DELETE FROM staff;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("resultBody").textContent.includes("deleted")`), "delete in txn");
    await openTool("monitor", `document.querySelector("#modalBody").textContent.includes("(write transaction)")`);
    check(true, "monitor shows this tab's transaction and its locks");
    await closeTool();
    await cdp.click("#rollbackBtn");
    await waitUntil(() => cdp.eval(`document.getElementById("txnState").hidden`), "rolled back");
    await cdp.typeInto("#sql", "SELECT COUNT(*) FROM staff;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`document.querySelector("#resultBody tbody td:nth-child(2)")?.textContent === "120"`), "rows back");
    check(true, "BEGIN / ROLLBACK buttons undo the DELETE");

    await openTool("backup", `!!document.querySelector("#modalBody .btn.primary")`);
    await cdp.click("#modalBody .btn.primary");
    await waitUntil(() => cdp.eval(`document.querySelectorAll("#modalBody tbody tr").length >= 1`), "backup listed");
    check(true, "backup created from the Studio");
    await closeTool();

    await openTool("io", `!!document.getElementById("exTable")`);
    check(true, "import / export panel lists the tables");
    await closeTool();

    await cdp.typeInto("#sql", "SELECT *\nFROM staff\nWHERE dept = = 3;");
    await cdp.click("#runBtn");
    await waitUntil(() => cdp.eval(`!!document.querySelector("#errorBox .err-snippet")`), "caret snippet");
    const where = await cdp.eval(`document.querySelector("#errorBox .err-where").textContent`);
    check(where.includes("Line 3"), `syntax error points at the line (${where})`);

    await cdp.send("Emulation.setDeviceMetricsOverride", { width: 420, height: 900, deviceScaleFactor: 1, mobile: true });
    await sleep(300);
    check((await cdp.eval(`document.documentElement.scrollWidth <= 420`)), "no horizontal page scroll at phone width");
    await cdp.screenshot(path.join(shotsDir, "4-mobile.png"));

    check(pageErrors.length === 0, `no JavaScript or CSP errors in the page${pageErrors.length ? ": " + pageErrors.join("; ") : ""}`);

    // 10. Stop the server and read the data with the CLI: proof it is in the C++ engine's files.
    console.log("\nPersistence through the C++ engine:");
    server.kill();
    await sleep(500);
    const cli = execFileSync(exe("minidb"), [dataDir, "-e", "SELECT roll_no, name FROM students ORDER BY roll_no;"]).toString();
    check(cli.includes("Aarav") && cli.includes("Ishita") && !cli.includes("Dup") && cli.includes("4 rows in set"), "minidb.exe CLI reads the rows written from the browser");
    const cli2 = execFileSync(exe("minidb"), [dataDir, "-e", "USE college; SELECT title FROM courses ORDER BY id;"]).toString();
    check(cli2.includes("DBMS") && cli2.includes("Compilers"), "CLI reads the 'college' database created from the browser");

    console.log(`\nALL ${passed} BROWSER CHECKS PASSED`);
  } catch (e) {
    console.error(`\nE2E FAILED: ${e.message}`);
    process.exitCode = 1;
    if (cdp) {
      try {
        const st = await cdp.eval(`({ db: document.getElementById("dbName").textContent,
          conn: document.getElementById("connText").textContent,
          error: document.getElementById("errorBox").hidden ? null : document.getElementById("errorBox").textContent,
          history: [...document.querySelectorAll("#history .h-sql")].slice(0, 3).map(h => h.textContent) })`);
        console.error("page state at failure:", JSON.stringify(st, null, 1));
      } catch {
        /* page not reachable */
      }
    }
  } finally {
    cleanup();
    await sleep(500);
    try {
      fs.rmSync(tmp, { recursive: true, force: true });
    } catch {
      /* the browser may still hold profile files briefly */
    }
  }
}

main();
