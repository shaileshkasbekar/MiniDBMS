# MiniDBMS — Project Checklist

Last verified: 2026-12-09. Built with GCC 16.2 (MSYS2 MinGW-w64), CMake + Ninja,
C++17. All 13 C++ test suites pass (135 test cases, about 69,000 checks), and the
browser end-to-end test passes 72/72 checks (headless Chrome).

Legend: ✅ done and covered by automated tests · 🟡 done, checked by hand only · ⬜ not done

## Completed features

### Storage
- ✅ Page-based file I/O (4 KB pages) with an LRU buffer cache and write-back of dirty pages
- ✅ Slotted-page heap files: insert, read, delete, in-place update, page compaction, moving rows that grow
- ✅ Binary row format with a NULL bitmap (INT, DOUBLE, TEXT)
- ✅ Persistent catalog (`catalog.dat`), written through a temp file + rename
- ✅ Data survives closing and reopening the database (tested in-process and across separate runs of the program)

### B+ tree index
- ✅ Disk-based B+ tree, 64-bit integer keys, fan-out 255 (leaf) / 204 (internal)
- ✅ Insert with leaf and internal node splits and root growth
- ✅ Delete with borrow-from-sibling, merge and root shrinking
- ✅ Free-page list (pages freed by merges are reused)
- ✅ Duplicate keys (non-unique indexes) via `(key, row id)` ordering
- ✅ Point lookup and range scan over linked leaves (inclusive/exclusive bounds)
- ✅ Structural verifier, used by the randomized tests

### SQL
- ✅ CREATE TABLE (PRIMARY KEY, NOT NULL, UNIQUE, IF NOT EXISTS, table-level PRIMARY KEY)
- ✅ DROP TABLE [IF EXISTS], CREATE [UNIQUE] INDEX, DROP INDEX
- ✅ INSERT (multi-row, column list), SELECT, UPDATE, DELETE
- ✅ WHERE with comparisons, AND/OR/NOT, BETWEEN, IS [NOT] NULL, arithmetic, parentheses
- ✅ SQL three-valued NULL logic
- ✅ ORDER BY (multiple columns, ASC/DESC), LIMIT
- ✅ Aggregates COUNT(*), COUNT/SUM/AVG/MIN/MAX(col)
- ✅ EXPLAIN, SHOW TABLES, SHOW INDEXES, DESCRIBE
- ✅ JOINs: INNER, LEFT [OUTER], RIGHT [OUTER], FULL [OUTER], CROSS (and `FROM a, b`), self joins, several joins in one query
- ✅ Table aliases (`students s` / `AS s`), qualified names (`s.name`, `s.*`), column aliases (`AS name`), ORDER BY an alias
- ✅ Ambiguous-column, unknown-alias, duplicate-alias and ON-scope errors; JOIN with WHERE, ORDER BY, LIMIT and aggregates
- ✅ Multiple databases: CREATE DATABASE, USE, SHOW DATABASES, DROP DATABASE (one sub-folder each; `main` = data folder), in the shell and the web UI
- ✅ DROP DATABASE is all-or-nothing (rename first, then delete); CREATE DATABASE reuses an empty leftover folder
- ✅ Same table name in different databases is fully isolated; databases, schemas and rows survive restarts (tested)
- ✅ Default data folder is `<project>\data` regardless of the working directory; the server prints it and the databases found
- ✅ Server is the single source of truth for the active database: it saves it (`data\.minidb_selected`) and restores it after a restart, after validating it exists and is not in use
- ✅ Every dashboard request names the database it shows; the server validates and switches first, so a query never runs in another database (missing/locked database: nothing runs, clear error)
- ✅ Dashboard reconnects by itself after a server restart and mirrors the server's selection
- ✅ Clear error messages with positions for syntax errors

### Advanced upgrade (see docs/UPGRADE_PLAN.md)
- ✅ Transactions: BEGIN / COMMIT / ROLLBACK, write-ahead log, crash recovery, CHECKPOINT
- ✅ GROUP BY / HAVING, DISTINCT, OFFSET, CASE, LIKE, IN, scalar functions
- ✅ Subqueries (scalar, IN, EXISTS, correlated), CTEs incl. WITH RECURSIVE, UNION / INTERSECT / EXCEPT
- ✅ Window functions ROW_NUMBER, RANK, DENSE_RANK, aggregates OVER (PARTITION BY … ORDER BY …)
- ✅ Views, prepared statements (PREPARE / EXECUTE / DEALLOCATE), DEFAULT values
- ✅ ALTER TABLE ADD / DROP / RENAME COLUMN, RENAME TO, ADD FOREIGN KEY
- ✅ Foreign keys with ON DELETE RESTRICT / CASCADE / SET NULL
- ✅ TEXT, DOUBLE and multi-column indexes; composite UNIQUE constraints
- ✅ Cost-based optimizer: ANALYZE / SHOW STATS, selectivity estimates, join ordering, predicate pushdown
- ✅ Join algorithms: nested loop, hash, sort-merge, index nested loop (chosen by cost); EXPLAIN ANALYZE
- ✅ Lock manager: S/X table locks, strict 2PL, deadlock detection, timeouts; per-tab sessions; multi-threaded server
- ✅ Studio: visual query plans, ER diagram, profiler, index advisor, CSV/JSON import/export, backup/restore, sessions & locks monitor, transaction buttons, error caret
- ⬜ MVCC / snapshot isolation (strict 2PL is used instead — see the design notes)
- ⬜ Range scans on TEXT / composite indexes (equality only)

### Query processing
- ✅ Rule-based planner: index point lookup / index range scan / full scan
- ✅ Indexes kept consistent on INSERT, UPDATE (including moved rows) and DELETE
- ✅ Constraint and type checks run before any write (no half-applied INSERT)
- ✅ UPDATE uniqueness checked against the final state (`SET id = id + 1` works)
- ✅ Early stop for `LIMIT` without ORDER BY
- ✅ Hash join for `ON a.x = b.y` (50,000 × 1,000 rows in ~30 ms), nested-loop join for other conditions; EXPLAIN shows the method

### Tools
- 🟡 Interactive shell: multi-line input, `.help .tables .schema .timer .stats .read .exit`, `-e` and `-f` options
- 🟡 Benchmark tool: insert throughput, index vs. scan, CREATE INDEX, UPDATE/DELETE, reopen, raw B+ tree; CSV output; built-in correctness checks
- ✅ CTest integration, `build.bat` / `run.bat` / `bench.bat`, VS Code build task
- ✅ Data-folder lock: a second program on the same folder gets a clear error instead of corrupting data

### Web interface (MiniDB Studio)
- ✅ `minidb_server`: local HTTP server + JSON API on top of the unchanged engine (`/api/query`, `/tables`, `/schema`, `/stats`)
- ✅ Security: 127.0.0.1 only, per-session token, Host/Origin checks, CSP, static-file whitelist, size limits (unit-tested and checked with curl)
- ✅ Dark/green dashboard: SQL editor with syntax highlighting and line numbers, Run button + Ctrl+Enter, run-selection, examples
- ✅ Result table, per-statement tabs, NULL/number styling, row cap with notice
- ✅ Metrics: engine execution time, rows returned, rows examined, access path
- ✅ Sidebar with tables, schema inspector (columns, keys, B+ tree indexes), preview and insert template
- ✅ Statistics panel (tables, rows, indexes, disk size, queries, cache hit ratio, page I/O, uptime)
- ✅ Query history (click to load, double-click to run) and clear error messages
- ✅ Browser E2E test: SQL typed in the browser, executed by the C++ engine, results verified on screen and read back with the CLI
- 🟡 Phone-width layout (checked by the E2E test for no horizontal scroll and by screenshot)

## Remaining work (ideas for extending the project)
- ⬜ Transactions (BEGIN / COMMIT / ROLLBACK) and a write-ahead log for crash recovery
- ⬜ GROUP BY / HAVING
- ⬜ Indexes on TEXT and DOUBLE columns (the B+ tree only supports 64-bit integer keys)
- ⬜ LIKE, IN (...), expressions in the SELECT list, NATURAL JOIN / USING, sub-queries
- ⬜ ALTER TABLE
- ⬜ Cost-based planner using table statistics; using an index to satisfy ORDER BY
- ⬜ Free-space map so inserts reuse space freed in older heap pages
- ⬜ Concurrency (multiple clients / locking)

## Known limitations (good to mention in the report / viva)
1. **No crash safety.** Each statement flushes its pages, but there is no WAL.
   A power cut in the middle of a write can leave files inconsistent. A failure
   during the write phase of a statement (for example, disk full) is not rolled back.
2. **Single process per data folder.** This is now enforced by a lock file. The web
   server handles one request at a time, so a very slow query makes other browser
   requests wait. History is stored per browser, not on the server.
3. **Inserts only fill the last heap page.** Space freed by DELETE in older pages is
   reused only when rows in that page are updated, so tables do not shrink.
4. **Max row size is about 4 KB** (one page). There are no overflow pages for large TEXT values.
5. **Indexes, PRIMARY KEY and UNIQUE are INT-only.**
6. **Planner limits:** it uses an index only for `column op integer-literal` inside a
   top-level AND. `OR` conditions, `col = 2.0` and expressions such as `id + 1 = 5` use a full scan.
7. `VARCHAR(n)` length is accepted but not enforced. Integer overflow in arithmetic is not detected.
8. `INT / INT` is integer division (`7 / 2 = 3`), as in PostgreSQL and SQLite.
9. Range scans on a secondary index can read many heap pages because the index is non-clustered.
10. The web interface uses plain HTTP on localhost (no TLS). That is fine for one machine, but it
    is not meant to be exposed on a network. A running query cannot be cancelled from the browser.
11. **JOIN limits:** tables in a JOIN are always read with a full scan (no index is used), WHERE is
    applied after joining, and conditions other than `a.x = b.y` use a nested loop (O(N × M); a
    50,000 × 1,000 non-equality join takes ~5.6 s). NATURAL JOIN and USING (...) are not supported.
12. JOIN keywords (`join`, `inner`, `left`, `right`, `full`, `outer`, `cross`, `as`, `natural`, `using`)
    are reserved words and can no longer be used as table or column names.
