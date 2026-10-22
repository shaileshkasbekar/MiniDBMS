#include "storage/heap_file.h"

#include <cstring>
#include <vector>

#include "common/value.h"

namespace minidb {

namespace {

constexpr char HEAP_MAGIC[8] = {'M', 'D', 'B', 'H', 'E', 'A', 'P', '1'};
constexpr size_t PAGE_HDR = 4;
constexpr size_t SLOT_SIZE = 4;

uint16_t rd16(const char* p, size_t off) {
    uint16_t v;
    std::memcpy(&v, p + off, 2);
    return v;
}
void wr16(char* p, size_t off, size_t v) {
    uint16_t x = static_cast<uint16_t>(v);
    std::memcpy(p + off, &x, 2);
}

uint16_t slotCount(const char* p) { return rd16(p, 0); }
// A freshly allocated (all-zero) page has dataStart 0, meaning "end of page".
size_t dataStart(const char* p) {
    uint16_t v = rd16(p, 2);
    return v == 0 ? PAGE_SIZE : v;
}
size_t slotPos(size_t i) { return PAGE_HDR + i * SLOT_SIZE; }
uint16_t slotOffset(const char* p, size_t i) { return rd16(p, slotPos(i)); }
uint16_t slotLength(const char* p, size_t i) { return rd16(p, slotPos(i) + 2); }
void setSlot(char* p, size_t i, size_t off, size_t len) {
    wr16(p, slotPos(i), off);
    wr16(p, slotPos(i) + 2, len);
}

size_t liveBytes(const char* p) {
    size_t total = 0;
    for (size_t i = 0, n = slotCount(p); i < n; ++i) total += slotLength(p, i);
    return total;
}

// Moves all live records to the end of the page, removing holes left by
// deletes and shrinking updates. Slot numbers do not change.
void compactPage(char* p) {
    std::vector<char> copy(p, p + PAGE_SIZE);
    size_t end = PAGE_SIZE;
    for (size_t i = 0, n = slotCount(p); i < n; ++i) {
        uint16_t len = slotLength(copy.data(), i);
        if (len == 0) continue;
        end -= len;
        std::memcpy(p + end, copy.data() + slotOffset(copy.data(), i), len);
        setSlot(p, i, end, len);
    }
    wr16(p, 2, end);
}

}  // namespace

HeapFile::HeapFile(const std::string& path, size_t cachePages) : pager_(path, cachePages) {
    if (pager_.pageCount() == 0) {
        pager_.allocatePage();
        writeHeader();
        pager_.flush();
        return;
    }
    const char* h = pager_.read(0);
    if (std::memcmp(h, HEAP_MAGIC, 8) != 0) throw DbError("'" + path + "' is not a MiniDB table file");
    std::memcpy(&rowCount_, h + 8, 8);
    std::memcpy(&lastPage_, h + 16, 4);
}

void HeapFile::writeHeader() {
    char* h = pager_.write(0);
    std::memcpy(h, HEAP_MAGIC, 8);
    std::memcpy(h + 8, &rowCount_, 8);
    std::memcpy(h + 16, &lastPage_, 4);
}

bool HeapFile::isValid(RowId rid) {
    if (rid.page == 0 || rid.page >= pager_.pageCount()) return false;
    const char* p = pager_.read(rid.page);
    return rid.slot < slotCount(p) && slotLength(p, rid.slot) != 0;
}

bool HeapFile::tryInsert(PageId pid, const std::string& record, uint16_t& slotOut) {
    const char* p = pager_.read(pid);
    const uint16_t n = slotCount(p);

    int freeSlot = -1;
    for (uint16_t i = 0; i < n; ++i) {
        if (slotLength(p, i) == 0) {
            freeSlot = i;
            break;
        }
    }
    if (freeSlot < 0 && n == 0xFFFF) return false;

    const size_t dirEnd = PAGE_HDR + n * SLOT_SIZE;
    const size_t need = record.size() + (freeSlot < 0 ? SLOT_SIZE : 0);
    bool mustCompact = false;
    if (need > dataStart(p) - dirEnd) {
        if (need > PAGE_SIZE - dirEnd - liveBytes(p)) return false;
        mustCompact = true;
    }

    char* w = pager_.write(pid);
    if (mustCompact) compactPage(w);
    const size_t start = dataStart(w) - record.size();
    std::memcpy(w + start, record.data(), record.size());
    const uint16_t slot = freeSlot < 0 ? n : static_cast<uint16_t>(freeSlot);
    if (freeSlot < 0) wr16(w, 0, n + 1u);
    setSlot(w, slot, start, record.size());
    wr16(w, 2, start);
    slotOut = slot;
    return true;
}

RowId HeapFile::insert(const std::string& record) {
    if (record.empty() || record.size() > MAX_RECORD_SIZE)
        throw DbError("row too large (" + std::to_string(record.size()) + " bytes, max " +
                      std::to_string(MAX_RECORD_SIZE) + ")");
    uint16_t slot = 0;
    if (lastPage_ == INVALID_PAGE || !tryInsert(lastPage_, record, slot)) {
        lastPage_ = pager_.allocatePage();
        if (!tryInsert(lastPage_, record, slot)) throw DbError("internal error: record does not fit in empty page");
    }
    ++rowCount_;
    writeHeader();
    return RowId{lastPage_, slot};
}

bool HeapFile::get(RowId rid, std::string& out) {
    if (!isValid(rid)) return false;
    const char* p = pager_.read(rid.page);
    out.assign(p + slotOffset(p, rid.slot), slotLength(p, rid.slot));
    return true;
}

bool HeapFile::erase(RowId rid) {
    if (!isValid(rid)) return false;
    char* w = pager_.write(rid.page);
    setSlot(w, rid.slot, 0, 0);
    --rowCount_;
    writeHeader();
    return true;
}

RowId HeapFile::update(RowId rid, const std::string& record) {
    if (record.empty() || record.size() > MAX_RECORD_SIZE)
        throw DbError("row too large (" + std::to_string(record.size()) + " bytes, max " +
                      std::to_string(MAX_RECORD_SIZE) + ")");
    if (!isValid(rid)) throw DbError("update of a row that does not exist");

    const char* p = pager_.read(rid.page);
    const uint16_t oldLen = slotLength(p, rid.slot);
    const uint16_t oldOff = slotOffset(p, rid.slot);

    // Case 1: new version is not larger -> overwrite in place.
    if (record.size() <= oldLen) {
        char* w = pager_.write(rid.page);
        std::memcpy(w + oldOff, record.data(), record.size());
        setSlot(w, rid.slot, oldOff, record.size());
        return rid;
    }

    // Case 2: it fits in the same page once the page is compacted.
    const size_t dirEnd = PAGE_HDR + slotCount(p) * SLOT_SIZE;
    const size_t freeWithoutOld = PAGE_SIZE - dirEnd - (liveBytes(p) - oldLen);
    if (record.size() <= freeWithoutOld) {
        char* w = pager_.write(rid.page);
        setSlot(w, rid.slot, 0, 0);
        compactPage(w);
        const size_t start = dataStart(w) - record.size();
        std::memcpy(w + start, record.data(), record.size());
        setSlot(w, rid.slot, start, record.size());
        wr16(w, 2, start);
        return rid;
    }

    // Case 3: move the row to another page.
    erase(rid);
    return insert(record);
}

void HeapFile::scan(const std::function<bool(RowId, const char*, size_t)>& fn) {
    for (PageId pid = 1; pid < pager_.pageCount(); ++pid) {
        const char* p = pager_.read(pid);
        for (uint16_t i = 0, n = slotCount(p); i < n; ++i) {
            uint16_t len = slotLength(p, i);
            if (len == 0) continue;
            if (!fn(RowId{pid, i}, p + slotOffset(p, i), len)) return;
        }
    }
}

}  // namespace minidb
