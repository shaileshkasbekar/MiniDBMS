#include "storage/pager.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <vector>

#include "common/value.h"

namespace minidb {

Pager::Pager(std::string path, size_t cacheCapacity)
    : path_(std::move(path)), capacity_(std::max<size_t>(cacheCapacity, 8)) {
    if (!std::filesystem::exists(path_)) {
        std::ofstream create(path_, std::ios::binary);
        if (!create) throw DbError("cannot create file '" + path_ + "'");
    }
    file_.open(path_, std::ios::in | std::ios::out | std::ios::binary);
    if (!file_) throw DbError("cannot open file '" + path_ + "'");
    auto size = std::filesystem::file_size(path_);
    pageCount_ = static_cast<PageId>(size / PAGE_SIZE);
}

Pager::~Pager() {
    try {
        flush();
    } catch (...) {
        // Destructors must not throw; data written so far stays on disk.
    }
}

Pager::Frame& Pager::fetch(PageId id) {
    if (id >= pageCount_)
        throw DbError("page " + std::to_string(id) + " out of range in '" + path_ + "'");

    auto it = frames_.find(id);
    if (it != frames_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        ++stats_.cacheHits;
        return lru_.front();
    }

    evictIfFull();
    Frame frame{id, false, std::make_unique<char[]>(PAGE_SIZE)};
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(id) * PAGE_SIZE);
    file_.read(frame.data.get(), PAGE_SIZE);
    std::streamsize got = file_.gcount();
    if (got < static_cast<std::streamsize>(PAGE_SIZE))
        std::memset(frame.data.get() + got, 0, PAGE_SIZE - static_cast<size_t>(got));
    file_.clear();
    ++stats_.diskReads;

    lru_.push_front(std::move(frame));
    frames_[id] = lru_.begin();
    return lru_.front();
}

const char* Pager::read(PageId id) { return fetch(id).data.get(); }

char* Pager::write(PageId id) {
    Frame& f = fetch(id);
    f.dirty = true;
    return f.data.get();
}

PageId Pager::allocatePage() {
    evictIfFull();
    PageId id = pageCount_++;
    lru_.push_front(Frame{id, true, std::make_unique<char[]>(PAGE_SIZE)});  // zero-filled
    frames_[id] = lru_.begin();
    return id;
}

void Pager::evictIfFull() {
    while (lru_.size() >= capacity_) {
        Frame& victim = lru_.back();
        if (victim.dirty) writeToDisk(victim);
        frames_.erase(victim.id);
        lru_.pop_back();
    }
}

void Pager::writeToDisk(const Frame& frame) {
    file_.clear();
    file_.seekp(static_cast<std::streamoff>(frame.id) * PAGE_SIZE);
    file_.write(frame.data.get(), PAGE_SIZE);
    if (!file_) throw DbError("write failed on '" + path_ + "'");
    ++stats_.diskWrites;
}

void Pager::flush() {
    std::vector<Frame*> dirty;
    for (Frame& f : lru_)
        if (f.dirty) dirty.push_back(&f);
    std::sort(dirty.begin(), dirty.end(), [](const Frame* a, const Frame* b) { return a->id < b->id; });
    for (Frame* f : dirty) {
        writeToDisk(*f);
        f->dirty = false;
    }
    file_.flush();
    if (!file_) throw DbError("flush failed on '" + path_ + "'");
}

}  // namespace minidb
