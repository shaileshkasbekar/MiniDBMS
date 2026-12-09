#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "common/value.h"

namespace minidb {

enum class LockMode { Shared, Exclusive };
const char* lockModeName(LockMode m);  // "S" / "X"

// Thrown to the transaction chosen as the deadlock victim.
class DeadlockError : public DbError {
public:
    using DbError::DbError;
};
class LockTimeoutError : public DbError {
public:
    using DbError::DbError;
};

struct LockStats {
    uint64_t granted = 0;
    uint64_t waits = 0;      // requests that had to wait
    uint64_t deadlocks = 0;  // victims chosen
    uint64_t timeouts = 0;
};

struct LockInfo {
    std::string resource;
    uint64_t owner = 0;
    LockMode mode = LockMode::Shared;
    bool granted = false;  // false = waiting
};

// Strict two-phase locking on named resources (tables).
//
// Shared (S) locks are compatible with each other; an exclusive (X) lock is
// compatible with nothing. A session keeps its locks until releaseAll()
// (COMMIT / ROLLBACK). Requests queue in FIFO order, so a waiting X lock is
// not starved by a stream of new S locks. An S holder may upgrade to X.
//
// Deadlocks: before a request waits, the wait-for graph (waiter -> owners it
// waits for) is searched for a cycle through the requester. If there is one,
// the requester is the victim and gets DeadlockError; its caller must roll the
// transaction back, which releases its locks and lets the others continue.
// Waits longer than the timeout end with LockTimeoutError.
class LockManager {
public:
    explicit LockManager(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

    void acquire(uint64_t owner, const std::string& resource, LockMode mode);
    void releaseAll(uint64_t owner);
    bool holds(uint64_t owner, const std::string& resource, LockMode atLeast) const;

    std::vector<LockInfo> snapshot() const;
    LockStats stats() const;
    void setTimeout(std::chrono::milliseconds t);

private:
    struct Request {
        uint64_t owner;
        LockMode mode;
        bool granted;
    };
    struct Entry {
        std::vector<Request> queue;  // granted requests first, then waiters in arrival order
    };

    bool grantable(const Entry& e, uint64_t owner, LockMode mode) const;
    std::set<uint64_t> blockers(const Entry& e, uint64_t owner, LockMode mode) const;
    bool wouldDeadlock(uint64_t owner, const std::set<uint64_t>& waitFor) const;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::map<std::string, Entry> table_;
    std::map<uint64_t, std::pair<std::string, LockMode>> waiting_;  // owner -> what it waits for
    std::chrono::milliseconds timeout_;
    LockStats stats_;
};

}  // namespace minidb
