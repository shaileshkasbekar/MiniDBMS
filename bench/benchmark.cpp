// MiniDB query performance benchmark.
//
//   minidb_bench [rows] [lookups]        defaults: 100000 rows, 1000 lookups
//
// Builds a table in ./bench_data, then measures insert throughput and compares
// B+ tree index access against full table scans for the same queries.
// Results are printed as a table and written to bench_results.csv.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "engine/database.h"
#include "index/btree.h"

using namespace minidb;
using Clock = std::chrono::steady_clock;

namespace {

struct Measurement {
    std::string name;
    uint64_t ops = 0;
    double totalMs = 0;
    uint64_t rowsExamined = 0;
    uint64_t pageReads = 0;
};

std::vector<Measurement> results;

double msSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// Runs `count` statements produced by makeSql and records the timing.
Measurement run(Database& db, const std::string& name, uint64_t count,
                const std::function<std::string(uint64_t)>& makeSql) {
    Measurement m;
    m.name = name;
    m.ops = count;
    db.resetIoStats();
    auto start = Clock::now();
    for (uint64_t i = 0; i < count; ++i) m.rowsExamined += db.execute(makeSql(i)).rowsExamined;
    m.totalMs = msSince(start);
    m.pageReads = db.ioStats().diskReads;
    results.push_back(m);
    std::printf("  done: %-44s %8.1f ms\n", name.c_str(), m.totalMs);
    return m;
}

double avg(const Measurement& m) { return m.ops ? m.totalMs / static_cast<double>(m.ops) : 0; }

void printTable() {
    std::printf("\n%-46s %8s %12s %12s %14s %12s\n", "Operation", "Ops", "Total ms", "Avg ms/op", "Rows read/op",
                "Disk pg/op");
    std::printf("%s\n", std::string(108, '-').c_str());
    for (const Measurement& m : results) {
        double ops = static_cast<double>(std::max<uint64_t>(m.ops, 1));
        std::printf("%-46s %8llu %12.2f %12.4f %14.1f %12.2f\n", m.name.c_str(),
                    static_cast<unsigned long long>(m.ops), m.totalMs, avg(m),
                    static_cast<double>(m.rowsExamined) / ops, static_cast<double>(m.pageReads) / ops);
    }
}

void writeCsv(const std::string& path) {
    std::ofstream out(path);
    out << "operation,ops,total_ms,avg_ms_per_op,rows_examined_per_op,disk_page_reads_per_op\n";
    for (const Measurement& m : results) {
        double ops = static_cast<double>(std::max<uint64_t>(m.ops, 1));
        out << '"' << m.name << "\"," << m.ops << ',' << m.totalMs << ',' << avg(m) << ','
            << static_cast<double>(m.rowsExamined) / ops << ',' << static_cast<double>(m.pageReads) / ops << '\n';
    }
}

}  // namespace

int main(int argc, char** argv) {
    const uint64_t rows = argc > 1 ? std::stoull(argv[1]) : 100000;
    const uint64_t lookups = argc > 2 ? std::stoull(argv[2]) : 1000;
    const uint64_t scanLookups = std::max<uint64_t>(1, std::min<uint64_t>(lookups, 50));
    if (rows < 1000) {
        std::cerr << "rows must be at least 1000\n";
        return 2;
    }
    const std::string dir = "bench_data";
    std::filesystem::remove_all(dir);

    std::printf("MiniDB benchmark: %llu rows, %llu indexed lookups, %llu full-scan lookups\n",
                static_cast<unsigned long long>(rows), static_cast<unsigned long long>(lookups),
                static_cast<unsigned long long>(scanLookups));

    std::mt19937_64 rng(2024);
    std::vector<int64_t> ids(rows);
    for (uint64_t i = 0; i < rows; ++i) ids[i] = static_cast<int64_t>(i + 1);
    std::shuffle(ids.begin(), ids.end(), rng);  // random insert order stresses the B+ tree
    auto randomId = [&]() { return static_cast<int64_t>(rng() % rows) + 1; };

    bool verified = true;
    {
        auto db = std::make_unique<Database>(dir);
        // uid holds the same value as id but has no index (until step 5),
        // so the same query can be answered both ways.
        db->execute("CREATE TABLE bench (id INT PRIMARY KEY, uid INT, age INT, score DOUBLE, name TEXT)");

        // 1. Bulk insert, 500 rows per INSERT statement.
        const uint64_t batch = 500;
        run(*db, "INSERT (500 rows per statement)", (rows + batch - 1) / batch, [&](uint64_t b) {
            std::string sql = "INSERT INTO bench VALUES ";
            for (uint64_t i = b * batch; i < std::min(rows, (b + 1) * batch); ++i) {
                int64_t id = ids[i];
                sql += (i == b * batch ? "(" : ",(") + std::to_string(id) + "," + std::to_string(id) + "," +
                       std::to_string(18 + id % 60) + "," + std::to_string(id % 1000) + ".5,'user_" +
                       std::to_string(id) + "')";
            }
            return sql;
        });
        results.back().name = "INSERT " + std::to_string(rows) + " rows (500/stmt)";

        // 2. Point lookups: indexed (PK) vs full scan (uid).
        Measurement pkPoint = run(*db, "Point lookup  WHERE id = k   [B+ tree]", lookups,
                                  [&](uint64_t) { return "SELECT * FROM bench WHERE id = " + std::to_string(randomId()); });
        Measurement scanPoint = run(*db, "Point lookup  WHERE uid = k  [full scan]", scanLookups, [&](uint64_t) {
            return "SELECT * FROM bench WHERE uid = " + std::to_string(randomId());
        });

        // 3. Range queries over 1000 consecutive keys.
        const int64_t span = 1000;
        auto rangeStart = [&]() { return static_cast<int64_t>(rng() % (rows - span)) + 1; };
        Measurement pkRange = run(*db, "Range COUNT   id BETWEEN (1000 keys) [B+ tree]", 100, [&](uint64_t) {
            int64_t a = rangeStart();
            return "SELECT COUNT(*) FROM bench WHERE id BETWEEN " + std::to_string(a) + " AND " +
                   std::to_string(a + span - 1);
        });
        Measurement scanRange = run(*db, "Range COUNT   uid BETWEEN (1000 keys) [scan]", 20, [&](uint64_t) {
            int64_t a = rangeStart();
            return "SELECT COUNT(*) FROM bench WHERE uid BETWEEN " + std::to_string(a) + " AND " +
                   std::to_string(a + span - 1);
        });

        // Sanity check: both access paths return identical rows.
        for (int i = 0; i < 20; ++i) {
            std::string k = std::to_string(randomId());
            QueryResult a = db->execute("SELECT * FROM bench WHERE id = " + k);
            QueryResult b = db->execute("SELECT * FROM bench WHERE uid = " + k);
            if (a.rows.size() != 1 || b.rows.size() != 1 || a.rows[0] != b.rows[0]) verified = false;
        }
        if (db->execute("SELECT COUNT(*) FROM bench").rows[0][0].asInt() != static_cast<int64_t>(rows)) verified = false;

        // 4. Build a secondary index and repeat the uid lookups.
        auto start = Clock::now();
        db->execute("CREATE INDEX idx_uid ON bench (uid)");
        results.push_back({"CREATE INDEX on uid (" + std::to_string(rows) + " rows)", 1, msSince(start), rows, 0});
        Measurement uidPoint = run(*db, "Point lookup  WHERE uid = k  [new index]", lookups, [&](uint64_t) {
            return "SELECT * FROM bench WHERE uid = " + std::to_string(randomId());
        });

        // 5. Updates and deletes located through the PK index.
        run(*db, "UPDATE ... WHERE id = k      [B+ tree]", lookups, [&](uint64_t) {
            return "UPDATE bench SET age = age + 1, score = score * 2 WHERE id = " + std::to_string(randomId());
        });
        run(*db, "UPDATE ... WHERE age = k     [full scan]", 10, [&](uint64_t i) {
            return "UPDATE bench SET score = 0 WHERE age = " + std::to_string(1000 + i);  // matches nothing
        });
        std::vector<int64_t> victims(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(lookups / 2));
        run(*db, "DELETE ... WHERE id = k      [B+ tree]", victims.size(),
            [&](uint64_t i) { return "DELETE FROM bench WHERE id = " + std::to_string(victims[i]); });

        std::printf("\nSpeed-up from the B+ tree index:\n");
        std::printf("  point lookup (PK index vs scan) : %8.1fx faster\n", avg(scanPoint) / avg(pkPoint));
        std::printf("  point lookup (new uid index)    : %8.1fx faster than before the index\n",
                    avg(scanPoint) / avg(uidPoint));
        std::printf("  1000-key range COUNT            : %8.1fx faster\n", avg(scanRange) / avg(pkRange));
    }

    // 6. Reopen from disk (persistence + startup cost).
    {
        auto start = Clock::now();
        Database db(dir);
        int64_t remaining = db.execute("SELECT COUNT(*) FROM bench").rows[0][0].asInt();
        results.push_back({"Reopen database + COUNT(*)", 1, msSince(start), static_cast<uint64_t>(remaining), 0});
        if (remaining != static_cast<int64_t>(rows - lookups / 2)) verified = false;
    }

    // 7. Raw B+ tree performance without the SQL layer.
    {
        const std::string path = dir + "/raw_tree.idx";
        BPlusTree tree(path);
        auto start = Clock::now();
        for (int64_t k : ids) tree.insert(k, static_cast<uint64_t>(k));
        results.push_back({"Raw B+ tree insert (random order)", rows, msSince(start), 0, 0});
        start = Clock::now();
        uint64_t found = 0;
        for (uint64_t i = 0; i < rows; ++i) found += tree.containsKey(randomId()) ? 1 : 0;
        results.push_back({"Raw B+ tree lookup", rows, msSince(start), 0, 0});
        if (found != rows) verified = false;
        std::string err;
        if (!tree.verify(err)) verified = false;
        std::printf("\nRaw B+ tree: %llu keys, height %u, %u pages (%.1f MB)\n",
                    static_cast<unsigned long long>(tree.size()), tree.height(), tree.pager().pageCount(),
                    tree.pager().pageCount() * PAGE_SIZE / (1024.0 * 1024.0));
    }

    // 8. Join algorithms: the same join forced to each algorithm, then the
    //    optimizer's own choice. All must return the same number of rows.
    {
        const std::string jdir = "bench_join";
        std::filesystem::remove_all(jdir);
        Database db(jdir, DatabaseOptions{false, 2048});
        const uint64_t orders = std::min<uint64_t>(rows, 20000), customers = std::max<uint64_t>(orders / 20, 50);
        db.execute("CREATE TABLE customers (id INT PRIMARY KEY, city TEXT)");
        db.execute("CREATE TABLE orders (id INT PRIMARY KEY, customer INT, amount INT)");
        db.execute("CREATE INDEX orders_customer ON orders (customer)");
        std::string sql;
        for (uint64_t i = 0; i < customers; ++i)
            sql += (sql.empty() ? "INSERT INTO customers VALUES " : ",") + std::string("(") + std::to_string(i) +
                   ", 'city" + std::to_string(i % 10) + "')";
        db.execute(sql);
        for (uint64_t start = 0; start < orders; start += 1000) {
            sql.clear();
            for (uint64_t i = start; i < std::min(orders, start + 1000); ++i)
                sql += (sql.empty() ? "INSERT INTO orders VALUES " : ",") + std::string("(") + std::to_string(i) + ", " +
                       std::to_string(rng() % customers) + ", " + std::to_string(rng() % 1000) + ")";
            db.execute(sql);
        }
        db.execute("ANALYZE");
        const std::string full = "SELECT COUNT(*) FROM customers c JOIN orders o ON o.customer = c.id";
        const std::string selective = "SELECT COUNT(*) FROM customers c JOIN orders o ON o.customer = c.id WHERE c.id < 5";
        std::printf("\nJoin benchmark: %llu customers x %llu orders\n", static_cast<unsigned long long>(customers),
                    static_cast<unsigned long long>(orders));
        for (const auto& [label, query] : {std::pair<std::string, std::string>{"full join", full},
                                           std::pair<std::string, std::string>{"selective join", selective}}) {
            int64_t expected = -1;
            for (JoinStrategy st : {JoinStrategy::NestedLoop, JoinStrategy::Hash, JoinStrategy::SortMerge,
                                    JoinStrategy::IndexNestedLoop, JoinStrategy::Auto}) {
                if (st == JoinStrategy::NestedLoop && label == "full join" && orders > 5000) continue;  // too slow
                db.setJoinStrategy(st);
                QueryResult r;
                auto start = Clock::now();
                const int reps = 3;
                for (int k = 0; k < reps; ++k) r = db.execute(query);
                const double ms = msSince(start);
                const int64_t n = r.rows[0][0].asInt();
                if (expected < 0) expected = n;
                if (n != expected) verified = false;
                std::string chosen = r.accessPath.substr(r.accessPath.rfind('[') + 1);
                chosen.pop_back();
                results.push_back({"Join (" + label + "): " +
                                       (st == JoinStrategy::Auto ? "optimizer -> " + chosen : std::string(joinStrategyName(st))),
                                   static_cast<uint64_t>(reps), ms, r.rowsExamined * reps, 0});
            }
        }
        db.setJoinStrategy(JoinStrategy::Auto);

        // 9. Transactions: autocommit (one log flush per statement) against
        //    one explicit transaction for the same inserts.
        db.execute("CREATE TABLE t (id INT PRIMARY KEY, v INT)");
        const int n = 500;
        auto start = Clock::now();
        for (int i = 0; i < n; ++i) db.execute("INSERT INTO t VALUES (" + std::to_string(i) + ", 1)");
        results.push_back({"INSERT, autocommit (1 txn per row)", static_cast<uint64_t>(n), msSince(start), 0, 0});
        start = Clock::now();
        db.execute("BEGIN");
        for (int i = n; i < 2 * n; ++i) db.execute("INSERT INTO t VALUES (" + std::to_string(i) + ", 1)");
        db.execute("COMMIT");
        results.push_back({"INSERT, one explicit transaction", static_cast<uint64_t>(n), msSince(start), 0, 0});
        start = Clock::now();
        db.execute("BEGIN");
        db.execute("UPDATE t SET v = 2");
        db.execute("ROLLBACK");
        results.push_back({"UPDATE all rows + ROLLBACK", 1, msSince(start), static_cast<uint64_t>(2 * n), 0});
        if (db.execute("SELECT COUNT(*) FROM t WHERE v = 2").rows[0][0].asInt() != 0) verified = false;
    }

    printTable();
    writeCsv("bench_results.csv");
    std::printf("\nResults written to bench_results.csv\n");
    std::printf("Correctness checks: %s\n", verified ? "PASSED" : "FAILED");
    return verified ? 0 : 1;
}
