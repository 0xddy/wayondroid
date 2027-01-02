#include "wl_internal.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace vine::wl {

Client::~Client() {
    objects_.clear();
    for (Held& h : held_) {
        for (int f : h.release_fds) signal_and_close_fence(f);
    }
    held_.clear();
    for (int f : in_fds_) close(f);
    for (int f : out_fds_) close(f);
    if (fd_ >= 0) close(fd_);
}

int Msg::fd() {
    const int f = client->take_fd();
    if (f < 0) ok = false;
    return f;
}

void Client::hold(uint32_t surface, uint32_t buffer, uint32_t resource, uint32_t seq) {
    std::vector<int> fds;
    server_->take_pending_fences(resource, &fds);
    hold_with_fences(surface, buffer, resource, seq, std::move(fds));
}

void Client::hold_with_fences(uint32_t surface, uint32_t buffer, uint32_t resource, uint32_t seq,
                              std::vector<int> release_fds) {
    supersede(surface);
    // If an older frame reused the same base wl_buffer (e.g. static wallpaper on
    // layer 0 while an overlay layer 1 changed), detach the wl_buffer id so we do
    // not send a premature wl_buffer.release, but KEEP its release_fds until the
    // host DPU retires that frame!
    for (size_t i = 0; i < held_.size();) {
        if (held_[i].buffer == buffer) {
            if (held_[i].release_fds.empty()) {
                held_.erase(held_.begin() + (ptrdiff_t)i);
                continue;
            }
            held_[i].buffer = 0;
        }
        ++i;
    }
    Held h{surface, buffer, resource, seq, true, 0, std::move(release_fds)};
    held_.push_back(std::move(h));
}

void Client::supersede(uint32_t surface) {
    const uint32_t now = now_ms();
    for (Held& h : held_) {
        if (h.surface == surface && h.newest) {
            h.newest = false;
            h.since_ms = now;
        }
    }
}

void Client::drop_held(uint32_t buffer) {
    for (size_t i = 0; i < held_.size(); ++i) {
        if (held_[i].buffer == buffer) {
            for (int f : held_[i].release_fds) signal_and_close_fence(f);
            held_.erase(held_.begin() + (ptrdiff_t)i);
            return;
        }
    }
}

bool Client::is_resource_held(uint32_t resource) const {
    if (!resource) return false;
    for (const Held& h : held_) {
        if (h.resource == resource) return true;
    }
    return false;
}

bool Client::is_buffer_held(uint32_t buffer) const {
    for (const Held& h : held_) {
        if (h.buffer == buffer) return true;
    }
    return false;
}

bool Client::attach_release_fence(uint32_t resource, int fd) {
    if (!resource || fd < 0) return false;
    // Prefer the newest held entry for this resource (just committed by the
    // current frame). Scan back-to-front so the latest commit wins.
    for (auto it = held_.rbegin(); it != held_.rend(); ++it) {
        if (it->resource == resource && it->newest) {
            it->release_fds.push_back(fd);
            return true;
        }
    }
    return false;
}

void Client::feedback(uint32_t object, uint32_t seq) {
    if (!seq || !server_->watching()) {
        discard(object);
        return;
    }
    // Bound outstanding feedback even for an indefinitely detached window.
    if (feedback_.size() == 16) {
        discard(feedback_.front().id);
        feedback_.pop_front();
    }
    feedback_.push_back({object, seq});
}

void Client::presented(uint32_t seq, uint64_t ns) {
    if (feedback_.empty()) return;
    const bool fresh = ns && ns > last_present_ns_;
    while (!feedback_.empty() && (int32_t)(seq - feedback_.front().seq) >= 0) {
        const auto f = feedback_.front();
        feedback_.pop_front();
        if (!fresh || f.seq != seq) {
            discard(f.id);
            continue;
        }
        // The MSC is unknown. Never count application commits as vblanks.
        const uint64_t sec = ns / 1000000000;
        event(f.id, 1).u32(sec >> 32).u32((uint32_t)sec).u32(ns % 1000000000)
            .u32(1000000000000ULL / server_->refresh_mhz()).u32(0).u32(0).u32(1);
        if (!last_present_ns_) server_->log("wp_presentation: first host fence delivered");
        last_present_ns_ = ns;
        destroy(f.id);
    }
    reap();
}

int Client::release_held(uint32_t now) {
    const FrameSink* sink = server_->sink();
    int wait = -1;
    // A late fence is still owned by the display. Only headless clients
    // without a subscriber retain the old disconnect grace period.
    const bool detached = !server_->watching();
    for (size_t i = 0; i < held_.size();) {
        const Held& h = held_[i];
        if (!h.newest && (sink->gpu_shown_after(h.seq) || (detached && now - h.since_ms >= kHoldMaxMs))) {
            if (h.buffer) event(h.buffer, 0);
            for (int f : h.release_fds) signal_and_close_fence(f);
            held_.erase(held_.begin() + (ptrdiff_t)i);
        } else {
            if (detached && !h.newest) {
                const int left = kHoldMaxMs - (now - h.since_ms);
                if (wait < 0 || left < wait) wait = left;
            }
            ++i;
        }
    }
    return wait;
}

bool Client::on_readable() {
    uint8_t buf[kMaxMessage];
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * kMaxFds)];
    iovec iov{buf, sizeof buf};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctrl;
    mh.msg_controllen = sizeof ctrl;
    const ssize_t n = recvmsg(fd_, &mh, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    for (cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int* fds = reinterpret_cast<const int*>(CMSG_DATA(c));
        for (size_t i = 0; i < count; ++i) in_fds_.push_back(fds[i]);
    }
    if (n == 0) return false;
    in_.insert(in_.end(), buf, buf + n);

    size_t pos = 0;
    while (!broken_ && in_.size() - pos >= 8) {
        uint32_t id, word;
        memcpy(&id, &in_[pos], 4);
        memcpy(&word, &in_[pos + 4], 4);
        const size_t size = word >> 16;
        if (size < 8 || size % 4) {
            error(kDisplayId, 1, "bad message size");
            break;
        }
        if (in_.size() - pos < size) break;
        dispatch(id, (uint16_t)(word & 0xffff), &in_[pos + 8], size - 8);
        reap();
        pos += size;
    }
    in_.erase(in_.begin(), in_.begin() + (ptrdiff_t)pos);
    return flush() && !broken_;
}

void Client::dispatch(uint32_t id, uint16_t opcode, const uint8_t* body, size_t len) {
    auto it = objects_.find(id);
    if (it == objects_.end()) {
        // Requests on an object the client already destroyed are harmless.
        return;
    }
    Msg m{this, id, opcode, body, body + len};
    it->second->request(m);
    if (!m.ok && !broken_) error(id, 1, "malformed request " + std::to_string(opcode));
}

bool Client::flush() {
    size_t sent = 0;
    while (sent < out_.size()) {
        iovec iov{out_.data() + sent, out_.size() - sent};
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * kMaxFds)];
        const size_t nfds = std::min(out_fds_.size(), kMaxFds);
        if (nfds) {
            mh.msg_control = ctrl;
            mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
            cmsghdr* c = CMSG_FIRSTHDR(&mh);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
            memcpy(CMSG_DATA(c), out_fds_.data(), sizeof(int) * nfds);
        }
        const ssize_t n = sendmsg(fd_, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) break;
            return false;
        }
        for (size_t i = 0; i < nfds; ++i) close(out_fds_[i]);
        out_fds_.erase(out_fds_.begin(), out_fds_.begin() + (ptrdiff_t)nfds);
        sent += (size_t)n;
    }
    out_.erase(out_.begin(), out_.begin() + (ptrdiff_t)sent);
    return true;
}

// ---- Server core lifecycle & Wayland listener -------------------------

Server::Server(FrameSink* sink, Log log) : sink_(sink), log_(std::move(log)) {
    if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) wake_[0] = wake_[1] = -1;
}

Server::~Server() {
    for (auto& pf : pending_fences_) signal_and_close_fence(pf.fd);
    pending_fences_.clear();
    for (auto& pa : pending_acquires_) {
        if (pa.fd >= 0) close(pa.fd);
    }
    pending_acquires_.clear();
    for (auto& pm : pending_multilayer_) discard_multilayer(pm);
    pending_multilayer_.clear();
    clients_.clear();
    for (auto& s : syncs_) {
        for (int f : s.in_fds) close(f);
        s.in_fds.clear();
        if (s.fd >= 0) close(s.fd);
    }
    if (sync_fd_ >= 0) {
        close(sync_fd_);
        unlink(sync_path_.c_str());
    }
    for (auto& in : inputs_) close(in.fd);
    if (input_fd_ >= 0) {
        close(input_fd_);
        unlink(input_path_.c_str());
    }
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        unlink(path_.c_str());
    }
    for (int f : wake_)
        if (f >= 0) close(f);
}

bool Server::listen(const std::string& path, std::string* error) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path) {
        if (error) *error = "socket path too long: " + path;
        return false;
    }
    memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        if (error) *error = std::string("socket: ") + strerror(errno);
        return false;
    }
    unlink(path.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd, 8) != 0) {
        if (error) *error = "listen on " + path + ": " + strerror(errno);
        close(fd);
        return false;
    }
    listen_fd_ = fd;
    path_ = path;

    // Companion event-driven GPU release barrier socket for guest HWC DEVICE passthrough.
    const std::string spath = path + ".sync";
    if (spath.size() < sizeof sa.sun_path) {
        sockaddr_un ssa{};
        ssa.sun_family = AF_UNIX;
        memcpy(ssa.sun_path, spath.c_str(), spath.size() + 1);
        const int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (sfd >= 0) {
            unlink(spath.c_str());
            if (bind(sfd, reinterpret_cast<sockaddr*>(&ssa), sizeof ssa) == 0 && ::listen(sfd, 4) == 0) {
                sync_fd_ = sfd;
                sync_path_ = spath;
            } else {
                close(sfd);
            }
        }
    }
    return true;
}

void Server::accept_client() {
    const int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    auto owned = std::make_unique<Client>(this, fd);
    auto* client = owned.get();
    client->socket_key = port_.watch(fd, EPOLLIN, [this, client](uint32_t events) { service(client, events); });
    if (!client->socket_key) return;
    clients_.push_back(std::move(owned));
    log("wayland client connected");
}

void Server::service(Client* c, uint32_t events) {
    port_.cancel(c->release_key);
    c->release_key = 0;
    bool keep = (events & EPOLLIN) ? c->on_readable() : !(events & (EPOLLHUP | EPOLLERR));
    if (keep) {
        const int left = c->release_held(now_ms());
        c->trim_idle_gpu_buffers();
        if (left >= 0) c->release_key = port_.at(CompletionPort::now() + left, [this, c] { service(c, 0); });
        keep = (!c->wants_write() || c->flush()) &&
               port_.update(c->socket_key, c->wants_write() ? EPOLLIN | EPOLLOUT : EPOLLIN);
    }
    if (!keep) {
        port_.cancel(c->socket_key);
        port_.cancel(c->release_key);
        clients_.erase(std::find_if(clients_.begin(), clients_.end(), [c](auto& p) { return p.get() == c; }));
        log("wayland client gone");
    }
    service_sync_waiters();
}

bool Server::run() {
    if (!port_.watch(wake_[0], EPOLLIN, [this](uint32_t) { port_.stop(); })) return false;
    if (!port_.watch(listen_fd_, EPOLLIN, [this](uint32_t) { accept_client(); })) return false;
    if (sync_fd_ >= 0 && !port_.watch(sync_fd_, EPOLLIN, [this](uint32_t) { accept_sync(); })) return false;
    if (input_fd_ >= 0 && !port_.watch(input_fd_, EPOLLIN, [this](uint32_t) { accept_input(); })) return false;
    return port_.run();
}

void Server::stop() {
    if (wake_[1] >= 0) (void)!write(wake_[1], "x", 1);
}

} // namespace vine::wl
