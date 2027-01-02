#include "wl_internal.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace vine::wl {

namespace {

// The payload is just a doorbell. The release-published vinefb sequence
// (and host_shown_seq on the way back) remains the source of truth. A
// full socket already contains a wakeup, so bursts can safely coalesce.
void notify_frame(int fd) {
    ssize_t n;
    do { n = send(fd, "F", 1, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
}

bool notify_fence_record_multi(int fd, uint32_t seq, const int* fds, size_t n_fds) {
    iovec iov{&seq, sizeof seq};
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * VINE_SYNC_MAX_LAYERS)]{};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (fds && n_fds > 0 && n_fds <= VINE_SYNC_MAX_LAYERS) {
        mh.msg_control = ctrl;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * n_fds);
        cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * n_fds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * n_fds);
    }
    ssize_t n;
    do { n = sendmsg(fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof seq;
}

bool notify_fence_record(int fd, uint32_t seq, int acquire_fd) {
    return notify_fence_record_multi(fd, seq, acquire_fd >= 0 ? &acquire_fd : nullptr,
                                     acquire_fd >= 0 ? 1u : 0u);
}

} // namespace

bool Server::listen_input(const std::string& path, std::string* error) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    // Publish only after listen(). A subscriber observing the rename can
    // connect immediately, without a timer between bind and listen.
    const std::string staging = path + ".new";
    if (staging.size() >= sizeof sa.sun_path) {
        if (error) *error = "socket path too long: " + path;
        return false;
    }
    memcpy(sa.sun_path, staging.c_str(), staging.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        if (error) *error = std::string("socket: ") + strerror(errno);
        return false;
    }
    unlink(staging.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd, 4) != 0 ||
        rename(staging.c_str(), path.c_str()) != 0) {
        if (error) *error = "listen on " + path + ": " + strerror(errno);
        unlink(staging.c_str());
        close(fd);
        return false;
    }
    input_fd_ = fd;
    input_path_ = path;
    return true;
}

bool Server::watching() const {
    return std::any_of(inputs_.begin(), inputs_.end(), [](const auto& c) { return c.watch; });
}

void Server::service_watchers() {
    for (size_t i = clients_.size(); i-- > 0;) service(clients_[i].get(), 0);
    service_sync_waiters();
}

void Server::accept_input() {
    const int fd = accept4(input_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    auto it = inputs_.insert(inputs_.end(), InputConn{fd, {}});
    it->key = port_.watch(fd, EPOLLIN, [this, it](uint32_t events) {
        if (!(events & EPOLLIN) || !read_input(*it)) {
            port_.cancel(it->key);
            close(it->fd);
            const bool watch = it->watch;
            inputs_.erase(it);
            if (watch) service_watchers();
            return;
        }
        if (it->watch) service_watchers();
    });
    if (!it->key) { close(fd); inputs_.erase(it); }
}

bool Server::notify_gpu_fence(uint32_t seq, int acquire_fd) {
    if (acquire_fd < 0) return false;
    bool delivered = false;
    if (seq) {
        for (const auto& c : inputs_) {
            if (c.watch_fence && notify_fence_record(c.fd, seq, acquire_fd)) {
                delivered = true;
            }
        }
    }
    close(acquire_fd);
    return delivered;
}

uint32_t Server::notify_gpu_fences(uint32_t seq, const int* acquire_fds, uint32_t count) {
    if (!acquire_fds || count == 0 || count > VINE_SYNC_MAX_LAYERS) return 0u;
    int packed[VINE_SYNC_MAX_LAYERS];
    size_t n_packed = 0;
    uint32_t mask = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        if (acquire_fds[i] >= 0) {
            packed[n_packed++] = acquire_fds[i];
            mask |= (1u << i);
        }
    }
    bool delivered = false;
    if (seq && n_packed > 0) {
        for (const auto& c : inputs_) {
            if (c.watch_fence && notify_fence_record_multi(c.fd, seq, packed, n_packed)) {
                delivered = true;
            }
        }
    }
    for (size_t i = 0; i < n_packed; ++i) close(packed[i]);
    return delivered ? mask : 0u;
}

void Server::frame_ready(bool skip_fence_watchers) {
    ++frames_;
    for (const auto& c : inputs_) {
        if (!c.watch) continue;
        if (c.watch_fence) {
            if (!skip_fence_watchers) notify_fence_record(c.fd, 0, -1);
        } else {
            notify_frame(c.fd);
        }
    }
}

bool Server::read_input(InputConn& c) {
    char buf[4096];
    const ssize_t n = read(c.fd, buf, sizeof buf);
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    if (n == 0) return false;
    c.buf.append(buf, (size_t)n);
    size_t start = 0;
    for (size_t nl; (nl = c.buf.find('\n', start)) != std::string::npos; start = nl + 1) {
        if (c.buf.compare(start, nl - start, "watch") == 0) {
            c.watch = true;
            c.watch_fence = false;
            notify_frame(c.fd); // cover commits between open and subscribe
            continue;
        }
        if (c.buf.compare(start, nl - start, "watch_fence") == 0) {
            c.watch = true;
            c.watch_fence = true;
            notify_fence_record(c.fd, 0, -1);
            continue;
        }
        if (c.watch) {
            // A missing or coalesced timing report cannot authorise reuse.
            // Buffer lifetime depends on the mapped release watermark.
            unsigned seq;
            unsigned long long ns;
            char trailing;
            if (nl > start && sscanf(c.buf.substr(start, nl - start).c_str(), "a %u %llu%c",
                                     &seq, &ns, &trailing) == 2 && seq && !(seq & 1u) &&
                sink_->gpu_shown_after(seq - 2)) {
                for (const auto& client : clients_) client->presented(seq, ns);
            }
            continue;
        }
        std::vector<InputEvent> evs;
        std::string error;
        if (!parse_input_line(c.buf.substr(start, nl - start), &evs, &error)) {
            log(error);
            continue;
        }
        for (const InputEvent& e : evs) inject(e);
    }
    c.buf.erase(0, start);
    return c.buf.size() < 65536;
}

Client* Server::focus() const {
    // The newest client with a toplevel: a restarted hwcomposer replaces the old one.
    for (auto it = clients_.rbegin(); it != clients_.rend(); ++it)
        if ((*it)->toplevel_surface()) return it->get();
    return nullptr;
}

bool Server::inject(const InputEvent& e) {
    Client* c = focus();
    if (!c) return false;
    c->deliver(e);
    if (c->wants_write()) port_.update(c->socket_key, EPOLLIN | EPOLLOUT);
    return true;
}

} // namespace vine::wl
