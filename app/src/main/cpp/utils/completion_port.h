#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <poll.h>
#include <sys/epoll.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace vine {

// One owner per event loop. Kernel readiness and timers are internal to
// the port. Operation callbacks may submit or retire other operations,
// including another event in the current batch. Never dispatch by fd alone.
class CompletionPort {
public:
    using Key = uint64_t;
    using Handler = std::function<void(uint32_t)>;
    CompletionPort() = default;
    CompletionPort(const CompletionPort&) = delete;
    CompletionPort& operator=(const CompletionPort&) = delete;
    ~CompletionPort() { if (port_ >= 0) close(port_); }

    // Multishot, level triggered. Cancel before releasing the descriptor.
    Key watch(int fd, uint32_t events, Handler handler) {
        if (port_ < 0) port_ = epoll_create1(EPOLL_CLOEXEC);
        const Key key = ++next_;
        epoll_event ev{};
        ev.events = events;
        ev.data.u64 = key;
        if (port_ < 0 || epoll_ctl(port_, EPOLL_CTL_ADD, fd, &ev)) return 0;
        sources_.emplace(key, Source{fd, events, std::move(handler)});
        return key;
    }

    bool update(Key key, uint32_t events) {
        auto it = sources_.find(key);
        if (it == sources_.end()) return false;
        if (it->second.events == events) return true;
        epoll_event ev{};
        ev.events = events;
        ev.data.u64 = key;
        if (epoll_ctl(port_, EPOLL_CTL_MOD, it->second.fd, &ev)) return false;
        it->second.events = events;
        return true;
    }

    Key at(int64_t when, std::function<void()> fn) {
        const Key key = ++next_;
        deadlines_.emplace(key, timers_.emplace(when, Timer{key, std::move(fn)}));
        return key;
    }

    void cancel(Key key) {
        if (!key) return;
        auto it = sources_.find(key);
        if (it != sources_.end()) {
            epoll_ctl(port_, EPOLL_CTL_DEL, it->second.fd, nullptr);
            sources_.erase(it);
        } else {
            auto timer = deadlines_.find(key);
            if (timer == deadlines_.end()) return;
            timers_.erase(timer->second);
            deadlines_.erase(timer);
        }
    }

    static int64_t now() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    }

    void stop() { stopping_ = true; }

    bool run() {
        std::vector<pollfd> none;
        while (!stopping_) {
            if (wait(none, -1) < 0 && errno != EINTR) return false;
        }
        return true;
    }

    // Small, transient sets (control pipe, hot-plugged Wayland peers) can
    // join the same sleep without epoll_ctl churn. Persistent operations
    // never enter this array. The CQ batch is bounded for fairness.
    int wait(std::vector<pollfd>& control, int timeout) {
        if (!timers_.empty()) {
            const int left = (int)std::clamp<int64_t>(timers_.begin()->first - now(), 0, INT32_MAX);
            if (timeout < 0 || left < timeout) timeout = left;
        }
        const bool registered = !sources_.empty();
        const bool direct = control.empty() && registered;
        int n = 0;
        bool ready = direct;
        if (!direct) {
            if (registered) control.push_back({port_, POLLIN, 0});
            n = poll(control.data(), control.size(), timeout);
            ready = registered && n > 0 && control.back().revents;
            if (registered) control.pop_back();
            if (n < 0) return n;
        }
        if (ready) {
            epoll_event batch[32];
            const int count = epoll_wait(port_, batch, 32, direct ? timeout : 0);
            if (count < 0) return -1;
            if (direct) n = count;
            for (int i = 0; i < count; ++i) {
                auto it = sources_.find(batch[i].data.u64);
                if (it == sources_.end()) continue;
                auto fn = it->second.fn; // allow self-cancellation
                fn(batch[i].events);
            }
        }
        if (!timers_.empty()) {
            const int64_t end = now();
            for (int i = 0; i < 32 && !timers_.empty() && timers_.begin()->first <= end; ++i) {
                auto it = timers_.begin();
                auto fn = std::move(it->second.fn);
                deadlines_.erase(it->second.key);
                timers_.erase(it);
                fn();
            }
        }
        return n;
    }

private:
    struct Source { int fd; uint32_t events; Handler fn; };
    struct Timer { Key key; std::function<void()> fn; };
    using Timers = std::multimap<int64_t, Timer>;
    int port_ = -1;
    bool stopping_ = false;
    Key next_ = 0;
    Timers timers_;
    std::unordered_map<Key, Timers::iterator> deadlines_;
    std::unordered_map<Key, Source> sources_;
};

} // namespace vine
