#include "txn/transaction.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>

#include "common/value.h"

namespace fs = std::filesystem;

namespace minidb {

std::string RecoveryReport::summary() const {
    if (!ran) return "clean start (no recovery needed)";
    return "recovered: " + std::to_string(committed) + " committed transaction(s) redone, " +
           std::to_string(rolledBack) + " unfinished transaction(s) rolled back, " + std::to_string(pagesRedone) +
           " page(s) redone, " + std::to_string(pagesUndone) + " page(s) undone";
}

TransactionManager::TransactionManager(const std::string& dir, bool syncOnCommit)
    : dir_(dir), log_((fs::path(dir) / kLogFile).string(), syncOnCommit) {}

// ------------------------------------------------------------- recovery

RecoveryReport TransactionManager::recover(const std::string& dir) {
    RecoveryReport rep;
    const std::string logPath = (fs::path(dir) / kLogFile).string();
    const std::vector<LogRecord> recs = WriteAheadLog::readAll(logPath);
    std::set<uint64_t> committed, seen;
    for (const LogRecord& r : recs) {
        if (r.txn) seen.insert(r.txn);
        if (r.type == LogType::Commit) committed.insert(r.txn);
    }
    rep.records = recs.size();
    rep.ran = !seen.empty();
    if (!rep.ran) return rep;
    rep.committed = committed.size();
    rep.rolledBack = seen.size() - committed.size();

    // Repeat history in log order and compute the final image of every page:
    // the last committed after-image, or the before-image of a transaction
    // that did not commit (which is the committed state before it).
    struct FileTarget {
        std::map<uint32_t, const std::string*> pages;
        std::map<uint32_t, bool> isRedo;
        std::optional<uint32_t> size;  // truncate to this many pages first
    };
    std::map<std::string, FileTarget> targets;
    for (const LogRecord& r : recs) {
        const bool isCommitted = committed.count(r.txn) != 0;
        if (r.type == LogType::PageAfter && isCommitted) {
            targets[r.file].pages[r.page] = &r.image;
            targets[r.file].isRedo[r.page] = true;
        } else if (r.type == LogType::PageBefore && !isCommitted) {
            targets[r.file].pages[r.page] = &r.image;
            targets[r.file].isRedo[r.page] = false;
        } else if (r.type == LogType::FileSize && !isCommitted) {
            FileTarget& t = targets[r.file];
            t.size = t.size ? std::min(*t.size, r.pageCount) : r.pageCount;
            for (auto it = t.pages.lower_bound(r.pageCount); it != t.pages.end();) {
                t.isRedo.erase(it->first);
                it = t.pages.erase(it);
            }
        }
    }

    for (auto& [name, t] : targets) {
        const fs::path path = fs::path(dir) / name;
        std::error_code ec;
        if (!fs::exists(path, ec)) continue;  // the file was dropped later
        if (t.size && fs::file_size(path, ec) > uint64_t(*t.size) * PAGE_SIZE) {
            fs::resize_file(path, uint64_t(*t.size) * PAGE_SIZE, ec);
            ++rep.filesTruncated;
        }
        {
            std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
            if (!f) throw DbError("recovery: cannot open '" + path.string() + "'");
            for (const auto& [page, image] : t.pages) {
                f.seekp(static_cast<std::streamoff>(page) * PAGE_SIZE);
                f.write(image->data(), PAGE_SIZE);
                (t.isRedo[page] ? rep.pagesRedone : rep.pagesUndone)++;
            }
            f.flush();
            if (!f) throw DbError("recovery: cannot write '" + path.string() + "'");
        }
        syncFileToDisk(path.string());
    }
    // Everything is in the data files now; start with an empty log.
    std::error_code ec;
    fs::remove(logPath, ec);
    return rep;
}

// ------------------------------------------------------------ lifecycle

void TransactionManager::attach(Pager& pager, const std::string& fileName) {
    names_[&pager] = fileName;
    pager.setObserver(this);
}

void TransactionManager::detach(Pager& pager) {
    pager.setObserver(nullptr);
    names_.erase(&pager);
    files_.erase(&pager);
}

void TransactionManager::begin(bool explicitTxn) {
    if (active_) {
        if (explicit_ && explicitTxn) throw DbError("A transaction is already active; COMMIT or ROLLBACK it first");
        return;
    }
    active_ = true;
    explicit_ = explicitTxn;
    beganLogged_ = false;
    txnId_ = nextTxnId_++;
    touchedCount_ = 0;
}

void TransactionManager::logBeginIfNeeded() {
    if (beganLogged_) return;
    LogRecord r;
    r.type = LogType::Begin;
    r.txn = txnId_;
    log_.append(r);
    beganLogged_ = true;
}

TransactionManager::FileState& TransactionManager::fileState(Pager& pager, PageId originalCount) {
    auto it = files_.find(&pager);
    if (it != files_.end()) return it->second;
    logBeginIfNeeded();
    FileState& st = files_[&pager];
    st.originalCount = originalCount;
    LogRecord r;
    r.type = LogType::FileSize;
    r.txn = txnId_;
    r.file = names_[&pager];
    r.pageCount = originalCount;
    log_.append(r);
    return st;
}

void TransactionManager::beforeModify(Pager& pager, PageId id, const char* current) {
    if (!active_) return;  // DDL runs outside transactions
    FileState& st = fileState(pager, pager.pageCount());
    if (!st.touched.insert(id).second) return;  // already logged in this transaction
    ++touchedCount_;
    if (id >= st.originalCount) return;  // a new page: undone by truncation
    LogRecord r;
    r.type = LogType::PageBefore;
    r.txn = txnId_;
    r.file = names_[&pager];
    r.page = id;
    r.image.assign(current, PAGE_SIZE);
    st.before.emplace_back(id, r.image);
    log_.append(std::move(r));
    ++stats_.pagesLogged;
}

void TransactionManager::beforeAllocate(Pager& pager, PageId oldPageCount) {
    if (!active_) return;
    FileState& st = fileState(pager, oldPageCount);
    if (st.touched.insert(oldPageCount).second) ++touchedCount_;
}

void TransactionManager::beforeDiskWrite(Pager&) {
    // WAL rule: the log records describing a page must be on disk before
    // the page itself.
    log_.flush(log_.syncOnCommit());
}

void TransactionManager::commit() {
    if (!active_) return;
    if (beganLogged_) {
        for (auto& [pager, st] : files_) {
            std::vector<PageId> pages(st.touched.begin(), st.touched.end());
            std::sort(pages.begin(), pages.end());
            for (PageId id : pages) {
                if (id >= pager->pageCount()) continue;
                LogRecord r;
                r.type = LogType::PageAfter;
                r.txn = txnId_;
                r.file = names_[pager];
                r.page = id;
                r.image.assign(pager->read(id), PAGE_SIZE);
                log_.append(std::move(r));
                ++stats_.pagesLogged;
            }
        }
        LogRecord c;
        c.type = LogType::Commit;
        c.txn = txnId_;
        log_.append(c);
        log_.flush(log_.syncOnCommit());  // the commit point
        for (auto& [pager, st] : files_) pager->flush();
        ++stats_.commits;
    }
    clear();
}

void TransactionManager::rollback() {
    if (!active_) return;
    if (beganLogged_) {
        for (auto& [pager, st] : files_) {
            pager->discardCache();
            for (const auto& [id, image] : st.before) pager->restorePage(id, image.data());
            pager->truncate(st.originalCount);
            pager->flush();
        }
        LogRecord a;
        a.type = LogType::Abort;
        a.txn = txnId_;
        log_.append(a);
        log_.flush(log_.syncOnCommit());
        ++stats_.rollbacks;
    }
    clear();
}

void TransactionManager::checkpoint() {
    if (active_) throw DbError("CHECKPOINT is not allowed inside a transaction");
    for (auto& [pager, name] : names_) {
        pager->flush();
        if (log_.syncOnCommit()) syncFileToDisk(pager->path());
    }
    log_.reset();
}

void TransactionManager::simulateCrash() {
    log_.discardBuffer();
    for (auto& [pager, name] : names_) pager->discardCache();
    clear();
}

void TransactionManager::clear() {
    active_ = false;
    explicit_ = false;
    beganLogged_ = false;
    files_.clear();
    touchedCount_ = 0;
}

}  // namespace minidb
