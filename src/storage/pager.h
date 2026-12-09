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

class Pager;

// Receives notifications from a Pager so that a transaction manager can log
// changes (write-ahead logging) without the storage code knowing about it.
class PageObserver {
public:
    virtual ~PageObserver() = default;
    // Called by write() before the caller changes the page; `current` is the
    // page content before the change (its before-image).
    virtual void beforeModify(Pager& pager, PageId id, const char* current) = 0;
    // Called by allocatePage() before the file grows from oldPageCount pages.
    virtual void beforeAllocate(Pager& pager, PageId oldPageCount) = 0;
    // Called before any dirty page is written to the data file. The WAL rule:
    // the log describing the change must reach the disk first.
    virtual void beforeDiskWrite(Pager& pager) = 0;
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

    // --- used by the transaction manager (not by the access methods) ---
    void setObserver(PageObserver* observer) { observer_ = observer; }
    // Drops every cached page without writing it back (crash / rollback).
    void discardCache();
    // Replaces a page's content without notifying the observer (undo).
    void restorePage(PageId id, const char* data);
    // Shrinks the file to `pages` pages (undo of allocations).
    void truncate(PageId pages);
    size_t cachedPages() const { return lru_.size(); }
    size_t capacity() const { return capacity_; }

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
    PageObserver* observer_ = nullptr;
};

}  // namespace minidb
