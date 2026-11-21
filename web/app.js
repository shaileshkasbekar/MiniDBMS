// MiniDB Studio frontend.
// Talks to minidb_server's JSON API; every query is executed by the C++ engine.
// All database values are inserted with textContent (never as HTML).
"use strict";

(() => {
  const TOKEN = document.querySelector('meta[name="minidb-token"]').content;
  const HISTORY_KEY = "minidb.history";
  const DRAFT_KEY = "minidb.draft";
  const AUTO_RELOAD_FLAG = "minidb.autoReloaded";
  // Server error codes meaning "the database this page expects is not usable".
  const DATABASE_ERRORS = ["database_missing", "database_unavailable", "invalid_database"];
  // The selected database now lives only on the server; drop the old browser copy.
  try {
    localStorage.removeItem("minidb.lastDatabase");
  } catch {
    /* storage unavailable */
  }
  const HISTORY_MAX = 50;

  const $ = (id) => document.getElementById(id);
  const editor = $("sql");
  const highlightEl = $("highlight");
  const gutter = $("gutter");

  const state = {
    results: [],
    activeResult: 0,
    selectedTable: null,
    database: null,
    running: false,
  };

  // ------------------------------------------------------------ utilities

  /** Creates an element. `props` may hold className, text, title, dataset, attrs, on{Event}. */
  function el(tag, props = {}, children = []) {
    const node = document.createElement(tag);
    for (const [key, value] of Object.entries(props)) {
      if (value === undefined || value === null) continue;
      if (key === "className") node.className = value;
      else if (key === "text") node.textContent = value;
      else if (key === "dataset") Object.assign(node.dataset, value);
      else if (key === "attrs") for (const [a, v] of Object.entries(value)) node.setAttribute(a, v);
      else if (key.startsWith("on")) node.addEventListener(key.slice(2).toLowerCase(), value);
      else node[key] = value;
    }
    for (const child of [].concat(children)) {
      if (child === null || child === undefined || child === false) continue;
      node.append(child instanceof Node ? child : document.createTextNode(String(child)));
    }
    return node;
  }

  function formatMs(ms) {
    if (ms === undefined || ms === null || Number.isNaN(ms)) return "—";
    if (ms < 1) return `${ms.toFixed(3)} ms`;
    if (ms < 1000) return `${ms.toFixed(2)} ms`;
    return `${(ms / 1000).toFixed(2)} s`;
  }

  function formatBytes(n) {
    if (n < 1024) return `${n} B`;
    if (n < 1024 * 1024) return `${(n / 1024).toFixed(1)} KB`;
    return `${(n / 1024 / 1024).toFixed(2)} MB`;
  }

  function formatDuration(sec) {
    sec = Math.floor(sec);
    if (sec < 60) return `${sec}s`;
    if (sec < 3600) return `${Math.floor(sec / 60)}m ${sec % 60}s`;
    return `${Math.floor(sec / 3600)}h ${Math.floor((sec % 3600) / 60)}m`;
  }

  const plural = (n, word) => `${n.toLocaleString()} ${word}${n === 1 ? "" : "s"}`;

  function storageGet(key, fallback) {
    try {
      const raw = localStorage.getItem(key);
      return raw === null ? fallback : JSON.parse(raw);
    } catch {
      return fallback;
    }
  }
  function storageSet(key, value) {
    try {
      localStorage.setItem(key, JSON.stringify(value));
    } catch {
      /* storage may be unavailable (private mode); ignore */
    }
  }

  // ------------------------------------------------------------ API client

  class ApiError extends Error {
    constructor(message, status, code) {
      super(message);
      this.status = status;
      this.code = code;
    }
  }

  // Every request names the database this page is showing. The server
  // validates it and switches to it before doing anything, so a query can
  // never run in a different database than the one on screen (for example
  // after another tab ran USE). /api/databases is the exception: it only reports.
  async function api(path, options = {}) {
    let url = path;
    let body = options.body;
    if (state.database && path !== "/api/databases") {
      if (body) body = { ...body, database: state.database };
      else url += (url.includes("?") ? "&" : "?") + "database=" + encodeURIComponent(state.database);
    }
    let response;
    try {
      response = await fetch(url, {
        method: options.method || "GET",
        headers: { "X-MiniDB-Token": TOKEN, ...(body ? { "Content-Type": "application/json" } : {}) },
        body: body ? JSON.stringify(body) : undefined,
        cache: "no-store",
      });
    } catch {
      setConnection("error", "Disconnected — is minidb_server running?");
      throw new ApiError("Cannot reach the MiniDB server. Start it with server.bat and reload this page.", 0);
    }
    let data = null;
    try {
      data = await response.json();
    } catch {
      throw new ApiError(`Server returned an invalid response (HTTP ${response.status}).`, response.status);
    }
    if (response.status === 401) {
      // The server was restarted, so this page's session token is old. Reload
      // once to get the new token (draft SQL and history are kept in storage).
      if (!sessionFlag(AUTO_RELOAD_FLAG)) {
        sessionFlag(AUTO_RELOAD_FLAG, true);
        setConnection("pending", "Server restarted — reconnecting…");
        location.reload();
      } else {
        setConnection("error", "Session expired — reload the page");
      }
      throw new ApiError(data.error || "Session expired. Reload the page.", 401);
    }
    sessionFlag(AUTO_RELOAD_FLAG, false);
    if (data && DATABASE_ERRORS.includes(data.code)) {
      // The database this page showed is gone or unavailable: nothing ran.
      // Show what the server is really using now.
      setConnection("ok", "Connected to C++ engine");
      setActiveDatabase(data.current, data.databases);
      refreshTables();
      refreshStats();
      throw new ApiError(data.error, response.status, data.code);
    }
    if (!response.ok) throw new ApiError(data.error || `HTTP ${response.status}`, response.status);
    setConnection("ok", "Connected to C++ engine");
    // The server reports which database it actually used: mirror it.
    if (typeof data.database === "string") setActiveDatabase(data.database);
    return data;
  }

  /** Reads (one argument) or sets (two arguments) a per-tab flag; never throws. */
  function sessionFlag(key, value) {
    try {
      if (value === undefined) return sessionStorage.getItem(key) === "1";
      if (value) sessionStorage.setItem(key, "1");
      else sessionStorage.removeItem(key);
    } catch {
      /* storage unavailable */
    }
    return false;
  }

  function setConnection(stateName, text) {
    $("conn").dataset.state = stateName;
    $("connText").textContent = text;
  }

  // ------------------------------------------------------- syntax highlighting

  const KEYWORDS = new Set(
    ("select from where insert into values update set delete create drop table index on primary key not null " +
      "and or is between order by asc desc limit unique show tables indexes describe explain if exists " +
      "database databases use join inner left right full outer cross as natural")
      .split(" ")
  );
  const TYPES = new Set("int integer bigint smallint double float real decimal numeric text varchar char string".split(" "));
  const FUNCS = new Set("count sum avg min max".split(" "));
  const TOKEN_RE =
    /(--[^\n]*)|('(?:[^']|'')*'?)|(\d+(?:\.\d+)?(?:[eE][+-]?\d+)?|\.\d+)|([A-Za-z_][A-Za-z0-9_]*)|(<=|>=|!=|<>|[=<>+\-*/])|([(),;.])|(\s+)|([^])/g;

  const escapeHtml = (s) => s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");

  /** Returns highlighted HTML. Every token is HTML-escaped before wrapping. */
  function highlightSql(src) {
    let html = "";
    TOKEN_RE.lastIndex = 0;
    let m;
    while ((m = TOKEN_RE.exec(src)) !== null) {
      const text = escapeHtml(m[0]);
      let cls = null;
      if (m[1]) cls = "comment";
      else if (m[2]) cls = "string";
      else if (m[3]) cls = "number";
      else if (m[4]) {
        const lower = m[4].toLowerCase();
        if (KEYWORDS.has(lower)) cls = "keyword";
        else if (TYPES.has(lower)) cls = "type";
        else if (FUNCS.has(lower) && /^\s*\(/.test(src.slice(TOKEN_RE.lastIndex))) cls = "func";
      } else if (m[5]) cls = "op";
      html += cls ? `<span class="tok-${cls}">${text}</span>` : text;
    }
    // A trailing newline needs a character after it, or the last line collapses.
    return html + (src.endsWith("\n") || src === "" ? " " : "");
  }

  function refreshEditor() {
    highlightEl.innerHTML = highlightSql(editor.value);
    const lines = editor.value.split("\n").length;
    let nums = "";
    for (let i = 1; i <= lines; i++) nums += i + "\n";
    gutter.textContent = nums;
    syncScroll();
    storageSet(DRAFT_KEY, editor.value);
  }

  function syncScroll() {
    highlightEl.parentElement.scrollTop = editor.scrollTop;
    highlightEl.parentElement.scrollLeft = editor.scrollLeft;
    gutter.scrollTop = editor.scrollTop;
  }

  function setEditor(text, focus = true) {
    editor.value = text;
    refreshEditor();
    if (focus) {
      editor.focus();
      editor.setSelectionRange(text.length, text.length);
    }
  }

  editor.addEventListener("input", refreshEditor);
  editor.addEventListener("scroll", syncScroll);
  editor.addEventListener("keydown", (e) => {
    if ((e.ctrlKey || e.metaKey) && e.key === "Enter") {
      e.preventDefault();
      runQuery();
    } else if (e.key === "Tab" && !e.shiftKey) {
      e.preventDefault();
      const { selectionStart: s, selectionEnd: t } = editor;
      editor.setRangeText("  ", s, t, "end");
      refreshEditor();
    }
  });

  // --------------------------------------------------------------- run query

  function sqlToRun() {
    const { selectionStart: s, selectionEnd: t, value } = editor;
    const selected = value.slice(s, t);
    return selected.trim() ? selected : value;
  }

  async function runQuery(sqlOverride) {
    if (state.running) return;
    const sql = (typeof sqlOverride === "string" ? sqlOverride : sqlToRun()).trim();
    if (!sql) {
      showError({ title: "Nothing to run", message: "Type a SQL statement in the editor first." });
      return;
    }
    state.running = true;
    $("runBtn").disabled = true;
    $("runLabel").textContent = "Running…";
    const started = performance.now();
    let data;
    try {
      data = await api("/api/query", { method: "POST", body: { sql } });
    } catch (err) {
      showError({
        title: DATABASE_ERRORS.includes(err.code) ? `Database not available — now showing '${state.database}'` : "Request failed",
        message: err.message,
      });
      addHistory({ sql, ok: false, error: err.message, rows: 0, timeMs: null });
      return;
    } finally {
      state.running = false;
      $("runBtn").disabled = false;
      $("runLabel").textContent = "Run Query";
    }
    data.roundTripMs = performance.now() - started;
    renderResponse(data);

    const lastSet = [...data.results].reverse().find((r) => r.hasResultSet);
    addHistory({
      sql,
      ok: data.ok,
      error: data.error,
      rows: lastSet ? lastSet.rowCount : data.results.reduce((n, r) => n + r.rowsAffected, 0),
      rowsLabel: lastSet ? "rows" : "affected",
      timeMs: data.totalTimeMs,
    });
    if (data.modified || !data.ok) refreshTables();
    refreshDatabases();
    refreshStats();
  }

  // --------------------------------------------------------------- databases

  /**
   * Shows `name` as the active database (the value the server reported).
   * When it changes, the schema panel of the previous database is closed.
   */
  function setActiveDatabase(name, databases) {
    const changed = name !== state.database;
    state.database = name;
    $("dbName").textContent = name;
    const select = $("dbSelect");
    if (databases) select.replaceChildren(...databases.map((n) => el("option", { value: n, text: n })));
    if (![...select.options].some((o) => o.value === name)) select.append(el("option", { value: name, text: name }));
    select.value = name;
    if (changed) {
      state.selectedTable = null;
      $("schemaPanel").hidden = true;
    }
    return changed;
  }

  // The server is the only source of truth for the active database (it
  // remembers it across restarts); the page simply shows what it reports.
  async function refreshDatabases() {
    let data;
    try {
      data = await api("/api/databases");
    } catch {
      return;  // the connection indicator already shows the problem
    }
    setActiveDatabase(data.current, data.databases);
  }

  $("dbSelect").addEventListener("change", (e) => {
    const name = e.target.value;
    if (name && name !== state.database) runQuery(`USE ${name};`);
  });

  // ----------------------------------------------------------------- results

  function renderResponse(data) {
    state.results = data.results;
    $("errorBox").hidden = true;

    if (!data.ok) {
      const n = data.statementCount || 1;
      const where =
        data.errorKind === "syntax"
          ? "Syntax error — nothing was executed"
          : n > 1
          ? `Error in statement ${data.errorIndex + 1} of ${n} (${data.errorStatement})`
          : `Error executing ${data.errorStatement || "statement"}`;
      showError({
        title: where,
        message: data.error,
        note:
          data.errorIndex > 0 && data.errorKind !== "syntax"
            ? `The ${plural(data.errorIndex, "statement")} before it ran successfully; later statements were skipped.`
            : null,
      });
    }

    renderTabs();
    const lastSet = data.results.map((r) => r.hasResultSet).lastIndexOf(true);
    selectResult(lastSet >= 0 ? lastSet : data.results.length - 1);

    // Summary metrics: total engine time, rows of the shown result.
    $("mTime").textContent = formatMs(data.totalTimeMs);
    $("mTime").title = `Engine time ${formatMs(data.totalTimeMs)} · round trip ${formatMs(data.roundTripMs)}`;
    if (!data.results.length) {
      $("mRows").textContent = "—";
      $("mExamined").textContent = "—";
      $("mPlan").textContent = "—";
      $("resultBody").replaceChildren(el("div", { className: "empty", text: "No results." }));
    }
  }

  function renderTabs() {
    const tabs = $("resultTabs");
    tabs.replaceChildren();
    if (state.results.length < 2) return;
    state.results.forEach((r, i) => {
      tabs.append(
        el("button", {
          className: "tab",
          text: `${i + 1} · ${r.kind}`,
          attrs: { role: "tab" },
          onClick: () => selectResult(i),
        })
      );
    });
  }

  function selectResult(index) {
    if (index < 0 || index >= state.results.length) return;
    state.activeResult = index;
    [...$("resultTabs").children].forEach((tab, i) => tab.classList.toggle("active", i === index));
    const r = state.results[index];
    $("mRows").textContent = r.hasResultSet ? r.rowCount.toLocaleString() : `${r.rowsAffected.toLocaleString()} affected`;
    $("mExamined").textContent = r.accessPath ? r.rowsExamined.toLocaleString() : "—";
    $("mPlan").textContent = r.accessPath || "—";
    $("mPlan").title = r.accessPath || "";
    $("resultBody").replaceChildren(r.hasResultSet ? renderGrid(r) : renderMessage(r));
  }

  function renderGrid(r) {
    const frag = document.createDocumentFragment();
    if (!r.rows.length) {
      frag.append(el("div", { className: "empty", text: "The query returned no rows." }));
    }
    // A column is right-aligned when all of its non-NULL values are numbers.
    const numeric = r.columns.map((_, c) => {
      const values = r.rows.map((row) => row[c]).filter((v) => v !== null);
      return values.length > 0 && values.every((v) => typeof v === "number");
    });
    const thead = el("thead", {}, el("tr", {}, [
      el("th", { className: "rownum", text: "#" }),
      ...r.columns.map((c, i) => el("th", { className: numeric[i] ? "num" : undefined, text: c })),
    ]));
    const tbody = el("tbody");
    r.rows.forEach((row, i) => {
      const tr = el("tr", {}, el("td", { className: "rownum", text: String(i + 1) }));
      row.forEach((v) => {
        if (v === null) tr.append(el("td", { className: "null", text: "NULL" }));
        else if (typeof v === "number") tr.append(el("td", { className: "num", text: String(v) }));
        else tr.append(el("td", { text: v, title: v.length > 40 ? v : undefined }));
      });
      tbody.append(tr);
    });
    if (r.rows.length) frag.append(el("table", { className: "grid" }, [thead, tbody]));
    if (r.truncated) {
      frag.append(
        el("div", {
          className: "notice",
          text: `Showing the first ${r.rows.length.toLocaleString()} of ${r.rowCount.toLocaleString()} rows. Add a LIMIT or WHERE clause to narrow the result.`,
        })
      );
    }
    return frag;
  }

  function renderMessage(r) {
    return el("div", { className: "message-box" }, [
      el("span", { className: "check", text: "✓" }),
      el("div", {}, [el("div", { className: "kind", text: `${r.kind} · ${formatMs(r.timeMs)}` }), el("div", { text: r.message })]),
    ]);
  }

  function showError({ title, message, note }) {
    const box = $("errorBox");
    box.replaceChildren(el("div", { className: "err-title", text: title }), el("div", { className: "err-msg", text: message }));
    if (note) box.append(el("div", { className: "err-note", text: note }));
    box.hidden = false;
    if (!state.results.length) $("resultBody").replaceChildren();
  }

  // ------------------------------------------------------------ tables & schema

  async function refreshTables() {
    const list = $("tableList");
    let data;
    try {
      data = await api("/api/tables");
    } catch (err) {
      list.replaceChildren(el("li", { className: "muted", text: err.message }));
      return;
    }
    list.replaceChildren();
    if (!data.tables.length) {
      list.append(el("li", { className: "muted", text: "No tables yet. Try CREATE TABLE …" }));
    }
    for (const t of data.tables) {
      list.append(
        el(
          "li",
          {},
          el(
            "button",
            {
              className: "table-item" + (t.name === state.selectedTable ? " active" : ""),
              dataset: { table: t.name },
              title: `${t.columns} columns, ${t.rows} rows`,
              onClick: () => showSchema(t.name),
            },
            [el("span", { className: "t-icon", text: "▦" }), el("span", { className: "t-name", text: t.name }), el("span", { className: "badge", text: t.rows.toLocaleString() })]
          )
        )
      );
    }
    if (state.selectedTable) {
      if (data.tables.some((t) => t.name === state.selectedTable)) showSchema(state.selectedTable, false);
      else closeSchema();
    }
  }

  async function showSchema(name, scroll = true) {
    state.selectedTable = name;
    document.querySelectorAll(".table-item").forEach((b) => b.classList.toggle("active", b.dataset.table === name));
    let s;
    try {
      s = await api(`/api/schema?table=${encodeURIComponent(name)}`);
    } catch (err) {
      $("schemaBody").replaceChildren(el("div", { className: "muted", text: err.message }));
      $("schemaPanel").hidden = false;
      return;
    }
    $("schemaTitle").textContent = `Schema · ${s.table}`;
    const cols = el("ul", { className: "schema-cols" });
    for (const c of s.columns) {
      cols.append(
        el("li", {}, [
          el("span", { className: "c-name", text: c.name }),
          el("span", { className: "badge teal", text: c.type }),
          c.key ? el("span", { className: "badge green", text: c.key, title: { PRI: "Primary key", UNI: "Unique index", MUL: "Indexed" }[c.key] }) : null,
          c.nullable ? null : el("span", { className: "badge dim", text: "NOT NULL" }),
        ])
      );
    }
    const idx = el("ul", { className: "schema-cols" });
    for (const i of s.indexes) {
      idx.append(
        el("li", { title: `B+ tree: ${i.entries} entries, height ${i.height}` }, [
          el("span", { className: "c-name", text: `${i.name} (${i.column})` }),
          i.unique ? el("span", { className: "badge green", text: "UNIQUE" }) : null,
          el("span", { className: "badge", text: `h${i.height}` }),
        ])
      );
    }
    if (!s.indexes.length) idx.append(el("li", { className: "muted", text: "No indexes" }));

    $("schemaBody").replaceChildren(
      el("div", { className: "schema-meta", text: `${plural(s.columns.length, "column")} · ${plural(s.rowCount, "row")}` }),
      cols,
      el("div", { className: "schema-sub", text: "Indexes (B+ tree)" }),
      idx,
      el("div", { className: "schema-actions" }, [
        el("button", {
          className: "btn small primary",
          text: "Preview rows",
          onClick: () => {
            const q = `SELECT * FROM ${s.table} LIMIT 100;`;
            setEditor(q);
            runQuery(q);
          },
        }),
        el("button", { className: "btn small", text: "Insert template", onClick: () => setEditor(insertTemplate(s)) }),
      ])
    );
    $("schemaPanel").hidden = false;
    if (scroll) $("schemaPanel").scrollIntoView({ block: "nearest", behavior: "smooth" });
  }

  function insertTemplate(s) {
    const sample = { INT: "0", DOUBLE: "0.0", TEXT: "'text'" };
    return `INSERT INTO ${s.table} (${s.columns.map((c) => c.name).join(", ")})\nVALUES (${s.columns.map((c) => sample[c.type] || "NULL").join(", ")});`;
  }

  function closeSchema() {
    state.selectedTable = null;
    $("schemaPanel").hidden = true;
    document.querySelectorAll(".table-item").forEach((b) => b.classList.remove("active"));
  }

  // ------------------------------------------------------------- statistics

  async function refreshStats() {
    let s;
    try {
      s = await api("/api/stats");
    } catch (err) {
      $("stats").replaceChildren(el("div", { className: "muted", text: err.message }));
      return;
    }
    $("dataDir").textContent = s.dataDir;
    const lookups = s.cacheHits + s.diskReads;
    const hitRatio = lookups ? `${((100 * s.cacheHits) / lookups).toFixed(1)}%` : "—";
    const items = [
      ["Tables", s.tables.toLocaleString(), true],
      ["Total rows", s.totalRows.toLocaleString(), true],
      ["B+ tree indexes", s.indexes.toLocaleString()],
      ["Size on disk", formatBytes(s.diskBytes)],
      ["Queries run", s.queriesExecuted.toLocaleString()],
      ["Failed queries", s.queryErrors.toLocaleString()],
      ["Cache hit ratio", hitRatio],
      ["Page size", formatBytes(s.pageSize)],
      ["Disk page reads", s.diskReads.toLocaleString()],
      ["Disk page writes", s.diskWrites.toLocaleString()],
      ["Server uptime", formatDuration(s.uptimeSec)],
      ["Databases", s.databases.toLocaleString()],
    ];
    $("stats").replaceChildren(
      ...items.map(([label, value, accent]) =>
        el("div", { className: "stat" }, [el("div", { className: "stat-value" + (accent ? " accent" : ""), text: value, title: value }), el("div", { className: "stat-label", text: label })])
      )
    );
  }

  // ---------------------------------------------------------------- history

  function addHistory(entry) {
    const items = storageGet(HISTORY_KEY, []);
    items.unshift({ ...entry, at: Date.now() });
    storageSet(HISTORY_KEY, items.slice(0, HISTORY_MAX));
    renderHistory();
  }

  function renderHistory() {
    const items = storageGet(HISTORY_KEY, []);
    const list = $("history");
    list.replaceChildren();
    if (!items.length) {
      list.append(el("li", { className: "muted", text: "Queries you run appear here. Click one to load it." }));
      return;
    }
    for (const h of items) {
      const time = new Date(h.at).toLocaleTimeString();
      const n = h.rows || 0;
      const count = h.rowsLabel === "affected" ? `${n.toLocaleString()} affected` : plural(n, "row");
      const detail = h.ok ? `${count} · ${formatMs(h.timeMs)}` : "failed";
      list.append(
        el(
          "li",
          {},
          el(
            "button",
            {
              className: "history-item",
              title: h.ok ? "Click to load · double-click to run" : `Error: ${h.error}`,
              onClick: () => setEditor(h.sql),
              onDblclick: () => {
                setEditor(h.sql);
                runQuery(h.sql);
              },
            },
            [el("div", { className: "h-sql", text: h.sql }), el("div", { className: "h-meta" }, [el("span", { className: "h-dot" + (h.ok ? "" : " fail") }), el("span", { text: `${time} · ${detail}` })])]
          )
        )
      );
    }
  }

  // --------------------------------------------------------------- examples

  const EXAMPLES = [
    ["Show tables", "SHOW TABLES;"],
    ["Create & use a database", "CREATE DATABASE IF NOT EXISTS college;\nUSE college;\nSHOW DATABASES;"],
    [
      "JOIN: create demo tables",
      "-- Creates a separate 'joindemo' database so your own tables are not touched.\n" +
        "CREATE DATABASE IF NOT EXISTS joindemo;\nUSE joindemo;\n" +
        "CREATE TABLE departments (dept_id INT PRIMARY KEY, dept_name TEXT);\n" +
        "INSERT INTO departments VALUES (10, 'Computer'), (20, 'Mechanical'), (30, 'Civil');\n" +
        "CREATE TABLE students (student_id INT PRIMARY KEY, name TEXT, dept_id INT);\n" +
        "INSERT INTO students VALUES (1, 'Asha', 10), (2, 'Ravi', 20), (3, 'Meera', 10), (4, 'Kabir', NULL);\n" +
        "CREATE TABLE employees (employee_id INT PRIMARY KEY, name TEXT, manager_id INT);\n" +
        "INSERT INTO employees VALUES (1, 'Director', NULL), (2, 'Manager', 1), (3, 'Engineer', 2);",
    ],
    ["INNER JOIN", "SELECT s.name, d.dept_name\nFROM students s\nINNER JOIN departments d ON s.dept_id = d.dept_id;"],
    ["LEFT JOIN", "SELECT s.name, d.dept_name\nFROM students s\nLEFT JOIN departments d ON s.dept_id = d.dept_id;"],
    ["RIGHT JOIN", "SELECT s.name, d.dept_name\nFROM students s\nRIGHT JOIN departments d ON s.dept_id = d.dept_id;"],
    ["FULL OUTER JOIN", "SELECT s.name, d.dept_name\nFROM students s\nFULL OUTER JOIN departments d ON s.dept_id = d.dept_id;"],
    ["CROSS JOIN", "SELECT s.name, d.dept_name\nFROM students s\nCROSS JOIN departments d;"],
    ["Self JOIN", "SELECT e.name, m.name AS manager_name\nFROM employees e\nLEFT JOIN employees m ON e.manager_id = m.employee_id;"],
    ["Create a demo table", "CREATE TABLE IF NOT EXISTS products (\n  id INT PRIMARY KEY,\n  name TEXT NOT NULL,\n  category TEXT,\n  price DOUBLE,\n  stock INT\n);"],
    [
      "Insert demo rows",
      "INSERT INTO products VALUES\n  (1, 'Laptop', 'Electronics', 65999.0, 12),\n  (2, 'Mouse', 'Electronics', 799.0, 150),\n  (3, 'Desk', 'Furniture', 8499.5, 7),\n  (4, 'Chair', 'Furniture', 4299.0, 0),\n  (5, 'Notebook', 'Stationery', 60.0, 500);",
    ],
    ["Filter + sort", "SELECT name, price, stock\nFROM products\nWHERE price > 500 AND stock > 0\nORDER BY price DESC;"],
    ["Aggregates", "SELECT COUNT(*), AVG(price), MIN(price), MAX(price), SUM(stock) FROM products;"],
    ["Index + EXPLAIN", "CREATE INDEX idx_stock ON products (stock);\nEXPLAIN SELECT * FROM products WHERE stock BETWEEN 1 AND 100;"],
    ["Update", "UPDATE products SET stock = stock + 10 WHERE stock = 0;"],
    ["Delete", "DELETE FROM products WHERE category = 'Stationery';"],
    ["Describe a table", "DESCRIBE products;"],
  ];
  for (const [label, sql] of EXAMPLES) $("examples").append(el("option", { value: sql, text: label }));
  $("examples").addEventListener("change", (e) => {
    if (e.target.value) setEditor(e.target.value);
    e.target.value = "";
  });

  // ----------------------------------------------------------------- wiring

  $("runBtn").addEventListener("click", () => runQuery());
  $("clearBtn").addEventListener("click", () => setEditor(""));
  $("refreshTables").addEventListener("click", refreshTables);
  $("refreshStats").addEventListener("click", refreshStats);
  $("closeSchema").addEventListener("click", closeSchema);
  $("clearHistory").addEventListener("click", () => {
    storageSet(HISTORY_KEY, []);
    renderHistory();
  });

  setEditor(storageGet(DRAFT_KEY, "") || "SHOW TABLES;", false);
  renderHistory();
  // Learn the server's active database first; every later request names it.
  refreshDatabases().then(() => {
    refreshStats();
    refreshTables();
  });
})();
