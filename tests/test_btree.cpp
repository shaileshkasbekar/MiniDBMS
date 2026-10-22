// Tests for the disk-based B+ tree index.

#include <algorithm>
#include <random>
#include <set>

#include "index/btree.h"
#include "test_framework.h"

using namespace minidb;

namespace {

using Model = std::set<std::pair<int64_t, uint64_t>>;

void checkTree(BPlusTree& tree, const Model& model) {
    std::string err;
    if (!tree.verify(err)) MT_FAIL("B+ tree invariant violated: " << err);
    CHECK_EQ(tree.size(), model.size());
    std::vector<std::pair<int64_t, uint64_t>> all;
    tree.scanRange(std::nullopt, std::nullopt, [&](int64_t k, uint64_t r) {
        all.emplace_back(k, r);
        return true;
    });
    CHECK(all == std::vector<std::pair<int64_t, uint64_t>>(model.begin(), model.end()));
}

}  // namespace

TEST(btree_empty_tree) {
    std::string dir = mtest::freshDir("bt_empty");
    BPlusTree tree(dir + "/i.idx");
    CHECK_EQ(tree.size(), 0u);
    CHECK_EQ(tree.height(), 1u);
    CHECK(!tree.containsKey(5));
    CHECK(tree.find(5).empty());
    CHECK(!tree.erase(5, 1));
    checkTree(tree, {});
}

TEST(btree_sequential_insert_splits_and_lookup) {
    std::string dir = mtest::freshDir("bt_seq");
    BPlusTree tree(dir + "/i.idx", 4, 4);
    Model model;
    for (int64_t k = 1; k <= 1000; ++k) {
        CHECK(tree.insert(k, static_cast<uint64_t>(k * 10)));
        model.insert({k, static_cast<uint64_t>(k * 10)});
    }
    CHECK(!tree.insert(500, 5000));  // exact duplicate entry rejected
    CHECK(tree.height() >= 5);
    checkTree(tree, model);
    for (int64_t k = 1; k <= 1000; ++k) {
        auto rids = tree.find(k);
        CHECK_EQ(rids.size(), 1u);
        CHECK_EQ(rids[0], static_cast<uint64_t>(k * 10));
    }
    CHECK(!tree.containsKey(0));
    CHECK(!tree.containsKey(1001));
}

TEST(btree_duplicate_keys_with_distinct_rids) {
    std::string dir = mtest::freshDir("bt_dup");
    BPlusTree tree(dir + "/i.idx", 3, 3);
    Model model;
    for (uint64_t r = 0; r < 200; ++r) {
        int64_t key = static_cast<int64_t>(r % 7);
        CHECK(tree.insert(key, r));
        model.insert({key, r});
    }
    checkTree(tree, model);
    CHECK_EQ(tree.find(3).size(), 29u);  // r = 3, 10, ..., 199
    CHECK(tree.erase(3, 10));
    CHECK(!tree.erase(3, 10));
    model.erase({3, 10});
    CHECK_EQ(tree.find(3).size(), 28u);
    checkTree(tree, model);
}

TEST(btree_range_scan_bounds) {
    std::string dir = mtest::freshDir("bt_range");
    BPlusTree tree(dir + "/i.idx", 5, 5);
    for (int64_t k = 0; k < 100; k += 2) tree.insert(k, static_cast<uint64_t>(k));

    auto collect = [&](std::optional<KeyBound> lo, std::optional<KeyBound> hi) {
        std::vector<int64_t> keys;
        tree.scanRange(lo, hi, [&](int64_t k, uint64_t) {
            keys.push_back(k);
            return true;
        });
        return keys;
    };
    CHECK(collect(KeyBound{10, true}, KeyBound{16, true}) == std::vector<int64_t>({10, 12, 14, 16}));
    CHECK(collect(KeyBound{10, false}, KeyBound{16, false}) == std::vector<int64_t>({12, 14}));
    CHECK(collect(KeyBound{11, true}, KeyBound{15, true}) == std::vector<int64_t>({12, 14}));
    CHECK(collect(std::nullopt, KeyBound{4, true}) == std::vector<int64_t>({0, 2, 4}));
    CHECK(collect(KeyBound{94, false}, std::nullopt) == std::vector<int64_t>({96, 98}));
    CHECK(collect(KeyBound{50, true}, KeyBound{40, true}).empty());
    CHECK_EQ(collect(std::nullopt, std::nullopt).size(), 50u);
}

TEST(btree_randomized_against_std_set_small_fanout) {
    for (uint32_t fanout : {3u, 4u, 7u}) {
        std::string dir = mtest::freshDir("bt_rand_" + std::to_string(fanout));
        BPlusTree tree(dir + "/i.idx", fanout, fanout, 16);
        Model model;
        std::mt19937_64 rng(fanout * 7919);
        for (int step = 0; step < 6000; ++step) {
            int64_t key = static_cast<int64_t>(rng() % 500) - 250;
            uint64_t rid = rng() % 8;
            if (rng() % 3 == 0 && !model.empty()) {
                // Delete an existing entry.
                auto it = model.begin();
                std::advance(it, rng() % model.size());
                CHECK(tree.erase(it->first, it->second));
                model.erase(it);
            } else {
                bool fresh = model.insert({key, rid}).second;
                CHECK_EQ(tree.insert(key, rid), fresh);
            }
            if (step % 500 == 0) checkTree(tree, model);
        }
        checkTree(tree, model);
        // Delete everything: tree must collapse back to a single empty leaf.
        for (const auto& [k, r] : Model(model)) {
            CHECK(tree.erase(k, r));
            model.erase({k, r});
        }
        checkTree(tree, model);
        CHECK_EQ(tree.height(), 1u);
    }
}

TEST(btree_persists_after_reopen_and_reuses_pages) {
    std::string dir = mtest::freshDir("bt_persist");
    std::string path = dir + "/i.idx";
    Model model;
    {
        BPlusTree tree(path, 8, 8);
        for (int64_t k = 0; k < 3000; ++k) {
            tree.insert(k * 3, static_cast<uint64_t>(k));
            model.insert({k * 3, static_cast<uint64_t>(k)});
        }
    }
    PageId pagesAfterBuild;
    {
        BPlusTree tree(path);  // fan-out is read back from the file
        checkTree(tree, model);
        pagesAfterBuild = tree.pager().pageCount();
        // Delete and re-insert half the keys: freed pages must be reused.
        for (int64_t k = 0; k < 1500; ++k) tree.erase(k * 3, static_cast<uint64_t>(k));
        for (int64_t k = 0; k < 1500; ++k) tree.insert(k * 3, static_cast<uint64_t>(k));
        checkTree(tree, model);
        CHECK(tree.pager().pageCount() <= pagesAfterBuild + 2);
    }
    BPlusTree tree(path);
    checkTree(tree, model);
}

TEST(btree_large_default_fanout) {
    std::string dir = mtest::freshDir("bt_large");
    BPlusTree tree(dir + "/i.idx");
    std::vector<int64_t> keys(200000);
    for (size_t i = 0; i < keys.size(); ++i) keys[i] = static_cast<int64_t>(i);
    std::shuffle(keys.begin(), keys.end(), std::mt19937(42));
    for (int64_t k : keys) tree.insert(k, static_cast<uint64_t>(k) + 1);
    std::string err;
    if (!tree.verify(err)) MT_FAIL(err);
    CHECK_EQ(tree.size(), 200000u);
    CHECK(tree.height() <= 3);  // high fan-out keeps the tree shallow
    for (int64_t k = 0; k < 200000; k += 997) {
        auto r = tree.find(k);
        CHECK(r.size() == 1 && r[0] == static_cast<uint64_t>(k) + 1);
    }
}

int main() { return mtest::runAll(); }
