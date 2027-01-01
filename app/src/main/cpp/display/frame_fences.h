#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <memory>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <vector>

namespace vine::display {

// Binder publishes the two owned fds together. Only the display thread
// mutates the FIFO. Later callbacks must not release an earlier buffer.
class FrameFences {
    struct Signal {
        int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        ~Signal() { if (fd >= 0) close(fd); }
    };
public:
    struct Frame {
        const uint32_t seq;
        explicit Frame(uint32_t n, std::shared_ptr<Signal> s) : seq(n), signal(std::move(s)) {}
        ~Frame() {
            if (present >= 0) close(present);
            if (release >= 0) close(release);
        }
        void complete(int shown, int previous) {
            present = shown;
            release = previous;
            ready.store(true, std::memory_order_release);
            uint64_t one = 1;
            ssize_t n;
            do { n = write(signal->fd, &one, sizeof one); } while (n < 0 && errno == EINTR);
        }
    private:
        friend class FrameFences;
        std::shared_ptr<Signal> signal;
        std::atomic<bool> ready{false};
        int present = -1, release = -1;
        bool presented = false, released = false;
    };

    bool valid() const { return signal_->fd >= 0; }
    static constexpr size_t kCapacity = 3;
    bool full() const { return pending_.size() >= kCapacity; }
    void clear() { pending_.clear(); }
    std::shared_ptr<Frame> submit(uint32_t seq) {
        auto frame = std::make_shared<Frame>(seq, signal_);
        pending_.push_back(frame);
        return frame;
    }

    // The whole queue fits in six sync_file descriptors. Pick up fences
    // signalled by the same refresh in a single pass through the port.
    void arm(std::vector<pollfd>& fds) const {
        if (pending_.empty()) return;
        fds.push_back({signal_->fd, POLLIN, 0});
        for (const auto& frame : pending_) {
            const auto& f = *frame;
            if (!f.ready.load(std::memory_order_acquire)) continue;
            if (f.present >= 0 && !f.presented) fds.push_back({f.present, POLLIN, 0});
            if (f.release >= 0 && !f.released) fds.push_back({f.release, POLLIN, 0});
        }
    }

    template<class Finish>
    void advance(const std::vector<pollfd>& fds, size_t start, Finish finish) {
        if (start >= fds.size()) return;
        if (fds[start].revents) {
            uint64_t n;
            while (read(signal_->fd, &n, sizeof n) < 0 && errno == EINTR) {}
        }
        for (const auto& frame : pending_) {
            auto& f = *frame;
            if (!f.ready.load(std::memory_order_acquire)) continue;
            for (size_t i = start + 1; i < fds.size(); ++i) {
                if (!fds[i].revents) continue;
                if (fds[i].fd == f.present) f.presented = true;
                if (fds[i].fd == f.release) f.released = true;
            }
        }
        // Never arm a signalled fd again, even when it must wait behind
        // another frame. Only the continuous completed prefix can retire.
        while (!pending_.empty()) {
            auto& f = *pending_.front();
            if (!f.ready.load(std::memory_order_acquire) ||
                (f.present >= 0 && !f.presented) || (f.release >= 0 && !f.released)) break;
            finish(f.seq, f.present);
            pending_.pop_front();
        }
    }

private:
    std::shared_ptr<Signal> signal_ = std::make_shared<Signal>();
    std::deque<std::shared_ptr<Frame>> pending_;
};

} // namespace vine::display
