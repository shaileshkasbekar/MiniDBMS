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
  // Each browser tab is its own server session (own transaction and current
  // database). The id survives reloads of the tab, not new tabs.
  const SESSION_ID = (() => {
    const key = "minidb.session";
    try {
      let id = sessionStorage.getItem(key);
      if (!id) {
        const bytes = new Uint8Array(12);
        crypto.getRandomValues(bytes);
        id = [...bytes].map((b) => b.toString(16).padStart(2, "0")).join("");
        sessionStorage.setItem(key, id);
      }
      return id;
    } catch {
      return "";
    }
  })();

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
    inTransaction: false,
    view: "grid",
    lastSelect: null,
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
      else if (key === "style") Object.assign(node.style, value);  // CSSOM: allowed by the CSP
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
        headers: {
          "X-MiniDB-Token": TOKEN,
          ...(SESSION_ID ? { "X-MiniDB-Session": SESSION_ID } : {}),
          ...(body ? { "Content-Type": "application/json" } : {}),
        },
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
    if (typeof data.inTransaction === "boolean") setTransaction(data.inTransaction);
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
      "database databases use join inner left right full outer cross as natural " +
      "begin commit rollback transaction checkpoint group having distinct union all intersect except with recursive " +
      "over partition case when then else end in like exists view views alter add column rename to analyze stats " +
      "prepare execute deallocate default references foreign cascade restrict offset nulls first last true false")
      .split(" ")
  );
  const TYPES = new Set("int integer bigint smallint double float real decimal numeric text varchar char string".split(" "));
  const FUNCS = new Set(
    "count sum avg min max row_number rank dense_rank lead lag coalesce nullif ifnull upper lower length abs round substr".split(" ")
  );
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

  /** Where the text sent to the server starts in the editor (for error carets). */
  function sqlOffset() {
    const { selectionStart: s, selectionEnd: t, value } = editor;
    const raw = value.slice(s, t).trim() ? value.slice(s, t) : value;
    const base = value.slice(s, t).trim() ? s : 0;
    return base + (raw.length - raw.trimStart().length);
  }

  async function runQuery(sqlOverride) {
    if (state.running) return;
    const fromEditor = typeof sqlOverride !== "string";
    const sql = (fromEditor ? sqlToRun() : sqlOverride).trim();
    state.errorSource = fromEditor ? { text: editor.value, offset: sqlOffset(), sql } : { text: sql, offset: 0, sql };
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
    if (data.ok && data.results.some((r) => r.kind === "SELECT" && r.hasResultSet) && data.statementCount === 1)
      state.lastSelect = sql;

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
        snippet: errorSnippet(data.error),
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
    $("viewSwitch").hidden = !r.plan;
    const view = r.plan ? state.view : "grid";
    document.querySelectorAll("#viewSwitch .view-btn").forEach((b) => b.classList.toggle("active", b.dataset.view === view));
    if (view === "plan") $("resultBody").replaceChildren(renderPlan(r));
    else $("resultBody").replaceChildren(r.hasResultSet ? renderGrid(r) : renderMessage(r));
  }

  // ------------------------------------------------------------ query plans

  function renderPlan(r) {
    const maxCost = (function walk(n) {
      return Math.max(n.estCost || 0, ...(n.children || []).map(walk));
    })(r.plan);
    function node(n) {
      const facts = [];
      if (n.estRows !== undefined) facts.push(el("span", { className: "badge", text: `est. ${fmtNum(n.estRows)} rows` }));
      if (n.estCost !== undefined) facts.push(el("span", { className: "badge", text: `cost ${fmtNum(n.estCost)}` }));
      if (n.rows !== undefined) facts.push(el("span", { className: "badge green", text: `${n.rows.toLocaleString()} rows` }));
      if (n.ms !== undefined) facts.push(el("span", { className: "badge green", text: formatMs(n.ms) }));
      const share = maxCost > 0 && n.estCost !== undefined ? Math.max(2, (100 * n.estCost) / maxCost) : 0;
      return el("li", {}, [
        el("div", { className: "plan-node" + (/scan/i.test(n.op) && !/index/i.test(n.op) ? " scan" : "") }, [
          el("div", { className: "plan-op", text: n.op }),
          n.detail ? el("div", { className: "plan-detail", text: n.detail }) : null,
          facts.length ? el("div", { className: "plan-facts" }, facts) : null,
          share ? el("div", { className: "plan-bar" }, el("span", { style: { width: `${share}%` } })) : null,
        ]),
        n.children && n.children.length ? el("ul", {}, n.children.map(node)) : null,
      ]);
    }
    return el("div", { className: "plan" }, [
      el("div", { className: "plan-help", text: "Read from the bottom up: leaves produce rows, each parent consumes its children's rows. Estimates come from the cost-based optimizer (run ANALYZE for better ones); EXPLAIN ANALYZE adds real row counts and times." }),
      el("ul", { className: "plan-tree" }, node(r.plan)),
      r.accessPath ? el("div", { className: "plan-path", text: r.accessPath }) : null,
    ]);
  }

  const fmtNum = (v) => (v >= 100 ? Math.round(v).toLocaleString() : String(Math.round(v * 100) / 100));

  document.querySelectorAll("#viewSwitch .view-btn").forEach((b) =>
    b.addEventListener("click", () => {
      state.view = b.dataset.view;
      selectResult(state.activeResult);
    })
  );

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

  /**
   * For "... at position N ..." errors: the line of the editor with a caret
   * under the failing character. N counts UTF-8 bytes of the text that was sent.
   */
  function errorSnippet(message) {
    const m = /position (\d+)/.exec(message || "");
    const src = state.errorSource;
    if (!m || !src) return null;
    const bytes = new TextEncoder().encode(src.sql);
    const n = Math.min(Number(m[1]), bytes.length);
    const index = src.offset + new TextDecoder().decode(bytes.slice(0, n)).length;
    const before = src.text.slice(0, index);
    const line = before.split("\n").length;
    const lineStart = before.lastIndexOf("\n") + 1;
    let lineEnd = src.text.indexOf("\n", index);
    if (lineEnd < 0) lineEnd = src.text.length;
    const column = index - lineStart + 1;
    const text = src.text.slice(lineStart, lineEnd);
    const caret = " ".repeat(Math.max(0, column - 1)) + "^";
    return { line, column, text, caret, index, inEditor: src.text === editor.value };
  }

  function showError({ title, message, note, snippet }) {
    const box = $("errorBox");
    box.replaceChildren(el("div", { className: "err-title", text: title }), el("div", { className: "err-msg", text: message }));
    if (snippet) {
      box.append(
        el("div", { className: "err-where" }, [
          el("span", { text: `Line ${snippet.line}, column ${snippet.column}` }),
          snippet.inEditor
            ? el("button", {
                className: "link-btn",
                text: "Show in editor",
                onClick: () => {
                  editor.focus();
                  editor.setSelectionRange(snippet.index, Math.min(snippet.index + 1, editor.value.length));
                },
              })
            : null,
        ]),
        el("pre", { className: "err-snippet" }, [
          el("span", { className: "err-gutter", text: String(snippet.line).padStart(3) + " | " }),
          snippet.text + "\n",
          el("span", { className: "err-gutter", text: "    | " }),
          el("span", { className: "err-caret", text: snippet.caret }),
        ])
      );
    }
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


  // ------------------------------------------------------------ transactions

  function setTransaction(open) {
    state.inTransaction = open;
    $("txnState").hidden = !open;
    $("beginBtn").disabled = open;
    $("commitBtn").disabled = !open;
    $("rollbackBtn").disabled = !open;
  }

  $("beginBtn").addEventListener("click", () => runQuery("BEGIN;"));
  $("commitBtn").addEventListener("click", () => runQuery("COMMIT;"));
  $("rollbackBtn").addEventListener("click", () => runQuery("ROLLBACK;"));

  // ------------------------------------------------------------ studio tools

  const SVG_NS = "http://www.w3.org/2000/svg";
  function svg(tag, attrs = {}, children = []) {
    const node = document.createElementNS(SVG_NS, tag);
    for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, v);
    for (const c of [].concat(children)) if (c) node.append(c instanceof Node ? c : document.createTextNode(String(c)));
    return node;
  }

  const modal = { tool: null, timer: null };
  const TOOLS = {
    er: { title: "ER diagram", render: renderEr },
    profile: { title: "Query profiler", render: renderProfiler },
    advisor: { title: "Index advisor", render: renderAdvisor },
    io: { title: "Import / Export", render: renderImportExport },
    backup: { title: "Backup & restore", render: renderBackups },
    monitor: { title: "Sessions & locks", render: renderMonitor, autoRefreshMs: 2000 },
  };

  function openTool(name) {
    const tool = TOOLS[name];
    modal.tool = name;
    $("modalTitle").textContent = `${tool.title} · ${state.database || "main"}`;
    $("modal").hidden = false;
    $("modalBody").replaceChildren(el("div", { className: "muted", text: "Loading…" }));
    clearInterval(modal.timer);
    if (tool.autoRefreshMs) modal.timer = setInterval(refreshTool, tool.autoRefreshMs);
    refreshTool();
  }

  async function refreshTool() {
    if (!modal.tool) return;
    const name = modal.tool;
    try {
      const content = await TOOLS[name].render();
      if (modal.tool === name) $("modalBody").replaceChildren(content);
    } catch (err) {
      if (modal.tool === name) $("modalBody").replaceChildren(el("div", { className: "tool-error", text: err.message }));
    }
  }

  function closeTool() {
    modal.tool = null;
    clearInterval(modal.timer);
    $("modal").hidden = true;
  }

  document.querySelectorAll(".tool-btn").forEach((b) => b.addEventListener("click", () => openTool(b.dataset.tool)));
  $("modalClose").addEventListener("click", closeTool);
  $("modalRefresh").addEventListener("click", refreshTool);
  $("modal").addEventListener("click", (e) => {
    if (e.target === $("modal")) closeTool();
  });
  document.addEventListener("keydown", (e) => {
    if (e.key === "Escape" && modal.tool) closeTool();
  });

  function toolNote(text, kind = "") {
    return el("div", { className: `tool-note ${kind}`, text });
  }

  function simpleTable(headers, rows, numericCols = []) {
    return el("table", { className: "grid tool-grid" }, [
      el("thead", {}, el("tr", {}, headers.map((h, i) => el("th", { className: numericCols.includes(i) ? "num" : undefined, text: h })))),
      el(
        "tbody",
        {},
        rows.map((r) =>
          el(
            "tr",
            {},
            r.map((v, i) => (v instanceof Node ? el("td", {}, v) : el("td", { className: numericCols.includes(i) ? "num" : undefined, text: v === null || v === undefined ? "" : String(v) })))
          )
        )
      ),
    ]);
  }

  // ---- ER diagram (schema designer view)

  const erPositions = {};  // "db.table" -> {x, y}, kept while the page is open

  async function renderEr() {
    const data = await api("/api/er");
    if (!data.tables.length) return toolNote("This database has no tables yet. Create some with CREATE TABLE and they will appear here.");
    const W = 220, ROW = 20, HEAD = 30;
    const boxes = {};
    const cols = Math.max(1, Math.ceil(Math.sqrt(data.tables.length)));
    // Default layout: referenced (parent) tables first, in a grid.
    const parents = new Set(data.tables.flatMap((t) => t.foreignKeys.map((f) => f.refTable)));
    const ordered = [...data.tables].sort((a, b) => (parents.has(b.name) ? 1 : 0) - (parents.has(a.name) ? 1 : 0));
    let maxH = 0;
    ordered.forEach((t, i) => {
      const h = HEAD + ROW * t.columns.length + 8;
      maxH = Math.max(maxH, h);
      const key = `${data.database}.${t.name}`;
      if (!erPositions[key]) erPositions[key] = { x: 70 + (i % cols) * (W + 110), y: 20 };
      boxes[t.name] = { t, h, pos: erPositions[key], row: i / cols | 0 };
    });
    // Rows of the grid are as tall as their tallest table.
    const rowHeights = {};
    for (const b of Object.values(boxes)) rowHeights[b.row] = Math.max(rowHeights[b.row] || 0, b.h);
    for (const b of Object.values(boxes)) {
      if (b.pos.placed) continue;
      let y = 20;
      for (let r = 0; r < b.row; r++) y += rowHeights[r] + 60;
      b.pos.y = y;
      b.pos.placed = true;
    }
    const root = svg("svg", { class: "er", role: "img", "aria-label": "Entity relationship diagram" });
    root.append(
      svg("defs", {}, [
        svg("marker", { id: "er-arrow", viewBox: "0 0 10 10", refX: "9", refY: "5", markerWidth: "8", markerHeight: "8", orient: "auto-start-reverse" }, svg("path", { d: "M0,0 L10,5 L0,10 z", class: "er-arrowhead" })),
      ])
    );
    const linkLayer = svg("g");
    const boxLayer = svg("g");
    root.append(linkLayer, boxLayer);

    function colY(b, colName) {
      const i = Math.max(0, b.t.columns.findIndex((c) => c.name === colName));
      return b.pos.y + HEAD + ROW * i + ROW / 2 + 2;
    }
    function drawLinks() {
      linkLayer.replaceChildren();
      for (const b of Object.values(boxes)) {
        for (const f of b.t.foreignKeys) {
          const p = boxes[f.refTable];
          if (!p) continue;
          const y1 = colY(b, f.column), y2 = colY(p, f.refColumn);
          let x1, x2, c1, c2;
          if (p === b) {
            x1 = b.pos.x + W; x2 = b.pos.x + W; c1 = x1 + 50; c2 = x2 + 50;
          } else if (p.pos.x + W < b.pos.x) {
            x1 = b.pos.x; x2 = p.pos.x + W; c1 = x1 - 40; c2 = x2 + 40;
          } else if (b.pos.x + W < p.pos.x) {
            x1 = b.pos.x + W; x2 = p.pos.x; c1 = x1 + 40; c2 = x2 - 40;
          } else {
            x1 = b.pos.x; x2 = p.pos.x; c1 = x1 - 50; c2 = x2 - 50;
          }
          const path = svg("path", { d: `M${x1},${y1} C${c1},${y1} ${c2},${y2} ${x2},${y2}`, class: "er-link", "marker-end": "url(#er-arrow)" });
          path.append(svg("title", {}, `${b.t.name}.${f.column} → ${f.refTable}.${f.refColumn} (ON DELETE ${f.onDelete})`));
          linkLayer.append(path);
        }
      }
    }
    function sizeSvg() {
      let w = 0, h = 0;
      for (const b of Object.values(boxes)) {
        w = Math.max(w, b.pos.x + W + 80);
        h = Math.max(h, b.pos.y + b.h + 30);
      }
      root.setAttribute("width", w);
      root.setAttribute("height", h);
      root.setAttribute("viewBox", `0 0 ${w} ${h}`);
    }
    for (const b of Object.values(boxes)) {
      const g = svg("g", { class: "er-table", transform: `translate(${b.pos.x},${b.pos.y})` });
      g.append(
        svg("rect", { class: "er-box", width: W, height: b.h, rx: 8 }),
        svg("rect", { class: "er-head", width: W, height: HEAD, rx: 8 }),
        svg("rect", { class: "er-head", y: HEAD - 8, width: W, height: 8 }),
        svg("text", { class: "er-title", x: 12, y: 20 }, b.t.name),
        svg("text", { class: "er-rows", x: W - 10, y: 20, "text-anchor": "end" }, `${b.t.rows.toLocaleString()} rows`)
      );
      const indexed = new Set(b.t.indexes.map((i) => i.columns[0]));
      b.t.columns.forEach((c, i) => {
        const y = HEAD + ROW * i + 16;
        const tag = c.pk ? "PK" : c.fk ? "FK" : c.unique ? "UQ" : indexed.has(c.name) ? "IX" : "";
        g.append(
          svg("text", { class: "er-key " + tag.toLowerCase(), x: 10, y }, tag),
          svg("text", { class: "er-col" + (c.notNull ? " nn" : ""), x: 36, y }, c.name),
          svg("text", { class: "er-type", x: W - 10, y, "text-anchor": "end" }, c.type + (c.notNull && !c.pk ? " NOT NULL" : ""))
        );
      });
      g.append(svg("title", {}, `${b.t.name}: ${b.t.columns.length} columns; indexes: ${b.t.indexes.map((i) => `${i.name} (${i.columns.join(", ")})`).join(", ") || "none"}. Drag to move.`));
      // Drag to rearrange.
      g.addEventListener("pointerdown", (e) => {
        e.preventDefault();
        g.setPointerCapture(e.pointerId);
        const start = { x: e.clientX, y: e.clientY, px: b.pos.x, py: b.pos.y };
        const move = (ev) => {
          b.pos.x = Math.max(0, start.px + ev.clientX - start.x);
          b.pos.y = Math.max(0, start.py + ev.clientY - start.y);
          g.setAttribute("transform", `translate(${b.pos.x},${b.pos.y})`);
          drawLinks();
        };
        const up = () => {
          g.removeEventListener("pointermove", move);
          g.removeEventListener("pointerup", up);
          sizeSvg();
        };
        g.addEventListener("pointermove", move);
        g.addEventListener("pointerup", up);
      });
      boxLayer.append(g);
    }
    drawLinks();
    sizeSvg();
    const fkCount = data.tables.reduce((n, t) => n + t.foreignKeys.length, 0);
    const legend = el("div", { className: "er-legend" }, [
      el("span", { text: `${plural(data.tables.length, "table")} · ${plural(fkCount, "relationship")}` }),
      el("span", { className: "er-key-sample pk", text: "PK" }), " primary key ",
      el("span", { className: "er-key-sample fk", text: "FK" }), " foreign key ",
      el("span", { className: "er-key-sample uq", text: "UQ" }), " unique ",
      el("span", { className: "er-key-sample ix", text: "IX" }), " indexed · drag tables to rearrange",
    ]);
    const views = data.views.length
      ? el("div", { className: "er-views" }, [el("div", { className: "schema-sub", text: "Views" }), ...data.views.map((v) => el("div", { className: "er-view" }, [el("b", { text: v.name }), el("code", { text: v.sql })]))])
      : null;
    return el("div", {}, [legend, el("div", { className: "er-wrap" }, root), views]);
  }

  // ---- Profiler

  async function renderProfiler() {
    const data = await api("/api/profile");
    if (!data.queries.length) return toolNote("No statements profiled yet in this database. Run some queries, then refresh.");
    const okQ = data.queries.filter((q) => q.ok);
    const total = okQ.reduce((n, q) => n + q.ms, 0);
    const slowest = Math.max(...data.queries.map((q) => q.ms), 0.001);
    const scans = okQ.filter((q) => /FULL TABLE SCAN/.test(q.accessPath)).length;
    const summary = el("div", { className: "stats-grid tool-stats" }, [
      ["Statements", data.queries.length.toLocaleString()],
      ["Total time", formatMs(total)],
      ["Average", formatMs(okQ.length ? total / okQ.length : 0)],
      ["Slowest", formatMs(slowest)],
      ["Full scans", scans.toLocaleString()],
      ["Errors", (data.queries.length - okQ.length).toLocaleString()],
    ].map(([l, v]) => el("div", { className: "stat" }, [el("div", { className: "stat-value", text: v }), el("div", { className: "stat-label", text: l })])));
    const rows = data.queries.map((q) => {
      const bar = el("div", { className: "time-bar" + (q.ok ? "" : " fail") }, el("span", { style: { width: `${Math.max(2, (100 * q.ms) / slowest)}%` } }));
      const stmt = statementText(q.sql, q.statementIndex);
      const sqlCell = el("button", { className: "sql-cell", title: "Load into the editor", text: stmt, onClick: () => { setEditor(stmt); closeTool(); } });
      return [
        new Date(q.at).toLocaleTimeString(),
        q.kind,
        el("div", { className: "time-cell" }, [el("span", { text: formatMs(q.ms) }), bar]),
        q.ok ? q.rowsExamined.toLocaleString() : "—",
        q.ok ? q.rowsReturned.toLocaleString() : "—",
        q.ok ? q.accessPath || "—" : el("span", { className: "fail-text", text: q.error }),
        sqlCell,
      ];
    });
    return el("div", {}, [summary, el("div", { className: "tool-scroll" }, simpleTable(["Time", "Kind", "Duration", "Examined", "Returned", "Access path / error", "SQL"], rows, [3, 4]))]);
  }

  /** The n-th statement of a script (split on semicolons outside strings and comments). */
  function statementText(sql, n) {
    const parts = [];
    let cur = "", inStr = false;
    for (let i = 0; i < sql.length; i++) {
      const c = sql[i];
      if (!inStr && c === "-" && sql[i + 1] === "-") {
        const end = sql.indexOf("\n", i);
        i = end < 0 ? sql.length : end;
        cur += "\n";
        continue;
      }
      if (c === "'") inStr = !inStr;
      if (c === ";" && !inStr) {
        if (cur.trim()) parts.push(cur.trim());
        cur = "";
      } else cur += c;
    }
    if (cur.trim()) parts.push(cur.trim());
    return parts[n] || sql;
  }

  // ---- Index advisor

  async function renderAdvisor() {
    const data = await api("/api/recommendations");
    const intro = toolNote("Suggestions come from the profiled statements of this database: columns that WHERE / JOIN conditions compare on tables that were read with a full scan and have at least 50 rows.");
    if (!data.recommendations.length)
      return el("div", {}, [intro, toolNote("No index suggestions right now. Run some filtering or join queries on bigger tables, then refresh.", "ok")]);
    const cards = data.recommendations.map((r) =>
      el("div", { className: "rec" }, [
        el("div", { className: "rec-main" }, [
          el("div", { className: "rec-title" }, [el("b", { text: `${r.table}.${r.column}` }), el("span", { className: "badge", text: r.reason })]),
          el("div", { className: "rec-meta", text: `${plural(r.queries, "statement")} scanned ${r.rowsExamined.toLocaleString()} rows of a ${r.tableRows.toLocaleString()}-row table` }),
          el("code", { className: "rec-sql", text: r.sql }),
        ]),
        el("button", {
          className: "btn small primary",
          text: "Create index",
          onClick: async (e) => {
            e.target.disabled = true;
            await runQuery(r.sql);
            refreshTool();
          },
        }),
      ])
    );
    return el("div", {}, [intro, ...cards]);
  }

  // ---- Import / Export

  function download(filename, content, type) {
    const url = URL.createObjectURL(new Blob([content], { type }));
    const a = el("a", { href: url, download: filename });
    document.body.append(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  }

  async function renderImportExport() {
    const tables = (await api("/api/tables")).tables.map((t) => t.name);
    const tableSelect = (id) => el("select", { id }, tables.map((t) => el("option", { value: t, text: t })));
    const formatSelect = (id) => el("select", { id }, [el("option", { value: "csv", text: "CSV" }), el("option", { value: "json", text: "JSON" })]);
    const status = el("div", { className: "tool-status" });
    const say = (text, kind) => status.replaceChildren(toolNote(text, kind));

    async function doExport(body) {
      try {
        const r = await api("/api/export", { method: "POST", body });
        if (!r.ok) return say(r.error, "fail");
        download(r.filename, r.content, r.filename.endsWith(".csv") ? "text/csv" : "application/json");
        say(`Exported ${plural(r.rows, "row")} to ${r.filename}.`, "ok");
      } catch (err) {
        say(err.message, "fail");
      }
    }

    const exportBox = el("div", { className: "tool-box" }, [
      el("h3", { text: "Export" }),
      el("div", { className: "form-row" }, [el("label", { text: "Table" }), tables.length ? tableSelect("exTable") : el("span", { className: "muted", text: "no tables" }), formatSelect("exFormat")]),
      el("div", { className: "form-row" }, [
        el("button", { className: "btn small primary", text: "Download table", disabled: !tables.length, onClick: () => doExport({ table: $("exTable").value, format: $("exFormat").value }) }),
        el("button", {
          className: "btn small",
          text: "Download last query result",
          disabled: !state.lastSelect,
          title: state.lastSelect ? state.lastSelect : "Run a SELECT first",
          onClick: () => doExport({ sql: state.lastSelect, format: $("exFormat").value }),
        }),
      ]),
    ]);

    const file = el("input", { type: "file", accept: ".csv,.json,text/csv,application/json", id: "imFile" });
    const importBox = el("div", { className: "tool-box" }, [
      el("h3", { text: "Import" }),
      el("div", { className: "tool-help", text: "CSV: the first line names the columns (any order, missing columns get NULL / their DEFAULT). JSON: an array of objects like [{\"id\": 1, \"name\": \"Asha\"}]. All rows are inserted in one transaction: if any row fails (duplicate key, wrong type…) nothing is imported." }),
      el("div", { className: "form-row" }, [el("label", { text: "Into table" }), tables.length ? tableSelect("imTable") : el("span", { className: "muted", text: "create the table first" })]),
      el("div", { className: "form-row" }, [file]),
      el("div", { className: "form-row" }, [
        el("button", {
          className: "btn small primary",
          text: "Import file",
          disabled: !tables.length,
          onClick: async (e) => {
            const f = file.files[0];
            if (!f) return say("Choose a .csv or .json file first.", "fail");
            if (f.size > 15 * 1024 * 1024) return say("The file is larger than 15 MB.", "fail");
            const format = /\.json$/i.test(f.name) || f.type === "application/json" ? "json" : "csv";
            e.target.disabled = true;
            say(`Importing ${f.name}…`);
            try {
              const r = await api("/api/import", { method: "POST", body: { table: $("imTable").value, format, data: await f.text() } });
              if (r.ok) {
                say(r.message, "ok");
                refreshTables();
                refreshStats();
              } else say(r.error, "fail");
            } catch (err) {
              say(err.message, "fail");
            } finally {
              e.target.disabled = false;
            }
          },
        }),
      ]),
    ]);
    return el("div", {}, [el("div", { className: "tool-cols" }, [exportBox, importBox]), status]);
  }

  // ---- Backup & restore

  async function renderBackups() {
    const data = await api("/api/backups");
    const status = el("div", { className: "tool-status" });
    const say = (text, kind) => status.replaceChildren(toolNote(text, kind));
    const backupBtn = el("button", {
      className: "btn small primary",
      text: `Back up '${state.database}' now`,
      onClick: async () => {
        backupBtn.disabled = true;
        try {
          const r = await api("/api/backup", { method: "POST", body: {} });
          if (!r.ok) return say(r.error, "fail");
          await refreshTool();
        } catch (err) {
          say(err.message, "fail");
        } finally {
          backupBtn.disabled = false;
        }
      },
    });
    const rows = data.backups.map((b) => {
      const name = el("input", { type: "text", value: `${b.database}_restored`.replace(/^main_/, "main_"), className: "restore-name", attrs: { "aria-label": "New database name" } });
      const btn = el("button", {
        className: "btn small",
        text: "Restore as",
        onClick: async () => {
          btn.disabled = true;
          try {
            const r = await api("/api/restore", { method: "POST", body: { backup: b.name, target: name.value.trim() } });
            if (!r.ok) return say(r.error, "fail");
            say(r.message, "ok");
            refreshDatabases();
          } catch (err) {
            say(err.message, "fail");
          } finally {
            btn.disabled = false;
          }
        },
      });
      return [b.name, b.database, b.createdAt, formatBytes(b.bytes), el("div", { className: "form-row tight" }, [btn, name])];
    });
    return el("div", {}, [
      toolNote("A backup waits for any open write transaction to finish, checkpoints the database and copies its files to the .backups folder of the data directory. A restore always creates a new database, so nothing is overwritten."),
      el("div", { className: "form-row" }, [backupBtn]),
      status,
      data.backups.length ? simpleTable(["Backup", "Database", "Created", "Size", "Restore"], rows) : toolNote("No backups yet."),
    ]);
  }

  // ---- Monitoring

  async function renderMonitor() {
    const [m, s] = await Promise.all([api("/api/sessions"), api("/api/stats")]);
    const owners = {};
    for (const x of m.sessions) owners[x.id] = x.name.replace(/^tab-/, "tab ").slice(0, 16);
    const sessions = m.sessions.map((x) => [
      x.id + (x.id === m.you ? " (you)" : ""),
      x.name.startsWith("tab-") ? "browser tab" : x.name,
      x.database,
      x.inTransaction ? el("span", { className: "badge warn", text: "in transaction" }) : el("span", { className: "badge", text: "idle" }),
      x.statements.toLocaleString(),
      formatDuration(x.idleSec),
    ]);
    const locks = m.locks.map((l) => [
      l.resource,
      l.mode === "X" ? el("span", { className: "badge warn", text: "X exclusive" }) : el("span", { className: "badge teal", text: "S shared" }),
      l.granted ? "granted" : el("span", { className: "fail-text", text: "waiting" }),
      `session ${l.owner}`,
    ]);
    const st = m.lockStats;
    const tiles = [
      ["Sessions", m.sessions.length],
      ["Locks held", m.locks.filter((l) => l.granted).length],
      ["Waiting", m.locks.filter((l) => !l.granted).length],
      ["Lock waits", st.waits],
      ["Deadlocks", st.deadlocks],
      ["Lock timeouts", st.timeouts],
      ["Commits", s.commits],
      ["Rollbacks", s.rollbacks],
      ["WAL size", formatBytes(s.walBytes)],
      ["Cache hit ratio", s.cacheHits + s.diskReads ? `${((100 * s.cacheHits) / (s.cacheHits + s.diskReads)).toFixed(1)}%` : "—"],
    ].map(([l, v]) => el("div", { className: "stat" }, [el("div", { className: "stat-value", text: typeof v === "number" ? v.toLocaleString() : v }), el("div", { className: "stat-label", text: l })]));
    return el("div", {}, [
      el("div", { className: "stats-grid tool-stats wide" }, tiles),
      el("h3", { className: "tool-h", text: "Sessions" }),
      simpleTable(["Id", "Client", "Database", "State", "Statements", "Idle"], sessions),
      el("h3", { className: "tool-h", text: `Locks in '${m.database}'` }),
      locks.length ? simpleTable(["Resource", "Mode", "Status", "Owner"], locks) : toolNote("No locks are held right now."),
      toolNote("Refreshes every 2 seconds. Writers take an X lock on the tables they change plus the database's single write-transaction lock; readers take S locks. Locks of an open transaction are kept until COMMIT or ROLLBACK."),
    ]);
  }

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
