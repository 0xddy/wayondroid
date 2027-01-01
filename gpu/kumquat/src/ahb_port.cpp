#include "completion_port.h"
#include <sys/socket.h>

using Send = int (*)(const void*, int);
using Release = void (*)(void*);
using Service = bool (*)(int, Send, Release);

// The Rust service owns AHardwareBuffer lifetimes. This loop owns the
// listener and peers and never exports a pointer to a stack-owned object.
extern "C" void vine_run_ahb(int listener, Service service, Send send_handle, Release release) {
    vine::CompletionPort port;
    std::unordered_map<int, vine::CompletionPort::Key> clients;
    auto accept_peer = [&](uint32_t events) {
        if (!(events & EPOLLIN)) return port.stop();
        int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) return;
        if (clients.size() >= 16) { close(fd); return; }
        auto key = port.watch(fd, EPOLLIN, [&, fd](uint32_t ready) {
            if ((ready & EPOLLIN) && service(fd, send_handle, release)) return;
            port.cancel(clients.at(fd));
            clients.erase(fd);
            close(fd);
        });
        if (key) clients.emplace(fd, key);
        else close(fd);
    };
    if (port.watch(listener, EPOLLIN, accept_peer)) port.run();
    for (const auto& entry : clients) close(entry.first);
    close(listener);
}
