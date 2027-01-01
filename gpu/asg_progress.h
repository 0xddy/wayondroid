#pragma once

#include <cerrno>
#include <cstdint>
#include <initializer_list>
#include <linux/futex.h>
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

// Publish failure before disarming the gates. A concurrent waiter either
// observes the error in its final check or receives the corresponding wake.
template<class Ring>
inline void fail(uint32_t& error, Ring& requests, Ring& uploads, Ring& replies) {
    __atomic_store_n(&error, 1u, __ATOMIC_SEQ_CST);
    for (auto* ring : {&requests, &uploads, &replies}) {
        signal(ring->unused0[0]);
        signal(ring->unused1[0]);
    }
}

template<class Context>
inline void fail(Context& ctx) {
    fail(ctx.ring_config->in_error, *ctx.to_host,
         *ctx.to_host_large_xfer.ring, *ctx.from_host_large_xfer.ring);
}

// The caller already observed no work. Arm once and close the race with
// one predicate check. A signal before the syscall yields EAGAIN. Neither
// idle input nor transfers use a timer to retry. A broken transfer gets
// one terminal deadline in case an entire peer process disappears.
template<class Predicate>
inline bool awaitArmed(uint32_t& word, Predicate completed, const timespec* deadline) {
    bool ok = true;
    if (!completed() &&
        syscall(SYS_futex, &word, FUTEX_WAIT, armed, deadline, nullptr, 0) < 0) {
        ok = errno == EAGAIN || errno == EINTR;
    }
    __atomic_store_n(&word, ok ? ready : 0u, __ATOMIC_SEQ_CST);
    return ok;
}

// Input has two sources: new commands and control messages. The control
// channel handles unpaired peers. The idle renderer has no deadline.
template<class Predicate>
inline bool waitForInput(uint32_t& word, Predicate pending) {
    __atomic_store_n(&word, armed, __ATOMIC_SEQ_CST);
    return awaitArmed(word, pending, nullptr);
}

template<class Predicate>
inline bool wait(uint32_t& word, Predicate progressed) {
    uint32_t expected = ready;
    if (!__atomic_compare_exchange_n(&word, &expected, armed, false,
                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return false;
    const timespec stallLimit{30, 0};
    return awaitArmed(word, progressed, &stallLimit);
}

template<class Context, class Predicate>
inline void waitForProgress(Context& ctx, uint32_t& word, Predicate progressed) {
    if (!wait(word, [&] {
        return __atomic_load_n(&ctx.ring_config->in_error, __ATOMIC_SEQ_CST) || progressed();
    })) {
        fail(ctx);
    }
}
} // namespace asg_progress
