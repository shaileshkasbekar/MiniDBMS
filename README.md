# MiniDBMS — a relational database engine written from scratch in C++17

MiniDBMS (MiniDB) is a small relational database management system. It has its
own SQL parser, page-based file storage, buffer cache, disk-based **B+ tree**
indexes, a rule-based query planner and a benchmark tool. It does **not** use
MySQL, SQLite or any other database library. Everything is implemented in this
repository with only the C++ standard library.

---

## 1. Quick start (Windows)

You need **MSYS2** with the MinGW-w64 GCC toolchain, CMake and Ninja. This PC
already has them in `C:\msys64\mingw64\bin`. On a new PC, install MSYS2 from
<https://www.msys2.org>, then run this in the *MSYS2 MINGW64* terminal:

```
pacman -S --needed mingw-w64-x86_64-gcc mingw-w64-x86_64-cmake mingw-w64-x86_64-ninja
```

| What you want to do            | Command (run in the project folder)        |
|--------------------------------|--------------------------------------------|
| Build everything + run tests   | `build.bat`                                |
| Start the SQL shell            | `run.bat`                                  |
| Run the demo script            | `run.bat -f examples\demo.sql`             |
| Run one SQL command            | `run.bat -e "SHOW TABLES;"`                |
| Start the web interface        | `server.bat` (opens http://127.0.0.1:8081/) |
| Run the performance benchmark  | `bench.bat` (or `bench.bat 200000 2000`)   |
| Browser end-to-end test        | `e2e.bat` (needs Node.js + Chrome/Edge)    |

In VS Code you can also press **Ctrl+Shift+B** to build and test.

> Only one program can use a data folder at a time. Close the `run.bat`
> shell before starting `server.bat` on the same `data` folder, or the second
> program shows "already open in another MiniDB program".

Example session:

```
minidb> CREATE TABLE students (roll_no INT PRIMARY KEY, name TEXT NOT NULL, cgpa DOUBLE);
Table 'students' created. (4.1 ms)
minidb> INSERT INTO students VALUES (1, 'Asha', 8.9), (2, 'Rahul', 7.6);
2 rows inserted. (0.1 ms)
minidb> SELECT * FROM students WHERE roll_no = 2;
+---------+-------+------+
| roll_no | name  | cgpa |
+---------+-------+------+
|       2 | Rahul |  7.6 |
+---------+-------+------+
1 row in set (0.02 ms, 1 row examined)
minidb> .exit
```

Data is stored in the `data` folder and is still there the next time you start the shell.

### Databases

The `data` folder is a *workspace* that can hold several databases, like a MySQL data directory:

```sql
SHOW DATABASES;              -- 'main' is the default database (the data folder itself)
CREATE DATABASE college;     -- creates the sub-folder data\college\
USE college;                 -- following statements work on 'college'
CREATE TABLE students (...);
DROP DATABASE college;       -- deletes the folder; 'main' cannot be dropped
```

The shell prompt shows the current database (`minidb [college]>`), and the web
interface has a **Database** selector in its top bar. Every session starts in `main`.

---

## 2. Web interface: MiniDB Studio

A dark dashboard in the browser, backed by the same C++ engine:

* SQL editor with syntax highlighting, line numbers, **Run Query** (or Ctrl+Enter;
  if text is selected, only the selection runs), and example queries
* Results in a table, with one tab per statement when you run several; NULLs
  and numbers are clearly marked
* Metrics: execution time measured inside the engine, rows returned, rows
  examined, and the access path (B+ tree lookup / range scan / full scan)
* Sidebar listing the tables with row counts. Click a table to see its columns,
  types, keys, B+ tree indexes, "Preview rows" and an INSERT template.
* Database statistics: tables, rows, indexes, size on disk, queries run and
  failed, buffer-cache hit ratio, disk page reads and writes, uptime
* Query history (stored in the browser): click to load, double-click to re-run
* Clear error messages: which statement failed, and whether earlier statements ran

### How it is connected to the engine

```
 Browser (web/index.html, style.css, app.js)
      │  HTTP + JSON on 127.0.0.1 only, X-MiniDB-Token header
      ▼
 minidb_server.exe  (src/server/)
   http.cpp     minimal HTTP/1.1 server (Winsock / POSIX sockets)
   json.cpp     JSON encoding + request parsing
   web_api.cpp  /api/query → parseSql() + Database::executeStatement()
      ▼
 minidb_core  (unchanged engine: parser, planner, heap files, B+ trees)
```

| Endpoint | Purpose |
|----------|---------|
| `POST /api/query` `{"sql": "..."}` | Runs one or more statements and returns columns, rows, time, rows examined and access path for each |
| `GET /api/tables` | Tables with column and row counts |
| `GET /api/schema?table=t` | Columns (type, nullable, key) and indexes (entries, height) |
| `GET /api/stats` | Database and I/O statistics |

**Security measures for the local interface**
- The server listens on `127.0.0.1` only, so other computers cannot connect.
- A random session token is created at every start and placed in the page.
  Every API call must send it in the `X-MiniDB-Token` header, which other
  websites cannot read or forge.
- Requests whose `Host` or `Origin` header is not this server are rejected.
  This blocks DNS rebinding and cross-site requests.
- A strict Content-Security-Policy is applied: no inline scripts, no external resources.
- Only three fixed static files are served, so no other files on disk are reachable.
- Requests are size-limited, sockets time out, and at most 5000 rows are sent per result.
- Database values are put into the page as text, never as HTML.

Server options: `minidb_server --data DIR --port N --web DIR --max-rows N --open`.
The server handles one request at a time, like the single-threaded engine.
Stop it with Ctrl+C. Every statement is already saved to disk.

---

## 3. Supported SQL

```sql
CREATE DATABASE [IF NOT EXISTS] db;   USE db;   SHOW DATABASES;   DROP DATABASE [IF EXISTS] db;

CREATE TABLE [IF NOT EXISTS] t (
    id    INT PRIMARY KEY,          -- INT / INTEGER / BIGINT
    name  VARCHAR(50) NOT NULL,     -- TEXT / VARCHAR(n) / CHAR(n)
    score DOUBLE,                   -- DOUBLE / FLOAT / REAL / DECIMAL
    code  INT UNIQUE
);
DROP TABLE [IF EXISTS] t;
CREATE [UNIQUE] INDEX idx_name ON t (column);    -- INT columns
DROP INDEX idx_name;

INSERT INTO t [(col1, col2, ...)] VALUES (...), (...);
SELECT * | col [AS name], ... | COUNT(*) | COUNT/SUM/AVG/MIN/MAX(col) FROM t [alias]
       [WHERE condition] [ORDER BY col [ASC|DESC], ...] [LIMIT n];

-- JOINs (any number, joined left to right):
SELECT s.name, d.dept_name AS dept
FROM students s
[INNER | LEFT [OUTER] | RIGHT [OUTER] | FULL [OUTER]] JOIN departments d ON s.dept_id = d.dept_id
[CROSS JOIN other]                       -- also: FROM a, b
[WHERE ...] [ORDER BY ...] [LIMIT n];
-- self join: FROM employees e LEFT JOIN employees m ON e.manager_id = m.employee_id
UPDATE t SET col = expression, ... [WHERE condition];
DELETE FROM t [WHERE condition];

EXPLAIN SELECT ...;      -- shows whether an index or a full scan is used
SHOW TABLES;  SHOW INDEXES;  DESCRIBE t;
```

Conditions support `= != <> < <= > >=`, `AND OR NOT`, `BETWEEN a AND b`,
`IS [NOT] NULL`, arithmetic `+ - * /`, parentheses, `'strings'` (with `''` as an
escaped quote), numbers and `NULL`. Comments start with `--`.

Shell commands: `.help`, `.databases`, `.tables`, `.schema t`, `.timer on|off`, `.stats`
(disk page I/O counters), `.read file.sql`, `.exit`.

---

## 4. Architecture

```
            ┌──────────────────────┐   ┌───────────────────┐
            │ CLI shell (minidb)   │   │ Benchmark tool    │
            └──────────┬───────────┘   └─────────┬─────────┘
                       ▼                         ▼
   ┌───────────────────────────────────────────────────────────┐
   │ Database / Executor   (src/engine/database.cpp)           │
   │   • runs statements, enforces constraints, keeps indexes  │
   │     in sync with the table                                │
   │ Planner (planner.cpp) – picks INDEX LOOKUP / RANGE / SCAN │
   │ Expression evaluator (expression.cpp) – 3-valued logic    │
   │ Catalog (catalog.cpp) – table & index metadata            │
   └───────┬─────────────────────────────────┬─────────────────┘
           ▼                                 ▼
   ┌────────────────────┐            ┌──────────────────────┐
   │ SQL front end      │            │ HeapFile (.tbl)      │  B+ tree (.idx)
   │ lexer → parser →   │            │ slotted pages        │  ordered (key,rid)
   │ AST (src/sql)      │            └─────────┬────────────┘  entries, linked leaves
   └────────────────────┘                      ▼                      │
                                   ┌─────────────────────────────────▼┐
                                   │ Pager: 4 KB pages + LRU buffer    │
                                   │ cache, write-back of dirty pages  │
                                   └───────────────────────────────────┘
```

| Folder          | Contents |
|-----------------|----------|
| `src/common`    | `Value` (NULL / INT / DOUBLE / TEXT), schema structs |
| `src/storage`   | `Pager` (page file + LRU cache), row encoding, `HeapFile` (slotted pages) |
| `src/index`     | Disk-based `BPlusTree` with split, borrow, merge and a free-page list |
| `src/sql`       | Lexer, recursive-descent parser, AST |
| `src/engine`    | Catalog, expression evaluator, planner, executor, result formatting |
| `src/cli`       | Interactive shell |
| `src/server`    | Web server and JSON API for MiniDB Studio |
| `web`           | Frontend: `index.html`, `style.css`, `app.js` (no external libraries) |
| `bench`         | Benchmark program |
| `tests`         | Unit + end-to-end tests (own mini test framework, run by CTest) |

### Files on disk (inside the data directory)

* `Workspace` (`src/engine/workspace.cpp`) runs `CREATE/DROP DATABASE`, `USE` and
  `SHOW DATABASES`, and passes all other statements to the current `Database`. Database
  `main` is the data folder itself. Every other database is a sub-folder marked
  by a `.minidb_database` file, with the same file layout as below.
* `.lock` is held while a program has the database open, so a second program gets a clear error.

* `catalog.dat`: readable text file listing tables, columns and indexes.
* `<table>.tbl`: heap file. Page 0 is the header. Each other page is a
  *slotted page*: a slot directory at the front and records growing from the
  back, so deleted space can be compacted without changing row ids.
* `<index>.idx`: B+ tree. Page 0 holds metadata (root, height, entry count,
  free list). A leaf holds up to 255 `(key, row id)` entries and an internal
  node up to 203 keys, so 100,000 keys fit in a tree only 3 levels deep.

### Key design decisions

* **Row id = (page, slot).** Indexes store row ids. A row keeps its id when
  it is updated in place. If it grows too large for its page it moves, and the
  executor updates every index.
* **Duplicate keys in an index** are handled by ordering entries on the pair
  `(key, row id)`, which is always unique. The same tree code works for unique
  and non-unique indexes.
* **B+ tree deletes rebalance properly.** A node that falls below half full
  borrows from a sibling or merges with it, and freed pages are reused. A
  randomized test checks every invariant against `std::set`.
* **Statements are validated before anything is written.** Types, NOT NULL and
  UNIQUE are all checked first, so an `INSERT` of 3 rows where the 3rd is a
  duplicate inserts nothing. `UPDATE t SET id = id + 1` works because
  uniqueness is checked against the *final* state.
* **Planner.** It reads the AND-ed parts of `WHERE`. For `col op constant` on
  an indexed column it combines the bounds into a range and picks the most
  selective index. The full `WHERE` is still re-checked on every row, so the
  plan changes only speed, never results.
* **Durability (autocommit).** Every modifying statement flushes its dirty
  pages before returning.

---

## 5. Benchmark results (100,000 rows, this laptop)

| Operation | Avg time / op | Rows read / op |
|-----------|---------------|----------------|
| Point lookup with B+ tree (`id = k`) | **0.008 ms** | 1 |
| Same lookup with full scan (`uid = k`, no index) | 16.8 ms | 100,000 |
| 1000-key range `COUNT` with index | 1.2 ms | 1,000 |
| 1000-key range `COUNT` with full scan | 18.2 ms | 100,000 |
| `CREATE INDEX` on 100,000 rows | 259 ms | — |
| Insert (500 rows per statement) | ~109,000 rows/s | — |

Indexed point lookups were about **2000× faster** than a full scan. Exact
numbers vary between runs. `bench.bat` writes `benchmark_results/bench_results.csv`
for charts. Range scans gain less than point lookups because the index is
*non-clustered*: rows inserted in random order sit on different heap pages, so
1000 keys touch about 150 pages (see the "Disk pg/op" column).

---

## 6. Testing

`build.bat` runs all C++ tests via CTest (`ctest --test-dir build --output-on-failure`).
`e2e.bat` runs the browser test.

| Test suite | What it covers |
|------------|----------------|
| `test_storage` | Value comparisons, row encoding with NULLs, pager eviction + persistence, heap insert/update/delete/scan, 20,000 random heap operations against a reference model |
| `test_btree` | Splits, duplicates, range bounds, randomized insert/delete with fan-out 3/4/7 checked against `std::set` with full invariant checks, persistence, page reuse, 200,000 keys |
| `test_parser` | Tokens, every statement type, operator precedence, BETWEEN, error messages |
| `test_engine` | End-to-end SQL: CRUD, NULL logic, ORDER BY/LIMIT, aggregates, constraints, type checks, index vs. scan returning the same rows (randomized), EXPLAIN, persistence across restarts, DROP, data-folder lock |
| `test_workspace` | CREATE/USE/SHOW/DROP DATABASE, isolation between databases, USE inside scripts, persistence, dropping the current database, refusal while another program uses it |
| `test_join` | INNER, LEFT, RIGHT, FULL OUTER, CROSS and self joins; NULLs for unmatched rows; aliases and qualified names; ambiguous and duplicate column names; multiple joins; JOIN with WHERE, ORDER BY, LIMIT and aggregates; empty tables; error messages; EXPLAIN; hash join vs. nested loop on random data |
| `test_server` | JSON escaping and parsing, HTTP parsing and limits, token / Host / Origin / method / content-type checks, static-file whitelist, real SQL through the API (results, truncation, syntax and execution errors), tables/schema/stats |
| `tests/e2e/browser_e2e.mjs` | Headless Chrome via the DevTools Protocol: types SQL, clicks Run, and checks the displayed rows. Also checks highlighting and its alignment, result tabs, metrics, sidebar and schema, Ctrl+Enter, error messages, history, statistics, phone-width layout, and that there are no JS/CSP errors. Finally reads the data back with `minidb.exe` |

See [CHECKLIST.md](CHECKLIST.md) for the feature status and known limitations.

**Project guide and study plan (PDF):** [docs/MiniDBMS_Project_Guide.pdf](docs/MiniDBMS_Project_Guide.pdf).
To regenerate it after editing `docs/guide/guide.html`, run `docs\build_guide.bat`.
