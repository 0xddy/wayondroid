// Linux or Android NDK. The eventfds stand in for pollable sync_file fds.
#include "frame_fences.h"
#include <cassert>
#include <fcntl.h>
#include <thread>

using vine::display::FrameFences;

int main() {
    FrameFences queue;
    std::vector<uint32_t> ack;
    auto drain = [&] {
        std::vector<pollfd> fds{{-1, POLLIN, 0}};
        queue.arm(fds);
        assert(poll(fds.data(), fds.size(), 1000) > 0);
        queue.advance(fds, 1, [&](uint32_t seq, int fd) {
            if (fd >= 0) assert(fcntl(fd, F_GETFD) >= 0);
            ack.push_back(seq);
        });
    };
    const int shown = eventfd(0, EFD_CLOEXEC);
    const int release = eventfd(0, EFD_CLOEXEC);
    auto a = queue.submit(2);
    auto b = queue.submit(4);
    auto c = queue.submit(6);
    assert(queue.full());
    b->complete(-1, -1);
    c->complete(-1, -1);
    drain();
    assert(ack.empty());
    std::thread binder([&] { a->complete(shown, release); });
    drain();
    binder.join();
    assert(ack.empty());
    const uint64_t one = 1;
    assert(write(shown, &one, sizeof one) == sizeof one);
    drain();
    assert(queue.full() && ack.empty());
    assert(write(release, &one, sizeof one) == sizeof one);
    drain();
    assert(!queue.full() && ack == std::vector<uint32_t>({2, 4, 6}));
    a.reset();
    assert(fcntl(shown, F_GETFD) < 0 && fcntl(release, F_GETFD) < 0);

    // Surface replacement before a late callback: close its fds but never
    // advance the new surface's release watermark on its behalf.
    auto old = queue.submit(8);
    queue.clear();
    auto current = queue.submit(10);
    const int stale = eventfd(0, EFD_CLOEXEC);
    old->complete(stale, -1);
    old.reset();
    drain();
    assert(ack.back() == 6 && fcntl(stale, F_GETFD) < 0);
    current->complete(-1, -1);
    drain();
    assert(ack.back() == 10);
    // Already signalled on submission, including a wrapped sequence.
    queue.submit(0)->complete(eventfd(1, EFD_CLOEXEC), eventfd(1, EFD_CLOEXEC));
    drain();
    assert(ack.back() == 0);

    // Two later frames signal in the same batch, ahead of the first
    // callback. No wake loop on already-readable fds or premature reuse.
    const int first = eventfd(0, EFD_CLOEXEC);
    auto head = queue.submit(12);
    queue.submit(14)->complete(eventfd(1, EFD_CLOEXEC), eventfd(1, EFD_CLOEXEC));
    queue.submit(16)->complete(-1, eventfd(1, EFD_CLOEXEC));
    drain();
    std::vector<pollfd> waiting;
    queue.arm(waiting);
    assert(queue.full() && waiting.size() == 1 && ack.back() == 0);
    head->complete(first, -1);
    drain();
    assert(ack.back() == 0);
    assert(write(first, &one, sizeof one) == sizeof one);
    const auto before = ack.size();
    drain();
    assert(ack.size() == before + 3 && ack[before] == 12 && ack[before+1] == 14 && ack.back() == 16);
}
