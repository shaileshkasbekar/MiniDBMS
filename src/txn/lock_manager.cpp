#include "txn/lock_manager.h"

#include <algorithm>
#include <functional>

namespace minidb {

const char* lockModeName(LockMode m) { return m == LockMode::Shared ? "S" : "X"; }

namespace {

bool compatible(LockMode a, LockMode b) { return a == LockMode::Shared && b == LockMode::Shared; }

}  // namespace

LockManager::LockManager(std::chrono::milliseconds timeout) : timeout_(timeout) {}

void LockManager::setTimeout(std::chrono::milliseconds t) {
    std::lock_guard<std::mutex> g(mu_);
    timeout_ = t;
}

// The owners `owner` would have to wait for: conflicting granted locks, and
// conflicting requests queued earlier (FIFO fairness).
std::set<uint64_t> LockManager::blockers(const Entry& e, uint64_t owner, LockMode mode) const {
    std::set<uint64_t> out;
    for (const Request& r : e.queue) {
        if (r.owner == owner) {
            if (!r.granted) break;  // requests behind our own queued one do not block us
            continue;
        }
        if (!compatible(r.mode, mode)) out.insert(r.owner);
        else if (!r.granted && mode == LockMode::Exclusive) out.insert(r.owner);
    }
    return out;
}

bool LockManager::grantable(const Entry& e, uint64_t owner, LockMode mode) const {
    for (const Request& r : e.queue) {
        if (r.owner == owner) {
            if (!r.granted) return true;  // reached our own place in the queue
            continue;
        }
        if (r.granted) {
            if (!compatible(r.mode, mode)) return false;
        } else {
            // An earlier waiter goes first, unless both are S (they can share).
            if (!(r.mode == LockMode::Shared && mode == LockMode::Shared)) return false;
        }
    }
    return true;
}

bool LockManager::wouldDeadlock(uint64_t owner, const std::set<uint64_t>& waitFor) const {
    // Depth-first search from the owners we would wait for, following the
    // owners each of them waits for; reaching `owner` again is a cycle.
    std::set<uint64_t> seen;
    std::vector<uint64_t> stack(waitFor.begin(), waitFor.end());
    while (!stack.empty()) {
        const uint64_t t = stack.back();
        stack.pop_back();
        if (t == owner) return true;
        if (!seen.insert(t).second) continue;
        auto w = waiting_.find(t);
        if (w == waiting_.end()) continue;
        auto e = table_.find(w->second.first);
        if (e == table_.end()) continue;
        for (uint64_t next : blockers(e->second, t, w->second.second)) stack.push_back(next);
    }
    return false;
}

void LockManager::acquire(uint64_t owner, const std::string& resource, LockMode mode) {
    std::unique_lock<std::mutex> g(mu_);
    Entry& e = table_[resource];

    // Already held strongly enough?
    auto mine = std::find_if(e.queue.begin(), e.queue.end(), [&](const Request& r) { return r.owner == owner && r.granted; });
    if (mine != e.queue.end() && (mine->mode == LockMode::Exclusive || mode == LockMode::Shared)) return;
    const bool upgrade = mine != e.queue.end();

    if (upgrade) {
        // S -> X: allowed at once when we are the only holder.
        bool alone = true;
        for (const Request& r : e.queue)
            if (r.owner != owner && r.granted) alone = false;
        if (alone) {
            mine->mode = LockMode::Exclusive;
            ++stats_.granted;
            return;
        }
    } else if (grantable(e, owner, mode)) {
        // Granted requests stay in front of the waiters.
        auto pos = std::find_if(e.queue.begin(), e.queue.end(), [](const Request& r) { return !r.granted; });
        e.queue.insert(pos, Request{owner, mode, true});
        ++stats_.granted;
        return;
    }

    // Must wait. Check for a deadlock first.
    std::set<uint64_t> waitFor;
    if (upgrade) {
        for (const Request& r : e.queue)
            if (r.owner != owner && r.granted) waitFor.insert(r.owner);
    } else {
        e.queue.push_back(Request{owner, mode, false});
        waitFor = blockers(e, owner, mode);
    }
    auto removeWaiter = [&]() {
        if (!upgrade) {
            Entry& en = table_[resource];
            en.queue.erase(std::remove_if(en.queue.begin(), en.queue.end(),
                                          [&](const Request& r) { return r.owner == owner && !r.granted; }),
                           en.queue.end());
        }
        waiting_.erase(owner);
        cv_.notify_all();
    };
    waiting_[owner] = {resource, mode};
    if (wouldDeadlock(owner, waitFor)) {
        removeWaiter();
        ++stats_.deadlocks;
        throw DeadlockError("Deadlock detected: transaction " + std::to_string(owner) + " waited for " +
                            lockModeName(mode) + " lock on '" + resource +
                            "' while holding locks another waiting transaction needs; it was chosen as the victim");
    }
    ++stats_.waits;

    const auto deadline = std::chrono::steady_clock::now() + timeout_;
    bool timedOut = false;
    for (;;) {
        Entry& en = table_[resource];
        if (upgrade) {
            bool alone = true;
            for (const Request& r : en.queue)
                if (r.owner != owner && r.granted) alone = false;
            if (alone) {
                for (Request& r : en.queue)
                    if (r.owner == owner && r.granted) r.mode = LockMode::Exclusive;
                break;
            }
        } else if (grantable(en, owner, mode)) {
            for (Request& r : en.queue)
                if (r.owner == owner && !r.granted) r.granted = true;
            // Keep granted requests in front.
            std::stable_partition(en.queue.begin(), en.queue.end(), [](const Request& r) { return r.granted; });
            break;
        }
        // Someone else may have started waiting on us since: re-check.
        std::set<uint64_t> now;
        if (upgrade) {
            for (const Request& r : en.queue)
                if (r.owner != owner && r.granted) now.insert(r.owner);
        } else {
            now = blockers(en, owner, mode);
        }
        if (wouldDeadlock(owner, now)) {
            removeWaiter();
            ++stats_.deadlocks;
            throw DeadlockError("Deadlock detected: transaction " + std::to_string(owner) + " waited for " +
                                lockModeName(mode) + " lock on '" + resource + "'; it was chosen as the victim");
        }
        if (timedOut) {
            removeWaiter();
            ++stats_.timeouts;
            throw LockTimeoutError("Lock wait timeout: transaction " + std::to_string(owner) + " waited more than " +
                                   std::to_string(timeout_.count()) + " ms for a " + lockModeName(mode) +
                                   " lock on '" + resource + "'");
        }
        timedOut = cv_.wait_until(g, deadline) == std::cv_status::timeout;
    }
    waiting_.erase(owner);
    ++stats_.granted;
}

void LockManager::releaseAll(uint64_t owner) {
    std::lock_guard<std::mutex> g(mu_);
    for (auto it = table_.begin(); it != table_.end();) {
        auto& q = it->second.queue;
        q.erase(std::remove_if(q.begin(), q.end(), [&](const Request& r) { return r.owner == owner; }), q.end());
        it = q.empty() ? table_.erase(it) : std::next(it);
    }
    waiting_.erase(owner);
    cv_.notify_all();
}

bool LockManager::holds(uint64_t owner, const std::string& resource, LockMode atLeast) const {
    std::lock_guard<std::mutex> g(mu_);
    auto it = table_.find(resource);
    if (it == table_.end()) return false;
    for (const Request& r : it->second.queue)
        if (r.owner == owner && r.granted && (atLeast == LockMode::Shared || r.mode == LockMode::Exclusive)) return true;
    return false;
}

std::vector<LockInfo> LockManager::snapshot() const {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<LockInfo> out;
    for (const auto& [res, e] : table_)
        for (const Request& r : e.queue) out.push_back({res, r.owner, r.mode, r.granted});
    return out;
}

LockStats LockManager::stats() const {
    std::lock_guard<std::mutex> g(mu_);
    return stats_;
}

}  // namespace minidb
