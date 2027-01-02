#include "wl_internal.h"

#include <cerrno>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

namespace vine::wl {

namespace {

bool reply_sync_resource(int fd, uint32_t resource) {
    ssize_t n;
    do { n = send(fd, &resource, sizeof resource, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof resource;
}

void close_sync_conn(SyncConn& c) {
    for (int f : c.in_fds) close(f);
    c.in_fds.clear();
    if (c.fd >= 0) {
        close(c.fd);
        c.fd = -1;
    }
}

} // namespace

void Server::discard_multilayer(PendingMultiLayerFrame& frame) {
    for (int f : frame.release_fds) signal_and_close_fence(f);
    frame.release_fds.clear();
    for (uint32_t i = 0; i < VINE_SYNC_MAX_LAYERS; ++i) {
        if (frame.acquire_fds[i] >= 0) {
            close(frame.acquire_fds[i]);
            frame.acquire_fds[i] = -1;
        }
    }
    frame.count = 0;
}

void Server::register_multilayer_frame(PendingMultiLayerFrame&& frame) {
    if (frame.count == 0 || frame.count > VINE_SYNC_MAX_LAYERS || !watching()) {
        discard_multilayer(frame);
        return;
    }
    if (pending_multilayer_.size() >= 8) {
        discard_multilayer(pending_multilayer_.front());
        pending_multilayer_.erase(pending_multilayer_.begin());
    }
    frame.since_ms = now_ms();
    pending_multilayer_.push_back(std::move(frame));
    if (!pending_fence_key_) {
        pending_fence_key_ = port_.at(CompletionPort::now() + kHoldMaxMs, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
}

bool Server::take_pending_multilayer(uint32_t base_resource, PendingMultiLayerFrame* out) {
    if (!base_resource || !out || pending_multilayer_.empty()) return false;
    for (size_t i = 0; i < pending_multilayer_.size(); ++i) {
        if (pending_multilayer_[i].count > 0 &&
            pending_multilayer_[i].layers[0].resource == base_resource) {
            *out = std::move(pending_multilayer_[i]);
            pending_multilayer_.erase(pending_multilayer_.begin() + (ptrdiff_t)i);
            if (pending_fences_.empty() && pending_acquires_.empty() &&
                pending_multilayer_.empty() && pending_fence_key_) {
                port_.cancel(pending_fence_key_);
                pending_fence_key_ = 0;
            }
            return true;
        }
    }
    return false;
}

bool Server::is_gpu_resource_held(uint32_t resource) const {
    if (!resource) return false;
    for (const auto& client : clients_) {
        if (client->is_resource_held(resource)) return true;
    }
    return false;
}

void Server::register_release_fence(uint32_t resource, int fd, bool pre_commit) {
    if (fd < 0) return;
    if (!resource || !watching()) {
        signal_and_close_fence(fd);
        return;
    }
    if (!pre_commit) {
        for (auto it = clients_.rbegin(); it != clients_.rend(); ++it) {
            if ((*it)->attach_release_fence(resource, fd)) return;
        }
    }
    // Pre-commit registration (or wayland-0.sync arriving slightly ahead of
    // wayland-0's wl_surface.commit): hold until Client::hold() adopts it.
    if (pending_fences_.size() >= 16) {
        signal_and_close_fence(pending_fences_.front().fd);
        pending_fences_.erase(pending_fences_.begin());
    }
    pending_fences_.push_back({resource, fd, now_ms()});
    if (!pending_fence_key_) {
        pending_fence_key_ = port_.at(CompletionPort::now() + kHoldMaxMs, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
}

void Server::register_acquire_fence(uint32_t resource, int fd) {
    if (fd < 0) return;
    if (!resource || !watching()) {
        close(fd);
        return;
    }
    // Replace any older unclaimed acquire fence for the same resource.
    for (auto& pa : pending_acquires_) {
        if (pa.resource == resource) {
            if (pa.fd >= 0) close(pa.fd);
            pa.fd = fd;
            pa.since_ms = now_ms();
            return;
        }
    }
    if (pending_acquires_.size() >= 16) {
        if (pending_acquires_.front().fd >= 0) close(pending_acquires_.front().fd);
        pending_acquires_.erase(pending_acquires_.begin());
    }
    pending_acquires_.push_back({resource, fd, now_ms()});
    if (!pending_fence_key_) {
        pending_fence_key_ = port_.at(CompletionPort::now() + kHoldMaxMs, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
}

int Server::take_pending_acquire_fence(uint32_t resource) {
    if (!resource || pending_acquires_.empty()) return -1;
    int found = -1;
    for (size_t i = 0; i < pending_acquires_.size(); ++i) {
        if (pending_acquires_[i].resource == resource) {
            found = pending_acquires_[i].fd;
            pending_acquires_.erase(pending_acquires_.begin() + (ptrdiff_t)i);
            break;
        }
    }
    if (pending_fences_.empty() && pending_acquires_.empty() &&
        pending_multilayer_.empty() && pending_fence_key_) {
        port_.cancel(pending_fence_key_);
        pending_fence_key_ = 0;
    }
    return found;
}

void Server::drain_sync_readable() {
    for (auto it = syncs_.begin(); it != syncs_.end();) {
        if (!read_sync(*it)) {
            port_.cancel(it->key);
            close_sync_conn(*it);
            it = syncs_.erase(it);
        } else {
            ++it;
        }
    }
}

void Server::take_pending_fences(uint32_t resource, std::vector<int>* out) {
    if (!resource || !out || pending_fences_.empty()) return;
    for (size_t i = 0; i < pending_fences_.size();) {
        if (pending_fences_[i].resource == resource) {
            out->push_back(pending_fences_[i].fd);
            pending_fences_.erase(pending_fences_.begin() + (ptrdiff_t)i);
        } else {
            ++i;
        }
    }
    if (pending_fences_.empty() && pending_acquires_.empty() &&
        pending_multilayer_.empty() && pending_fence_key_) {
        port_.cancel(pending_fence_key_);
        pending_fence_key_ = 0;
    }
}

void Server::service_sync_waiters() {
    const bool detached = !watching();
    const uint32_t now = now_ms();
    int next_wait = -1;
    for (size_t i = 0; i < pending_fences_.size();) {
        const auto& pf = pending_fences_[i];
        if (detached || now - pf.since_ms >= kHoldMaxMs) {
            signal_and_close_fence(pf.fd);
            pending_fences_.erase(pending_fences_.begin() + (ptrdiff_t)i);
        } else {
            const int left = (int)(kHoldMaxMs - (now - pf.since_ms));
            if (next_wait < 0 || left < next_wait) next_wait = left;
            ++i;
        }
    }
    for (size_t i = 0; i < pending_acquires_.size();) {
        const auto& pa = pending_acquires_[i];
        if (detached || now - pa.since_ms >= kHoldMaxMs) {
            if (pa.fd >= 0) close(pa.fd);
            pending_acquires_.erase(pending_acquires_.begin() + (ptrdiff_t)i);
        } else {
            const int left = (int)(kHoldMaxMs - (now - pa.since_ms));
            if (next_wait < 0 || left < next_wait) next_wait = left;
            ++i;
        }
    }
    for (size_t i = 0; i < pending_multilayer_.size();) {
        auto& pm = pending_multilayer_[i];
        if (detached || now - pm.since_ms >= kHoldMaxMs) {
            discard_multilayer(pm);
            pending_multilayer_.erase(pending_multilayer_.begin() + (ptrdiff_t)i);
        } else {
            const int left = (int)(kHoldMaxMs - (now - pm.since_ms));
            if (next_wait < 0 || left < next_wait) next_wait = left;
            ++i;
        }
    }
    if (pending_fence_key_) {
        port_.cancel(pending_fence_key_);
        pending_fence_key_ = 0;
    }
    if (next_wait >= 0) {
        pending_fence_key_ = port_.at(CompletionPort::now() + next_wait, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
    for (auto it = syncs_.begin(); it != syncs_.end();) {
        if (it->waiting_resource != 0 && (detached || !is_gpu_resource_held(it->waiting_resource))) {
            const uint32_t res = it->waiting_resource;
            it->waiting_resource = 0;
            if (!reply_sync_resource(it->fd, res)) {
                port_.cancel(it->key);
                close_sync_conn(*it);
                it = syncs_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

void Server::accept_sync() {
    const int fd = accept4(sync_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    SyncConn conn{};
    conn.fd = fd;
    auto it = syncs_.insert(syncs_.end(), std::move(conn));
    it->key = port_.watch(fd, EPOLLIN, [this, it](uint32_t events) {
        if (!(events & EPOLLIN) || !read_sync(*it)) {
            port_.cancel(it->key);
            close_sync_conn(*it);
            syncs_.erase(it);
        }
    });
    if (!it->key) { close(fd); syncs_.erase(it); }
}

bool Server::read_sync(SyncConn& c) {
    for (;;) {
        iovec iov{c.buf + c.have, sizeof c.buf - c.have};
        alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * (VINE_SYNC_MAX_LAYERS * 2 + 4))]{};
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctrl;
        mh.msg_controllen = sizeof ctrl;
        const ssize_t n = recvmsg(c.fd, &mh, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (n >= 0) {
            for (cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
                if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
                const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                for (size_t i = 0; i < count; ++i) {
                    if (c.in_fds.size() < 32) c.in_fds.push_back(fds[i]);
                    else close(fds[i]);
                }
            }
        }
        if (n < 0) {
            return errno == EAGAIN || errno == EINTR;
        }
        if (n == 0) {
            return false;
        }
        c.have += (size_t)n;

        auto take_fd = [&]() -> int {
            if (c.in_fds.empty()) return -1;
            const int f = c.in_fds.front();
            c.in_fds.pop_front();
            return f;
        };

        while (c.have >= 4) {
            uint32_t raw_word = 0;
            memcpy(&raw_word, c.buf, sizeof raw_word);

            if ((raw_word & VINE_SYNC_MULTILAYER_MAGIC_MASK) == VINE_SYNC_MULTILAYER_MAGIC) {
                const uint32_t count = raw_word & 0xFFFFu;
                if (count == 0 || count > VINE_SYNC_MAX_LAYERS) return false;
                const size_t need = 4u + (size_t)count * sizeof(vine_sync_layer_desc_t);
                if (c.have < need) break;

                PendingMultiLayerFrame frame;
                frame.count = count;
                memcpy(frame.layers, c.buf + 4, (size_t)count * sizeof(vine_sync_layer_desc_t));
                c.have -= need;
                if (c.have) memmove(c.buf, c.buf + need, c.have);

                frame.release_fds.reserve(count);
                for (uint32_t i = 0; i < count; ++i) {
                    const int rel = take_fd();
                    if (rel >= 0) frame.release_fds.push_back(rel);
                    if (frame.layers[i].flags & VINE_LAYER_F_HAS_ACQUIRE) {
                        frame.acquire_fds[i] = take_fd();
                    }
                }
                register_multilayer_frame(std::move(frame));
                continue;
            }

            c.have -= 4;
            if (c.have) memmove(c.buf, c.buf + 4, c.have);

            const bool acquire_only = (raw_word & kSyncAcquireOnlyBit) != 0;
            const bool pre_commit = (raw_word & kSyncPreCommitBit) != 0;
            const uint32_t resource = raw_word & kSyncResourceMask;
            if (acquire_only) {
                const int fd0 = take_fd();
                if (fd0 >= 0) register_acquire_fence(resource, fd0);
            } else if (!c.in_fds.empty()) {
                // Single-layer asynchronous eventfd release fence (+ optional GPU acquire sync_file).
                // Linux AF_UNIX SOCK_STREAM stops recvmsg at the next SCM_RIGHTS boundary, so all
                // remaining fds from this recvmsg belong to this 4-byte message.
                const int fd0 = take_fd();
                const int fd1 = (c.have == 0) ? take_fd() : -1;
                if (fd0 >= 0) register_release_fence(resource, fd0, pre_commit);
                if (fd1 >= 0) register_acquire_fence(resource, fd1);
            } else if (!resource || !watching() || !is_gpu_resource_held(resource)) {
                c.waiting_resource = 0;
                if (!reply_sync_resource(c.fd, resource)) return false;
            } else {
                c.waiting_resource = resource;
            }
        }
    }
}

} // namespace vine::wl
