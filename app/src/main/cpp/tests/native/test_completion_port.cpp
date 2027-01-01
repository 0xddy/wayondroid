#include "completion_port.h"

#include <cassert>
#include <sys/eventfd.h>

int main() {
    vine::CompletionPort port;
    std::vector<pollfd> control;
    const int a = eventfd(1, EFD_NONBLOCK);
    const int b = eventfd(1, EFD_NONBLOCK);
    assert(a >= 0 && b >= 0);
    int calls = 0;
    vine::CompletionPort::Key x = 0, y = 0;
    auto retire = [&](uint32_t events) {
        assert(events & EPOLLIN);
        ++calls;
        port.cancel(x);
        port.cancel(y); // The second item in this batch is now stale.
    };
    x = port.watch(a, EPOLLIN, retire);
    y = port.watch(b, EPOLLIN, retire);
    assert(x && y && x != y);
    assert(port.wait(control, 200) > 0 && calls == 1);
    auto z = port.watch(a, EPOLLOUT, retire);
    assert(z && z != x && !port.update(x, EPOLLIN));
    port.cancel(x);
    assert(port.update(z, EPOLLIN));
    control.push_back({b, POLLIN, 0});
    assert(port.wait(control, 200) > 0 && calls == 2);
    assert(control.size() == 1 && control[0].revents == POLLIN);
    port.cancel(z);
    close(a);
    close(b);
    control.clear();
    const auto now = port.now();
    port.cancel(port.at(now, [] { assert(false); }));
    calls = 0;
    for (int i = 0; i < 40; ++i) port.at(now, [&] { ++calls; });
    port.wait(control, 100);
    assert(calls == 32);
    port.wait(control, 100);
    assert(calls == 40);
    port.at(port.now() + 5, [&] { ++calls; port.stop(); });
    assert(port.run() && calls == 41);
}
