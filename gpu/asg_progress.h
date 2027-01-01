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

// The normal input ring has two sources of work: graphics submissions and
// host control messages. Both change their predicate before calling signal.
// Arm first so a racing notification either changes the predicate or makes
// FUTEX_WAIT fail with EAGAIN. An idle renderer needs no timer.
template<class Predicate>
inline bool waitForInput(uint32_t& word, Predicate pending) {
    __atomic_store_n(&word, armed, __ATOMIC_SEQ_CST);
    if (!pending() && syscall(SYS_futex, &word, FUTEX_WAIT, armed, nullptr, nullptr, 0) < 0 &&
        errno != EAGAIN && errno != EINTR) {
        __atomic_store_n(&word, 0u, __ATOMIC_SEQ_CST);
        return false;
    }
    __atomic_store_n(&word, ready, __ATOMIC_SEQ_CST);
    return true;
}

inline int64_t nowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// Adjacent synchronous Vulkan operations often finish within a scheduler
// handoff. Bound the active part by both time and iterations.
template<class Predicate>
inline bool spinUntil(Predicate progressed, int64_t budgetNs = 48000) {
    const auto limit = nowNs() + budgetNs;
    for (int batch = 0; batch < 512; ++batch) {
        for (int i = 0; i < 32; ++i) if (progressed()) return true;
        if (nowNs() >= limit) break;
    }
    return false;
}

template<class Predicate>
inline void wait(uint32_t& word, Predicate progressed) {
    // Transfers with a request already in flight have a longer budget
    // than the gap between successive submissions on an idle receiver.
    if (spinUntil(progressed, 80000)) return;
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
        if (syscall(SYS_futex, &word, FUTEX_WAIT, armed, &guard, nullptr, 0) < 0 &&
            errno != EAGAIN && errno != EINTR && errno != ETIMEDOUT) {
            sched_yield(); // device mapping has no shared futex support
        }
    }
    __atomic_store_n(&word, ready, __ATOMIC_SEQ_CST);
}
} // namespace asg_progress
