#include "index/btree.h"

#include <algorithm>
#include <cstring>
#include <limits>

#include "common/value.h"

namespace minidb {

namespace {

constexpr char BTREE_MAGIC[8] = {'M', 'D', 'B', 'B', 'T', 'R', 'E', '1'};

// Node page layout:
//   [0] u8 isLeaf  [4] u32 keyCount  [8] u32 nextLeaf  [16..] payload
// Leaf payload:     entries (i64 key, u64 rid), 16 bytes each.
// Internal payload: (INTERNAL_CAPACITY + 1) u32 child ids, then the entries.
constexpr size_t NODE_HDR = 16;
constexpr size_t ENTRY_SIZE = 16;
constexpr size_t INTERNAL_KEYS_OFF = NODE_HDR + (BPlusTree::INTERNAL_CAPACITY + 1) * 4;
static_assert(NODE_HDR + BPlusTree::LEAF_CAPACITY * ENTRY_SIZE <= PAGE_SIZE, "leaf does not fit in a page");
static_assert(INTERNAL_KEYS_OFF + BPlusTree::INTERNAL_CAPACITY * ENTRY_SIZE <= PAGE_SIZE,
              "internal node does not fit in a page");

template <typename T>
T rd(const char* p, size_t off) {
    T v;
    std::memcpy(&v, p + off, sizeof(T));
    return v;
}
template <typename T>
void wr(char* p, size_t off, T v) {
    std::memcpy(p + off, &v, sizeof(T));
}

}  // namespace

BPlusTree::BPlusTree(const std::string& path, uint32_t maxLeafKeys, uint32_t maxInternalKeys, size_t cachePages)
    : pager_(path, cachePages) {
    if (pager_.pageCount() == 0) {
        if (maxLeafKeys < 3 || maxLeafKeys > LEAF_CAPACITY || maxInternalKeys < 3 ||
            maxInternalKeys > INTERNAL_CAPACITY)
            throw DbError("invalid B+ tree fan-out");
        maxLeaf_ = maxLeafKeys;
        maxInternal_ = maxInternalKeys;
        pager_.allocatePage();  // page 0 = metadata
        root_ = pager_.allocatePage();
        writeNode(root_, Node{});
        writeMeta();
        pager_.flush();
        return;
    }
    const char* m = pager_.read(0);
    if (std::memcmp(m, BTREE_MAGIC, 8) != 0) throw DbError("'" + path + "' is not a MiniDB index file");
    root_ = rd<uint32_t>(m, 8);
    height_ = rd<uint32_t>(m, 12);
    count_ = rd<uint64_t>(m, 16);
    freeHead_ = rd<uint32_t>(m, 24);
    maxLeaf_ = rd<uint32_t>(m, 28);
    maxInternal_ = rd<uint32_t>(m, 32);
}

void BPlusTree::writeMeta() {
    char* m = pager_.write(0);
    std::memcpy(m, BTREE_MAGIC, 8);
    wr<uint32_t>(m, 8, root_);
    wr<uint32_t>(m, 12, height_);
    wr<uint64_t>(m, 16, count_);
    wr<uint32_t>(m, 24, freeHead_);
    wr<uint32_t>(m, 28, maxLeaf_);
    wr<uint32_t>(m, 32, maxInternal_);
}

BPlusTree::Node BPlusTree::readNode(PageId pid) {
    const char* p = pager_.read(pid);
    Node n;
    n.leaf = p[0] != 0;
    const uint32_t count = rd<uint32_t>(p, 4);
    n.next = rd<uint32_t>(p, 8);
    if (count > (n.leaf ? LEAF_CAPACITY : INTERNAL_CAPACITY)) throw DbError("corrupt B+ tree node");

    const size_t keyOff = n.leaf ? NODE_HDR : INTERNAL_KEYS_OFF;
    n.keys.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        n.keys[i].key = rd<int64_t>(p, keyOff + i * ENTRY_SIZE);
        n.keys[i].rid = rd<uint64_t>(p, keyOff + i * ENTRY_SIZE + 8);
    }
    if (!n.leaf) {
        n.children.resize(count + 1);
        for (uint32_t i = 0; i <= count; ++i) n.children[i] = rd<uint32_t>(p, NODE_HDR + i * 4);
    }
    return n;
}

void BPlusTree::writeNode(PageId pid, const Node& n) {
    char* p = pager_.write(pid);
    std::memset(p, 0, PAGE_SIZE);
    p[0] = n.leaf ? 1 : 0;
    wr<uint32_t>(p, 4, static_cast<uint32_t>(n.keys.size()));
    wr<uint32_t>(p, 8, n.leaf ? n.next : INVALID_PAGE);
    const size_t keyOff = n.leaf ? NODE_HDR : INTERNAL_KEYS_OFF;
    for (size_t i = 0; i < n.keys.size(); ++i) {
        wr<int64_t>(p, keyOff + i * ENTRY_SIZE, n.keys[i].key);
        wr<uint64_t>(p, keyOff + i * ENTRY_SIZE + 8, n.keys[i].rid);
    }
    if (!n.leaf)
        for (size_t i = 0; i < n.children.size(); ++i) wr<uint32_t>(p, NODE_HDR + i * 4, n.children[i]);
}

PageId BPlusTree::allocNode() {
    if (freeHead_ == INVALID_PAGE) return pager_.allocatePage();
    PageId pid = freeHead_;
    freeHead_ = rd<uint32_t>(pager_.read(pid), 0);
    return pid;
}

void BPlusTree::freeNode(PageId pid) {
    char* p = pager_.write(pid);
    std::memset(p, 0, PAGE_SIZE);
    wr<uint32_t>(p, 0, freeHead_);
    freeHead_ = pid;
}

size_t BPlusTree::minKeys(const Node& n) const { return n.leaf ? (maxLeaf_ + 1) / 2 : maxInternal_ / 2; }

size_t BPlusTree::childIndex(const Node& n, const BTreeEntry& e) {
    return static_cast<size_t>(std::upper_bound(n.keys.begin(), n.keys.end(), e) - n.keys.begin());
}

PageId BPlusTree::findLeaf(const BTreeEntry& e) {
    PageId pid = root_;
    for (;;) {
        Node n = readNode(pid);
        if (n.leaf) return pid;
        pid = n.children[childIndex(n, e)];
    }
}

// ---------------------------------------------------------------- insertion

bool BPlusTree::insert(int64_t key, uint64_t rid) {
    bool inserted = false;
    auto split = insertRec(root_, BTreeEntry{key, rid}, inserted);
    if (split) {  // root was split -> tree grows by one level
        Node newRoot;
        newRoot.leaf = false;
        newRoot.keys = {split->first};
        newRoot.children = {root_, split->second};
        PageId id = allocNode();
        writeNode(id, newRoot);
        root_ = id;
        ++height_;
    }
    if (inserted) ++count_;
    writeMeta();
    return inserted;
}

std::optional<BPlusTree::Split> BPlusTree::insertRec(PageId pid, const BTreeEntry& e, bool& inserted) {
    Node n = readNode(pid);

    if (n.leaf) {
        auto it = std::lower_bound(n.keys.begin(), n.keys.end(), e);
        if (it != n.keys.end() && *it == e) return std::nullopt;  // duplicate entry
        n.keys.insert(it, e);
        inserted = true;
        if (n.keys.size() <= maxLeaf_) {
            writeNode(pid, n);
            return std::nullopt;
        }
        // Split the leaf: upper half moves to a new right sibling.
        const size_t mid = n.keys.size() / 2;
        Node right;
        right.keys.assign(n.keys.begin() + static_cast<std::ptrdiff_t>(mid), n.keys.end());
        n.keys.resize(mid);
        PageId rightId = allocNode();
        right.next = n.next;
        n.next = rightId;
        writeNode(pid, n);
        writeNode(rightId, right);
        return Split{right.keys.front(), rightId};
    }

    const size_t i = childIndex(n, e);
    auto childSplit = insertRec(n.children[i], e, inserted);
    if (!childSplit) return std::nullopt;

    n.keys.insert(n.keys.begin() + static_cast<std::ptrdiff_t>(i), childSplit->first);
    n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(i) + 1, childSplit->second);
    if (n.keys.size() <= maxInternal_) {
        writeNode(pid, n);
        return std::nullopt;
    }
    // Split the internal node: the middle key moves up to the parent.
    const size_t mid = n.keys.size() / 2;
    const BTreeEntry separator = n.keys[mid];
    Node right;
    right.leaf = false;
    right.keys.assign(n.keys.begin() + static_cast<std::ptrdiff_t>(mid) + 1, n.keys.end());
    right.children.assign(n.children.begin() + static_cast<std::ptrdiff_t>(mid) + 1, n.children.end());
    n.keys.resize(mid);
    n.children.resize(mid + 1);
    PageId rightId = allocNode();
    writeNode(pid, n);
    writeNode(rightId, right);
    return Split{separator, rightId};
}

// ----------------------------------------------------------------- deletion

bool BPlusTree::erase(int64_t key, uint64_t rid) {
    if (!eraseRec(root_, BTreeEntry{key, rid})) return false;
    --count_;
    Node root = readNode(root_);
    if (!root.leaf && root.keys.empty()) {  // root has a single child -> shrink
        PageId old = root_;
        root_ = root.children[0];
        freeNode(old);
        --height_;
    }
    writeMeta();
    return true;
}

bool BPlusTree::eraseRec(PageId pid, const BTreeEntry& e) {
    Node n = readNode(pid);
    if (n.leaf) {
        auto it = std::lower_bound(n.keys.begin(), n.keys.end(), e);
        if (it == n.keys.end() || !(*it == e)) return false;
        n.keys.erase(it);
        writeNode(pid, n);
        return true;
    }
    const size_t i = childIndex(n, e);
    if (!eraseRec(n.children[i], e)) return false;
    Node child = readNode(n.children[i]);
    if (child.keys.size() < minKeys(child)) {
        rebalanceChild(n, i);
        writeNode(pid, n);
    }
    return true;
}

void BPlusTree::rebalanceChild(Node& parent, size_t i) {
    const PageId childId = parent.children[i];
    Node child = readNode(childId);

    // 1) Borrow from the left sibling.
    if (i > 0) {
        const PageId leftId = parent.children[i - 1];
        Node left = readNode(leftId);
        if (left.keys.size() > minKeys(left)) {
            if (child.leaf) {
                child.keys.insert(child.keys.begin(), left.keys.back());
                left.keys.pop_back();
                parent.keys[i - 1] = child.keys.front();
            } else {
                child.keys.insert(child.keys.begin(), parent.keys[i - 1]);
                child.children.insert(child.children.begin(), left.children.back());
                parent.keys[i - 1] = left.keys.back();
                left.keys.pop_back();
                left.children.pop_back();
            }
            writeNode(leftId, left);
            writeNode(childId, child);
            return;
        }
    }
    // 2) Borrow from the right sibling.
    if (i + 1 < parent.children.size()) {
        const PageId rightId = parent.children[i + 1];
        Node right = readNode(rightId);
        if (right.keys.size() > minKeys(right)) {
            if (child.leaf) {
                child.keys.push_back(right.keys.front());
                right.keys.erase(right.keys.begin());
                parent.keys[i] = right.keys.front();
            } else {
                child.keys.push_back(parent.keys[i]);
                child.children.push_back(right.children.front());
                parent.keys[i] = right.keys.front();
                right.keys.erase(right.keys.begin());
                right.children.erase(right.children.begin());
            }
            writeNode(rightId, right);
            writeNode(childId, child);
            return;
        }
    }
    // 3) Merge with a sibling (both are at minimum size).
    mergeChildren(parent, i > 0 ? i - 1 : i);
}

void BPlusTree::mergeChildren(Node& parent, size_t s) {
    const PageId leftId = parent.children[s];
    const PageId rightId = parent.children[s + 1];
    Node left = readNode(leftId);
    Node right = readNode(rightId);
    if (left.leaf) {
        left.keys.insert(left.keys.end(), right.keys.begin(), right.keys.end());
        left.next = right.next;
    } else {
        left.keys.push_back(parent.keys[s]);
        left.keys.insert(left.keys.end(), right.keys.begin(), right.keys.end());
        left.children.insert(left.children.end(), right.children.begin(), right.children.end());
    }
    parent.keys.erase(parent.keys.begin() + static_cast<std::ptrdiff_t>(s));
    parent.children.erase(parent.children.begin() + static_cast<std::ptrdiff_t>(s) + 1);
    writeNode(leftId, left);
    freeNode(rightId);
}

// ------------------------------------------------------------------ lookups

void BPlusTree::scanRange(std::optional<KeyBound> lo, std::optional<KeyBound> hi,
                          const std::function<bool(int64_t, uint64_t)>& fn) {
    const BTreeEntry start{lo ? lo->key : std::numeric_limits<int64_t>::min(), 0};
    PageId pid = findLeaf(start);
    while (pid != INVALID_PAGE) {
        Node n = readNode(pid);
        for (const BTreeEntry& e : n.keys) {
            if (lo && (e.key < lo->key || (!lo->inclusive && e.key == lo->key))) continue;
            if (hi && (e.key > hi->key || (!hi->inclusive && e.key == hi->key))) return;
            if (!fn(e.key, e.rid)) return;
        }
        pid = n.next;
    }
}

std::vector<uint64_t> BPlusTree::find(int64_t key) {
    std::vector<uint64_t> rids;
    scanRange(KeyBound{key, true}, KeyBound{key, true}, [&](int64_t, uint64_t rid) {
        rids.push_back(rid);
        return true;
    });
    return rids;
}

bool BPlusTree::containsKey(int64_t key) {
    bool found = false;
    scanRange(KeyBound{key, true}, KeyBound{key, true}, [&](int64_t, uint64_t) {
        found = true;
        return false;
    });
    return found;
}

// ------------------------------------------------------------- verification

bool BPlusTree::verify(std::string& error) {
    std::vector<PageId> leaves;
    uint64_t total = 0;
    int leafDepth = -1;
    if (!verifyNode(root_, nullptr, nullptr, 1, true, leaves, total, leafDepth, error)) return false;
    if (leafDepth != static_cast<int>(height_)) {
        error = "stored height " + std::to_string(height_) + " != actual " + std::to_string(leafDepth);
        return false;
    }
    if (total != count_) {
        error = "stored count " + std::to_string(count_) + " != actual " + std::to_string(total);
        return false;
    }
    for (size_t i = 0; i < leaves.size(); ++i) {
        PageId expected = i + 1 < leaves.size() ? leaves[i + 1] : INVALID_PAGE;
        if (readNode(leaves[i]).next != expected) {
            error = "broken leaf chain at page " + std::to_string(leaves[i]);
            return false;
        }
    }
    return true;
}

bool BPlusTree::verifyNode(PageId pid, const BTreeEntry* lo, const BTreeEntry* hi, int depth, bool isRoot,
                           std::vector<PageId>& leaves, uint64_t& total, int& leafDepth, std::string& error) {
    Node n = readNode(pid);
    const std::string where = " (page " + std::to_string(pid) + ")";
    for (size_t i = 0; i < n.keys.size(); ++i) {
        if (i > 0 && !(n.keys[i - 1] < n.keys[i])) return error = "keys not sorted" + where, false;
        if (lo && n.keys[i] < *lo) return error = "key below lower bound" + where, false;
        if (hi && !(n.keys[i] < *hi)) return error = "key above upper bound" + where, false;
    }
    if (!isRoot && n.keys.size() < minKeys(n)) return error = "node underflow" + where, false;
    if (n.keys.size() > (n.leaf ? maxLeaf_ : maxInternal_)) return error = "node overflow" + where, false;

    if (n.leaf) {
        if (leafDepth < 0) leafDepth = depth;
        if (leafDepth != depth) return error = "leaves at different depths" + where, false;
        leaves.push_back(pid);
        total += n.keys.size();
        return true;
    }
    if (n.keys.empty()) return error = "empty internal node" + where, false;
    if (n.children.size() != n.keys.size() + 1) return error = "bad child count" + where, false;
    for (size_t i = 0; i < n.children.size(); ++i) {
        const BTreeEntry* childLo = i == 0 ? lo : &n.keys[i - 1];
        const BTreeEntry* childHi = i == n.keys.size() ? hi : &n.keys[i];
        if (!verifyNode(n.children[i], childLo, childHi, depth + 1, false, leaves, total, leafDepth, error))
            return false;
    }
    return true;
}

}  // namespace minidb
