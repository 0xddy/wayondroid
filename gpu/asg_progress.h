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
inline void signal(uint32_t& word) {
    if (__atomic_load_n(&word, __ATOMIC_SEQ_CST) != armed) return;
    if (__atomic_exchange_n(&word, ready, __ATOMIC_SEQ_CST) == armed) {
        syscall(SYS_futex, &word, FUTEX_WAKE, 1, nullptr, nullptr, 0);
    }
}

template<class Predicate>
inline void wait(uint32_t& word, Predicate progressed) {
    // A short transfer often completes before the scheduler can park us.
    for (int i = 0; i < 32; ++i) if (progressed()) return;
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
