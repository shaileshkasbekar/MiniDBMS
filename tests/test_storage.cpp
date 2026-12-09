// Tests for the storage layer: Value, record encoding, Pager, HeapFile.

#include <cstring>
#include <filesystem>
#include <map>
#include <random>

#include "common/value.h"
#include "storage/heap_file.h"
#include "storage/pager.h"
#include "storage/record.h"
#include "test_framework.h"

using namespace minidb;

TEST(value_compare_and_display) {
    CHECK(Value::Int(3).compare(Value::Int(5)) < 0);
    CHECK(Value::Int(5).compare(Value::Double(5.0)) == 0);
    CHECK(Value::Double(2.5).compare(Value::Int(2)) > 0);
    CHECK(Value::Text("abc").compare(Value::Text("abd")) < 0);
    CHECK_THROWS(Value::Text("1").compare(Value::Int(1)));
    CHECK_THROWS(Value::Null().compare(Value::Int(1)));
    CHECK_EQ(Value::Int(42).toString(), std::string("42"));
    CHECK_EQ(Value::Double(3).toString(), std::string("3.0"));
    CHECK_EQ(Value::Double(2.5).toString(), std::string("2.5"));
    CHECK_EQ(Value::Text("it's").toSqlLiteral(), std::string("'it''s'"));
    CHECK(Value::Null() == Value::Null());
    CHECK(Value::Null() != Value::Int(0));
}

TEST(record_roundtrip_with_nulls) {
    auto col = [](const char* name, DataType type) {
        Column c;
        c.name = name;
        c.type = type;
        return c;
    };
    std::vector<Column> cols = {col("id", DataType::Int), col("name", DataType::Text), col("score", DataType::Double),
                                col("note", DataType::Text)};
    Row row = {Value::Int(-7), Value::Text("Alice"), Value::Double(91.25), Value::Null()};
    std::string bytes = serializeRow(row, cols);
    Row back = deserializeRow(bytes.data(), bytes.size(), cols);
    CHECK_EQ(back.size(), row.size());
    for (size_t i = 0; i < row.size(); ++i) CHECK_EQ(back[i], row[i]);
    CHECK(back[3].isNull());
    CHECK_THROWS(deserializeRow(bytes.data(), 3, cols));  // truncated
}

TEST(pager_persists_pages_with_small_cache) {
    std::string dir = mtest::freshDir("pager");
    std::string path = dir + "/pages.db";
    {
        Pager pager(path, 8);  // tiny cache forces evictions
        for (int i = 0; i < 50; ++i) {
            PageId id = pager.allocatePage();
            CHECK_EQ(id, static_cast<PageId>(i));
            char* p = pager.write(id);
            std::memcpy(p, &i, sizeof(i));
            p[PAGE_SIZE - 1] = static_cast<char>(i);
        }
        CHECK(pager.stats().diskWrites > 0);  // evictions wrote dirty pages
    }
    CHECK_EQ(std::filesystem::file_size(path), static_cast<uintmax_t>(50 * PAGE_SIZE));
    Pager pager(path, 8);
    CHECK_EQ(pager.pageCount(), 50u);
    for (int i = 49; i >= 0; --i) {
        const char* p = pager.read(static_cast<PageId>(i));
        int v;
        std::memcpy(&v, p, sizeof(v));
        CHECK_EQ(v, i);
        CHECK_EQ(p[PAGE_SIZE - 1], static_cast<char>(i));
    }
    CHECK_THROWS(pager.read(50));
}

TEST(heap_insert_get_erase_update) {
    std::string dir = mtest::freshDir("heap_basic");
    HeapFile heap(dir + "/t.tbl");
    RowId a = heap.insert("hello");
    RowId b = heap.insert("world!");
    CHECK_EQ(heap.rowCount(), 2u);

    std::string out;
    CHECK(heap.get(a, out));
    CHECK_EQ(out, std::string("hello"));
    CHECK(heap.get(b, out));
    CHECK_EQ(out, std::string("world!"));

    // Shrinking and growing updates keep the RowId while the page has room.
    CHECK(heap.update(a, "hi") == a);
    CHECK(heap.get(a, out));
    CHECK_EQ(out, std::string("hi"));
    CHECK(heap.update(a, std::string(300, 'x')) == a);
    CHECK(heap.get(a, out));
    CHECK_EQ(out, std::string(300, 'x'));

    CHECK(heap.erase(b));
    CHECK(!heap.get(b, out));
    CHECK(!heap.erase(b));
    CHECK_EQ(heap.rowCount(), 1u);

    CHECK_THROWS(heap.insert(std::string(HeapFile::MAX_RECORD_SIZE + 1, 'z')));
    CHECK_THROWS(heap.insert(""));
}

TEST(heap_many_rows_scan_and_reopen) {
    std::string dir = mtest::freshDir("heap_many");
    std::string path = dir + "/t.tbl";
    std::map<uint64_t, std::string> expected;
    {
        HeapFile heap(path, 16);
        for (int i = 0; i < 5000; ++i) {
            std::string rec = "row-" + std::to_string(i) + std::string(i % 50, '#');
            expected[heap.insert(rec).pack()] = rec;
        }
        // Delete every third row.
        int i = 0;
        for (auto it = expected.begin(); it != expected.end();) {
            if (i++ % 3 == 0) {
                CHECK(heap.erase(RowId::unpack(it->first)));
                it = expected.erase(it);
            } else {
                ++it;
            }
        }
        CHECK(heap.pager().pageCount() > 10);  // spans many pages
    }
    HeapFile heap(path, 16);
    CHECK_EQ(heap.rowCount(), expected.size());
    size_t seen = 0;
    heap.scan([&](RowId rid, const char* data, size_t len) {
        auto it = expected.find(rid.pack());
        if (it == expected.end() || it->second != std::string(data, len)) throw std::runtime_error("scan mismatch");
        ++seen;
        return true;
    });
    CHECK_EQ(seen, expected.size());
}

TEST(heap_random_ops_match_reference_model) {
    std::string dir = mtest::freshDir("heap_random");
    HeapFile heap(dir + "/t.tbl", 16);
    std::map<uint64_t, std::string> model;
    std::mt19937 rng(12345);
    for (int step = 0; step < 20000; ++step) {
        int op = static_cast<int>(rng() % 10);
        if (op < 5 || model.empty()) {
            std::string rec(1 + rng() % 400, static_cast<char>('a' + rng() % 26));
            model[heap.insert(rec).pack()] = rec;
        } else {
            auto it = model.begin();
            std::advance(it, rng() % model.size());
            RowId rid = RowId::unpack(it->first);
            if (op < 8) {
                std::string rec(1 + rng() % 800, static_cast<char>('A' + rng() % 26));
                RowId moved = heap.update(rid, rec);
                model.erase(it);
                CHECK(model.find(moved.pack()) == model.end());
                model[moved.pack()] = rec;
            } else {
                CHECK(heap.erase(rid));
                model.erase(it);
            }
        }
    }
    CHECK_EQ(heap.rowCount(), model.size());
    std::string out;
    for (const auto& [packed, rec] : model) {
        CHECK(heap.get(RowId::unpack(packed), out));
        CHECK(out == rec);
    }
}

int main() { return mtest::runAll(); }
