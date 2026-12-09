#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "storage/pager.h"
#include "txn/wal.h"

namespace minidb {

struct RecoveryReport {
    bool ran = false;            // a non-empty log was found
    uint64_t records = 0;        // valid records read
    uint64_t committed = 0;      // transactions redone
    uint64_t rolledBack = 0;     // transactions undone (unfinished or aborted)
    uint64_t pagesRedone = 0;    // committed page images written
    uint64_t pagesUndone = 0;    // before-images written
    uint64_t filesTruncated = 0; // allocations of unfinished transactions removed
    std::string summary() const;
};

struct TxnStats {
    uint64_t commits = 0;
    uint64_t rollbacks = 0;
    uint64_t pagesLogged = 0;  // before + after images
};

// Transactions and crash recovery for one database folder.
//
// Policy: physical page logging with STEAL / NO-FORCE semantics.
//  * The first time a transaction changes a page, its before-image is logged
//    (and kept in memory for a fast ROLLBACK).
//  * A dirty page may be written to its data file at any time (cache
//    eviction), but only after the log has been flushed (the WAL rule), so
//    every change on disk can be undone.
//  * COMMIT logs the after-image of every changed page plus a COMMIT record
//    and forces the log to disk. Only then are the data pages written.
//  * Recovery repeats history: committed after-images are redone, the
//    before-images of transactions that did not commit are undone.
//  * A checkpoint (no transaction active) forces the data files to disk and
//    empties the log.
class TransactionManager : public PageObserver {
public:
    static constexpr const char* kLogFile = "wal.log";
    static constexpr uint64_t kCheckpointBytes = 8u << 20;  // automatic checkpoint above 8 MB

    TransactionManager(const std::string& dir, bool syncOnCommit);

    // Brings the data files of `dir` to a consistent state using its log.
    // Must run before any data file is opened.
    static RecoveryReport recover(const std::string& dir);

    void attach(Pager& pager, const std::string& fileName);
    void detach(Pager& pager);

    void begin(bool explicitTxn);
    bool active() const { return active_; }
    bool isExplicit() const { return active_ && explicit_; }
    uint64_t currentId() const { return active_ ? txnId_ : 0; }
    uint64_t pagesTouched() const { return touchedCount_; }

    void commit();    // the transaction is durable when this returns
    void rollback();  // restores the before-images; callers reload cached metadata
    void checkpoint();
    bool wantsCheckpoint() const { return log_.sizeBytes() > kCheckpointBytes; }
    // Forgets everything that is not on disk yet (tests: simulated crash).
    void simulateCrash();

    const WriteAheadLog& log() const { return log_; }
    const TxnStats& stats() const { return stats_; }

    // PageObserver
    void beforeModify(Pager& pager, PageId id, const char* current) override;
    void beforeAllocate(Pager& pager, PageId oldPageCount) override;
    void beforeDiskWrite(Pager& pager) override;

private:
    struct FileState {
        PageId originalCount = 0;
        std::unordered_set<PageId> touched;
        std::vector<std::pair<PageId, std::string>> before;
    };
    FileState& fileState(Pager& pager, PageId originalCount);
    void logBeginIfNeeded();
    void clear();

    std::string dir_;
    WriteAheadLog log_;
    std::unordered_map<Pager*, std::string> names_;
    bool active_ = false;
    bool explicit_ = false;
    bool beganLogged_ = false;
    uint64_t txnId_ = 0;
    uint64_t nextTxnId_ = 1;
    uint64_t touchedCount_ = 0;
    std::map<Pager*, FileState> files_;
    TxnStats stats_;
};

}  // namespace minidb
