#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace minidb {

// Kinds of log records.
//   BEGIN       a transaction made its first change
//   FILE_SIZE   page count of a file before the transaction grew it (undo)
//   PAGE_BEFORE image of a page before the transaction changed it (undo)
//   PAGE_AFTER  image of a page at commit (redo)
//   COMMIT      the transaction is durable once this record is on disk
//   ABORT       the transaction was rolled back and its undo is on disk
//   CHECKPOINT  first record of a fresh log after a checkpoint
enum class LogType : uint8_t { Begin = 1, FileSize = 2, PageBefore = 3, PageAfter = 4, Commit = 5, Abort = 6, Checkpoint = 7 };

const char* logTypeName(LogType t);

struct LogRecord {
    uint64_t lsn = 0;  // log sequence number, increasing by one per record
    uint64_t txn = 0;  // transaction id (0 for CHECKPOINT)
    LogType type = LogType::Begin;
    std::string file;       // data file name inside the database folder
    uint32_t page = 0;      // PAGE_BEFORE / PAGE_AFTER
    uint32_t pageCount = 0; // FILE_SIZE
    std::string image;      // PAGE_BEFORE / PAGE_AFTER: PAGE_SIZE bytes
};

struct WalStats {
    uint64_t recordsWritten = 0;
    uint64_t bytesWritten = 0;
    uint64_t flushes = 0;  // buffer written to the OS
    uint64_t syncs = 0;    // forced to stable storage (fsync)
    uint64_t checkpoints = 0;
};

// Append-only log file "wal.log". Records are buffered in memory and written
// by flush(); flush(true) also forces them to stable storage.
//
// On-disk record: [u32 length][u32 crc32][body], where body is
//   u64 lsn, u64 txn, u8 type, u16 file length, file, u32 page,
//   u32 pageCount, u32 image length, image.
// Reading stops at the first incomplete or corrupt record (a torn write at
// the moment of a crash), so a damaged tail is ignored, never misapplied.
class WriteAheadLog {
public:
    WriteAheadLog(const std::string& path, bool syncOnCommit);
    ~WriteAheadLog();
    WriteAheadLog(const WriteAheadLog&) = delete;
    WriteAheadLog& operator=(const WriteAheadLog&) = delete;

    uint64_t append(LogRecord rec);  // assigns and returns the LSN
    void flush(bool sync);
    // Empties the log (all changes are already in the data files) and starts
    // it again with a CHECKPOINT record.
    void reset();
    // Drops buffered records without writing them (simulated crash).
    void discardBuffer() { buffer_.clear(); }

    uint64_t nextLsn() const { return nextLsn_; }
    uint64_t flushedLsn() const { return flushedLsn_; }
    uint64_t sizeBytes() const { return fileBytes_ + buffer_.size(); }
    bool syncOnCommit() const { return syncOnCommit_; }
    const WalStats& stats() const { return stats_; }
    const std::string& path() const { return path_; }

    // Reads every valid record of a log file (empty if the file is missing).
    static std::vector<LogRecord> readAll(const std::string& path);

private:
    void open(const char* mode);

    std::string path_;
    bool syncOnCommit_;
    std::FILE* file_ = nullptr;
    std::string buffer_;
    uint64_t nextLsn_ = 1;
    uint64_t flushedLsn_ = 0;
    uint64_t fileBytes_ = 0;
    WalStats stats_;
};

uint32_t crc32(const char* data, size_t len);
// Forces a file's contents to stable storage (fsync / _commit).
void syncFileToDisk(const std::string& path);

}  // namespace minidb
