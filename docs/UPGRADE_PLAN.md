# MiniDBMS Advanced Upgrade – Analysis and Implementation Plan

## 1. Existing architecture (before the upgrade)

```
CLI shell (src/cli) ─┐        MiniDB Studio (web/) ── HTTP/JSON server (src/server)
                     └──────────────┬──────────────────────────┘
                          Workspace (several databases, USE)        src/engine/workspace
                          Database  (one folder: catalog + files)   src/engine/database
          ┌───────────────┬───────────────┼────────────────┬─────────────────┐
     Lexer/Parser/AST   Scope/bind/eval  Rule planner     Join executor     Catalog (text)
     src/sql            expression.cpp   planner.cpp      join.cpp          catalog.cpp
          └───────────────┴───────────────┼────────────────┴─────────────────┘
                 HeapFile (slotted pages)          BPlusTree (int64 keys -> RowId)
                 src/storage/heap_file             src/index/btree
                                   Pager (4 KB pages, LRU cache)  src/storage/pager
```

* Every statement is executed in autocommit mode: rows are written, then the
  files are flushed. A crash in the middle of a flush can leave a table and
  its indexes inconsistent (no log).
* SELECT supports columns, `*`, five aggregates over one group, WHERE,
  ORDER BY, LIMIT and six join types (hash join or nested loop).
* The planner is rule-based: it picks one index for one table, never
  estimates costs, and joins tables in the order written.
* Indexes are B+ trees with 64-bit integer keys on one INT column.

## 2. Feature inventory

| Area | Status before upgrade |
|------|------------------------|
| Storage: pages, LRU cache, heap files, record format | done |
| B+ tree (split/merge, free list, range scans) | done |
| DDL: CREATE/DROP TABLE, INDEX, DATABASE, USE | done |
| DML: INSERT, SELECT, UPDATE, DELETE | done |
| JOINs: INNER, LEFT, RIGHT, FULL, CROSS, self join | done |
| Aggregates (single group), ORDER BY, LIMIT, EXPLAIN | done |
| Transactions, WAL, recovery, checkpoints | **missing** |
| Expressions in the select list, GROUP BY, HAVING | **missing** |
| Subqueries, CTEs, views, window functions | **missing** |
| ALTER TABLE, foreign keys, composite / TEXT indexes | **missing** |
| Prepared statements | **missing** |
| Statistics, cost-based planner, join ordering | **missing** |
| Sort-merge join, index nested-loop join | **missing** |
| Lock manager, deadlock detection, concurrent sessions | **missing** |
| Studio: plan tree, ER diagram, profiler, import/export, backup | **missing** |

## 3. Architectural problems found

1. **No atomicity across files.** A statement updates the heap file and
   several index files; a crash between their flushes corrupts the table.
2. **SELECT is not compositional.** Select items are "column or aggregate of
   a column", so expressions, GROUP BY, subqueries and window functions have
   nowhere to live.
3. **Indexes only on INT.** TEXT columns and multi-column keys cannot be
   indexed or declared UNIQUE.
4. **The planner has no numbers.** It cannot tell a selective index from a
   useless one or choose a join order.
5. **Single-threaded server**, one global "current database".

## 4. Dependencies between the new features

```
WAL + transactions ──> ALTER TABLE / FK checks (must be atomic)
         │          └─> lock manager + sessions ──> concurrent server
Expression-based SELECT ──> GROUP BY/HAVING ──> window functions
         │              └─> subqueries ──> CTEs ──> views
Statistics (ANALYZE) ──> cost model ──> join ordering + join algorithm choice
Composite/TEXT indexes ──> cost model (more index choices)
```

## 5. Implementation sequence (one major feature at a time, tests after each)

1. **Write-ahead log, transactions, recovery, checkpoints** (`src/txn/`).
2. **Expression-based SELECT**: general expressions, scalar functions,
   GROUP BY, HAVING, DISTINCT, OFFSET.
3. **Subqueries, CTEs, views, window functions** (ROW_NUMBER, RANK,
   DENSE_RANK with PARTITION BY / ORDER BY).
4. **Schema features**: ALTER TABLE, foreign keys, composite and TEXT
   indexes, prepared statements.
5. **Cost-based optimizer**: ANALYZE statistics, selectivity and cardinality
   estimation, index cost, join ordering, hash / sort-merge / nested-loop /
   index nested-loop selection, EXPLAIN with costs.
6. **Concurrency**: lock manager (table-level S/X locks, strict 2PL),
   wait-for-graph deadlock detection, multi-session multi-threaded server.
7. **MiniDB Studio upgrade**: visual plans, ER diagram, profiler, index
   advice, CSV/JSON import/export, backup/restore, transaction controls.

## 6. Key design decisions

* **Physical page logging (WAL).** The pager reports the first change of a
  page inside a transaction; the log stores its before-image (undo) and, at
  commit, its after-image (redo). Before any dirty page reaches a data file
  the log is flushed (the WAL rule). Recovery = redo committed transactions,
  undo the rest, in log order. Works for heap files and B+ trees alike, with
  no change to their code or file formats.
* **DDL is not transactional**: it is refused inside BEGIN … COMMIT and runs
  after a checkpoint, so the log never refers to a dropped or recreated file.
* **TEXT and composite indexes** reuse the int64 B+ tree with a 64-bit hash
  of the key; lookups re-check the real values, so collisions are harmless.
  Range scans remain available for single INT columns.
* **Foreign keys** are checked with an index lookup on the parent key.
* **Concurrency** uses strict two-phase locking at table granularity; this
  makes page-level undo safe because two active transactions never change
  the same file.

## 7. Backward compatibility

* Data files (`.tbl`, `.idx`) keep their format. Old databases open
  unchanged; `wal.log` is created on first use.
* `catalog.dat` gains new optional lines (`VIEW`, `FK`, index column lists,
  `STATS`); old catalogs load as before and old readers are not needed.
* Every existing SQL statement and API endpoint keeps its behaviour; the
  existing tests run unchanged after every phase.

## 8. What was built (final state, 2026-12-09)

| Phase | Feature | Main files | Tests |
|-------|---------|-----------|-------|
| 1 | WAL, BEGIN/COMMIT/ROLLBACK, crash recovery, CHECKPOINT | `src/txn/wal.*`, `src/txn/transaction.*` | `test_txn` (incl. simulated crashes) |
| 2–3 | Expressions, GROUP BY/HAVING, DISTINCT, OFFSET, CASE, LIKE, IN, subqueries (scalar, IN, EXISTS, correlated), CTEs incl. `WITH RECURSIVE`, UNION/INTERSECT/EXCEPT, window functions, views | `src/engine/executor.*`, `expression.*` | `test_sql` |
| 4 | ALTER TABLE (ADD/DROP/RENAME COLUMN, RENAME TO, ADD FOREIGN KEY), foreign keys with RESTRICT / CASCADE / SET NULL, DEFAULT, TEXT/DOUBLE/composite indexes and UNIQUE groups, PREPARE / EXECUTE / DEALLOCATE | `schema_ops.cpp`, `database.cpp` | `test_schema` |
| 5 | ANALYZE statistics, selectivity and cardinality estimates, cost model, predicate pushdown, greedy join ordering, hash / sort-merge / nested-loop / index-nested-loop joins chosen by cost, EXPLAIN with estimates, EXPLAIN ANALYZE | `optimizer.*`, `executor_join.cpp`, `planner.*` | `test_optimizer`, `bench` |
| 6 | Lock manager (S/X, strict 2PL, FIFO queues, upgrades, wait-for-graph deadlock detection, timeouts), sessions, multi-threaded server | `src/txn/lock_manager.*`, `session.*`, `server/http.cpp` | `test_concurrency` |
| 7 | Studio: visual plans, ER diagram, profiler, index advisor, CSV/JSON import/export, backup/restore, sessions & locks monitor, BEGIN/COMMIT/ROLLBACK buttons, error caret | `advisor.*`, `data_io.*`, `session.cpp` (backup), `web_api.cpp`, `web/` | `test_studio`, `test_server`, `tests/e2e` |

## 9. Design decisions and their trade-offs

**Write-ahead log.** Physical page logging with before-images (undo) and
after-images (redo). The buffer may write dirty pages of an open transaction
(STEAL; the log is flushed first), and commit forces only the log (NO-FORCE).
Recovery replays committed transactions and undoes the others. Checkpoints
are *sharp*: dirty pages are flushed and the log is truncated, which is simple
and correct because only one writing transaction exists at a time.

**DDL is outside transactions.** CREATE/DROP/ALTER run after a checkpoint and
are refused inside BEGIN … COMMIT. ALTER TABLE rebuilds the table into
`<table>.tbl.new` and renames it over the old file; the catalog is saved last.
This is safe against errors but *not fully crash-atomic*: a crash in the middle
of an ALTER can leave the new file next to the old one (the old data is still
intact and used, because the catalog was not yet changed).

**Isolation through strict two-phase locking, not MVCC.** MVCC (each
transaction reads a snapshot of row versions) would let readers never wait for
writers. It needs version chains in every row, a visibility check on every
read, garbage collection of old versions, and changes to the heap file
format, which would break the rule "keep existing database files compatible".
Instead:
* every statement takes table-level S (read) or X (write) locks, including the
  tables reached through views and ON DELETE CASCADE / SET NULL;
* locks of an explicit transaction are held until COMMIT/ROLLBACK (strict 2PL),
  so the schedules are serializable and nobody ever reads uncommitted data;
* at most one *writing* transaction per database runs at a time (a database-wide
  "transaction" lock). This keeps the page-level undo log correct (two
  transactions never change the same page). Readers of other tables keep working;
* deadlocks are found with a wait-for graph; the requesting transaction is the
  victim and is rolled back; waits longer than 5 s fail with a timeout error.

The cost: readers of a table wait while another session's transaction has
changed that table, and writers are serialized. For a teaching engine this is
the classic, provably correct design; MVCC is listed as future work.

**One statement at a time inside a database.** The engine's buffer pool and
B+ tree code are not thread-safe, so each database has a latch held while a
statement runs. Different databases run fully in parallel; the HTTP server
uses one thread per connection (up to 16).

**Prepared statements are per database**, not per session: `PREPARE` stores
the parsed statement in the database object, so a name is visible to all
sessions using that database until DEALLOCATE or restart.

**Cost model.** Costs are in "row units": a sequential row read = 1, a random
row read through an index = 4, an index probe = 3, hash build = 1.5 per row,
hash probe = 1, sorting n rows = 0.5 · n · log2 n. Without ANALYZE the
planner keeps the old rule-based choices, so old databases behave exactly as
before; after ANALYZE it uses distinct counts, NULL counts and min/max for
selectivity (uniform distribution assumed). Statistics are not updated
automatically: after large changes run ANALYZE again, or estimates will be stale.
Two-table joins keep the FROM order (so existing outputs keep their row order);
three or more tables are reordered greedily by estimated result size.

**Index advisor.** It only looks at statements recorded by the profiler that
read a table with a full scan, collects the columns their WHERE / ON
conditions compare, and suggests one single-column index per column of a
table with at least 50 rows that no existing index starts with. It is a
heuristic, not a what-if optimizer.

**Backup / restore.** A backup waits for the writer lock (so no transaction is
half done), checkpoints, copies the files to `<data>/.backups/<db>-<time>`
(written as a hidden `.partial` folder and renamed when complete). A restore
always creates a *new* database; it never overwrites one.

**Import.** CSV (RFC 4180, header row required) and JSON (array of flat
objects) are converted with the table's column types and inserted in batches
of 500 rows inside one transaction: one bad row means nothing is imported.

## 10. Known limitations / future work

* MVCC / snapshot isolation (see above); row-level locks.
* Only one writing transaction per database at a time.
* ALTER TABLE is not crash-atomic; DDL cannot be rolled back.
* Hashed (TEXT / DOUBLE / composite) indexes support equality only, not ranges.
* Statistics are refreshed only by ANALYZE.
* The index advisor suggests single-column indexes only.
