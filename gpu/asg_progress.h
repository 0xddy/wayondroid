#pragma once

#include <cerrno>
#include <cstdint>
#include <linux/futex.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// One producer and one consumer per ASG ring. Use the first padding word
// beside each cursor for the peer waiting on that cursor. The mmap layout,
// payloads and cursor arithmetic stay unchanged. Never use FUTEX_PRIVATE:
// the two mappings live in different processes.
namespace asg_progress {
constexpr uint32_t ready = 0x41534710;
constexpr uint32_t armed = ready + 1;

inline void enable(uint32_t& word) {
    __atomic_store_n(&word, ready, __ATOMIC_SEQ_CST);
}

inline bool supported(uint32_t& word) {
    return (__atomic_load_n(&word, __ATOMIC_ACQUIRE) & ~1u) == ready;
}

// Cursor publication in both ASG implementations is seq_cst. An unarmed
// peer costs one load, with no syscall or write to the peer's cache line.
inline bool signal(uint32_t& word) {
    const auto value = __atomic_load_n(&word, __ATOMIC_SEQ_CST);
    if (value != armed) return value == ready;
    if (__atomic_exchange_n(&word, ready, __ATOMIC_SEQ_CST) == armed) {
        return syscall(SYS_futex, &word, FUTEX_WAKE, 1, nullptr, nullptr, 0) >= 0;
    }
    return true;
}

inline int64_t nowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// A spin miss by itself cannot distinguish a long stall from a reply
// arriving just after we parked. Use the actual time until rescheduling.
// A short park can double a few windows. Only consecutive long parks
// decrease the budget, and a hit immediately restores the normal budget.
class SpinHistory {
public:
    constexpr int64_t budget(int64_t base) const {
        return boosted_ ? base * 2 : base >> shift_;
    }

    void hit() {
        shift_ = 0;
        longPark_ = false;
        if (boosted_) --boosted_;
    }

    void parked(int64_t elapsedNs) {
        if (elapsedNs < 500000) {
            shift_ = 0;
            longPark_ = false;
            boosted_ = 8;
        } else {
            boosted_ = 0;
            if (longPark_ && shift_ < 4) ++shift_;
            longPark_ = !longPark_;
        }
    }

private:
    uint8_t shift_ = 0;
    uint8_t boosted_ = 0;
    bool longPark_ = false;
};

inline bool park(uint32_t& word, const timespec* timeout, SpinHistory& history) {
    const auto start = nowNs();
    const auto result = syscall(SYS_futex, &word, FUTEX_WAIT, armed, timeout, nullptr, 0);
    if (result < 0) {
        if (errno == EINTR) return true;
        if (errno != EAGAIN && errno != ETIMEDOUT) return false;
    }
    history.parked(nowNs() - start);
    return true;
}

// The idle spin and the unavailable-read callback run on the same render
// thread. Share only their input history, never a transfer's history.
inline SpinHistory& inputHistory() {
    static thread_local SpinHistory history;
    return history;
}

// The normal input ring has two sources of work: graphics submissions and
// host control messages. Arm before checking both to avoid lost wakeups.
template<class Predicate>
inline bool waitForInput(uint32_t& word, Predicate pending) {
    __atomic_store_n(&word, armed, __ATOMIC_SEQ_CST);
    if (!pending() && !park(word, nullptr, inputHistory())) {
        __atomic_store_n(&word, 0u, __ATOMIC_SEQ_CST);
        return false;
    }
    __atomic_store_n(&word, ready, __ATOMIC_SEQ_CST);
    return true;
}

template<class Predicate>
inline bool spinUntil(Predicate progressed, SpinHistory& history = inputHistory(), int64_t base = 48000) {
    const auto budget = history.budget(base);
    const auto limit = nowNs() + budget;
    const int batches = budget > base ? 1024 : 512;
    for (int batch = 0; batch < batches; ++batch) {
        for (int i = 0; i < 32; ++i) {
            if (progressed()) {
                history.hit();
                return true;
            }
        }
        if (nowNs() >= limit) break;
    }
    return false;
}

// One transfer history per worker and predicate type. Distinct lambda
// call sites isolate uploads, backpressure and replies. No shared writes.
template<class Predicate>
inline void wait(uint32_t& word, Predicate progressed) {
    static thread_local SpinHistory history;
    if (spinUntil(progressed, history, 80000)) return;
    uint32_t expected = ready;
    if (!__atomic_compare_exchange_n(&word, &expected, armed, false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        sched_yield(); // unmodified peer
        return;
    }
    // Recheck after arming. A signal between this test and entering the
    // kernel changes the word, so FUTEX_WAIT returns EAGAIN instead.
    if (!progressed()) {
        const timespec guard{0, 50000000}; // also recheck peer exit / device loss
        if (!park(word, &guard, history)) {
            sched_yield(); // device mapping has no shared futex support
        }
    }
    __atomic_store_n(&word, ready, __ATOMIC_SEQ_CST);
}
} // namespace asg_progress
