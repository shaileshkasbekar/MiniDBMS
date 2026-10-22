#pragma once

#include <cstdint>
#include <fstream>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>

namespace minidb {

constexpr uint32_t PAGE_SIZE = 4096;
using PageId = uint32_t;
constexpr PageId INVALID_PAGE = 0xFFFFFFFFu;

struct PagerStats {
    uint64_t diskReads = 0;
    uint64_t diskWrites = 0;
    uint64_t cacheHits = 0;
};

// The Pager divides a file into fixed-size 4 KB pages and keeps recently used
// pages in an LRU buffer cache. Dirty pages are written back on eviction and
// on flush().
//
// Pointer rule: a pointer returned by read()/write() stays valid only until
// the next read(), write() or allocatePage() call on the same Pager (that call
// may evict the page). Callers copy what they need before the next call.
class Pager {
public:
    explicit Pager(std::string path, size_t cacheCapacity = 1024);
    ~Pager();
    Pager(const Pager&) = delete;
    Pager& operator=(const Pager&) = delete;

    const char* read(PageId id);
    char* write(PageId id);  // same as read() but marks the page dirty
    PageId allocatePage();   // appends a zero-filled page
    PageId pageCount() const { return pageCount_; }
    void flush();

    const PagerStats& stats() const { return stats_; }
    void resetStats() { stats_ = PagerStats{}; }
    const std::string& path() const { return path_; }

private:
    struct Frame {
        PageId id;
        bool dirty;
        std::unique_ptr<char[]> data;
    };

    Frame& fetch(PageId id);
    void evictIfFull();
    void writeToDisk(const Frame& frame);

    std::string path_;
    size_t capacity_;
    std::fstream file_;
    PageId pageCount_ = 0;
    std::list<Frame> lru_;  // front = most recently used
    std::unordered_map<PageId, std::list<Frame>::iterator> frames_;
    PagerStats stats_;
};

}  // namespace minidb
