#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "storage/pager.h"

namespace minidb {

// Physical address of a row: page number + slot number inside the page.
struct RowId {
    PageId page = INVALID_PAGE;
    uint16_t slot = 0;

    uint64_t pack() const { return (static_cast<uint64_t>(page) << 16) | slot; }
    static RowId unpack(uint64_t v) { return RowId{static_cast<PageId>(v >> 16), static_cast<uint16_t>(v & 0xFFFF)}; }
    bool operator==(const RowId& o) const { return page == o.page && slot == o.slot; }
    bool operator!=(const RowId& o) const { return !(*this == o); }
};

// A heap file stores the rows of one table in slotted pages.
//
// Page 0 is a header (magic, row count, insert hint). Every other page is:
//   [u16 slotCount][u16 dataStart][slot 0][slot 1]...   free   ...[records]
// Each slot is (u16 offset, u16 length); length 0 marks a deleted slot.
// Records grow from the end of the page towards the slot directory.
class HeapFile {
public:
    static constexpr size_t MAX_RECORD_SIZE = PAGE_SIZE - 8;

    explicit HeapFile(const std::string& path, size_t cachePages = 1024);

    RowId insert(const std::string& record);
    bool get(RowId rid, std::string& out);
    bool erase(RowId rid);
    // Replaces a row. Returns its (possibly new) RowId: the row keeps its id
    // if it still fits in its page, otherwise it is moved.
    RowId update(RowId rid, const std::string& record);

    // Visits every live row. The callback returns false to stop early.
    // The callback must not modify this heap file.
    void scan(const std::function<bool(RowId, const char*, size_t)>& fn);

    uint64_t rowCount() const { return rowCount_; }
    void flush() { pager_.flush(); }
    Pager& pager() { return pager_; }

private:
    bool tryInsert(PageId pid, const std::string& record, uint16_t& slotOut);
    bool isValid(RowId rid);
    void writeHeader();

    Pager pager_;
    uint64_t rowCount_ = 0;
    PageId lastPage_ = INVALID_PAGE;
};

}  // namespace minidb
