#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "storage/pager.h"

namespace minidb {

// One index entry. Entries are ordered by (key, rid), which makes every entry
// unique even when the indexed column has duplicate values.
struct BTreeEntry {
    int64_t key;
    uint64_t rid;
};
inline bool operator<(const BTreeEntry& a, const BTreeEntry& b) {
    return a.key < b.key || (a.key == b.key && a.rid < b.rid);
}
inline bool operator==(const BTreeEntry& a, const BTreeEntry& b) { return a.key == b.key && a.rid == b.rid; }

struct KeyBound {
    int64_t key;
    bool inclusive;
};

// Disk-based B+ tree mapping 64-bit integer keys to row ids.
//
// File layout: page 0 = metadata (root, height, entry count, free list,
// fan-out); every other page is one node. Leaves hold the entries and are
// linked left-to-right for range scans. Internal node child i holds entries e
// with keys[i-1] <= e < keys[i]. Deletes rebalance by borrowing from or
// merging with a sibling; freed pages are reused through a free list.
class BPlusTree {
public:
    static constexpr uint32_t LEAF_CAPACITY = 255;      // max entries per leaf page
    static constexpr uint32_t INTERNAL_CAPACITY = 203;  // max keys per internal page

    // maxLeafKeys / maxInternalKeys can be lowered (minimum 3) to force deep
    // trees in tests. They are stored in the file and reused on reopen.
    explicit BPlusTree(const std::string& path, uint32_t maxLeafKeys = LEAF_CAPACITY,
                       uint32_t maxInternalKeys = INTERNAL_CAPACITY, size_t cachePages = 512);

    bool insert(int64_t key, uint64_t rid);  // false if (key, rid) already present
    bool erase(int64_t key, uint64_t rid);   // false if not present
    bool containsKey(int64_t key);
    std::vector<uint64_t> find(int64_t key);

    // Visits entries in key order within the optional bounds.
    // The callback returns false to stop. It must not modify this tree.
    void scanRange(std::optional<KeyBound> lo, std::optional<KeyBound> hi,
                   const std::function<bool(int64_t, uint64_t)>& fn);

    uint64_t size() const { return count_; }
    uint32_t height() const { return height_; }
    void flush() { pager_.flush(); }
    Pager& pager() { return pager_; }

    // Full structural check (ordering, key ranges, fill factor, balance,
    // leaf chain, entry count). Used by the tests.
    bool verify(std::string& error);

private:
    struct Node {
        bool leaf = true;
        PageId next = INVALID_PAGE;  // right sibling (leaves only)
        std::vector<BTreeEntry> keys;
        std::vector<PageId> children;  // internal only: keys.size() + 1
    };
    using Split = std::pair<BTreeEntry, PageId>;  // separator, new right node

    Node readNode(PageId pid);
    void writeNode(PageId pid, const Node& node);
    PageId allocNode();
    void freeNode(PageId pid);
    void writeMeta();
    size_t minKeys(const Node& node) const;
    static size_t childIndex(const Node& node, const BTreeEntry& e);
    PageId findLeaf(const BTreeEntry& e);

    std::optional<Split> insertRec(PageId pid, const BTreeEntry& e, bool& inserted);
    bool eraseRec(PageId pid, const BTreeEntry& e);
    void rebalanceChild(Node& parent, size_t idx);
    void mergeChildren(Node& parent, size_t leftIdx);
    bool verifyNode(PageId pid, const BTreeEntry* lo, const BTreeEntry* hi, int depth, bool isRoot,
                    std::vector<PageId>& leaves, uint64_t& total, int& leafDepth, std::string& error);

    Pager pager_;
    PageId root_ = INVALID_PAGE;
    uint32_t height_ = 1;
    uint64_t count_ = 0;
    PageId freeHead_ = INVALID_PAGE;
    uint32_t maxLeaf_ = LEAF_CAPACITY;
    uint32_t maxInternal_ = INTERNAL_CAPACITY;
};

}  // namespace minidb
