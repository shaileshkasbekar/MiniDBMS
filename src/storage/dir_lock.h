#pragma once

#include <cstdint>
#include <string>

namespace minidb {

// Exclusive lock on a data directory (file "<dir>/.lock"), so that two MiniDB
// programs (e.g. the CLI shell and the web server) never open the same
// database at the same time. Their page caches are independent and would
// overwrite each other's changes. The OS releases the lock automatically when
// the process exits, even after a crash.
class DirectoryLock {
public:
    explicit DirectoryLock(const std::string& dir);  // throws DbError if already locked
    ~DirectoryLock();
    DirectoryLock(const DirectoryLock&) = delete;
    DirectoryLock& operator=(const DirectoryLock&) = delete;

private:
    intptr_t handle_;
};

}  // namespace minidb
