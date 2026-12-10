#pragma once

#include <mutex>
#include <shared_mutex>

namespace lbug {
namespace common {

template<typename Mutex>
struct BasicUniqLock {
    BasicUniqLock() {}
    explicit BasicUniqLock(Mutex& mtx) : lck{mtx} {}

    BasicUniqLock(const BasicUniqLock&) = delete;
    BasicUniqLock& operator=(const BasicUniqLock&) = delete;

    BasicUniqLock(BasicUniqLock&& other) noexcept { std::swap(lck, other.lck); }
    BasicUniqLock& operator=(BasicUniqLock&& other) noexcept {
        std::swap(lck, other.lck);
        return *this;
    }
    bool isLocked() const { return lck.owns_lock(); }

private:
    std::unique_lock<Mutex> lck;
};

using UniqLock = BasicUniqLock<std::mutex>;
using SharedMutexUniqLock = BasicUniqLock<std::shared_mutex>;

struct SharedLock {
    SharedLock() {}
    explicit SharedLock(std::shared_mutex& mtx) : lck{mtx} {}

    SharedLock(const SharedLock&) = delete;
    SharedLock& operator=(const SharedLock&) = delete;

    SharedLock(SharedLock&& other) noexcept { std::swap(lck, other.lck); }
    SharedLock& operator=(SharedLock&& other) noexcept {
        std::swap(lck, other.lck);
        return *this;
    }
    bool isLocked() const { return lck.owns_lock(); }

private:
    std::shared_lock<std::shared_mutex> lck;
};

} // namespace common
} // namespace lbug
