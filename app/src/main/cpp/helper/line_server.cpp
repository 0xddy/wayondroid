#include "line_server.h"
#include "../utils/vine_utils.h"

#include <algorithm>
#include <csignal>
#include <fcntl.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace vine {

void LineServer::write_out(const std::string& line) {
    queued_ += line.size() + 1;
    if (queued_ > 32u << 20) {
        quit_ = true; // A stalled controller must not exhaust the helper.
        return;
    }
    output_.push_back(line + "\n");
    drain_out();
}

void LineServer::drain_out() {
    while (!output_.empty()) {
        auto& s = output_.front();
        const ssize_t n = write(out_fd_, s.data() + offset_, s.size() - offset_);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && errno == EAGAIN) return;
        if (n <= 0) { quit_ = true; return; }
        queued_ -= n;
        offset_ += n;
        if (offset_ == s.size()) {
            output_.pop_front();
            offset_ = 0;
        }
    }
}

void LineServer::reply(const std::string& id, bool ok, const std::string& payload) {
    if (id == "-") return;
    const auto body = std::string(ok ? "\tok\t" : "\terr\t") + escape_line(payload);
    if (!id.empty() && id[0] == '#') {
        auto it = peers_.find(id);
        if (it == peers_.end()) return;
        auto& p = it->second;
        p.output = p.original + body + "\n";
        serve_debug(id, EPOLLOUT);
        return; // Never let a late debug completion escape onto stdout.
    }
    write_out(id + body);
}

void LineServer::emit(const std::string& event, const std::vector<std::string>& fields) {
    std::string line = "*\t" + event;
    for (const auto& f : fields) line += "\t" + escape_line(f);
    write_out(line);
}

void LineServer::handle_line(const std::string& line) {
    const auto fields = split_fields(line, '\t');
    if (fields.size() < 2) return;
    std::vector<std::string> args;
    for (size_t i = 2; i < fields.size(); ++i) args.push_back(unescape_line(fields[i]));
    dispatch(fields[0], fields[1], args);
}

bool LineServer::listen_debug(const std::string& path, std::string* error) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path) {
        if (error) *error = "socket path too long: " + path;
        return false;
    }
    memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    unlink(path.c_str());
    if (fd < 0 || bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(fd, 4) != 0) {
        if (error) *error = "listen on " + path + ": " + strerror(errno);
        if (fd >= 0) close(fd);
        return false;
    }
    debug_fd_ = fd;
    return true;
}

// One request per connection. The wire id ("d" for --send) is not unique.
void LineServer::accept_debug() {
    const int fd = accept4(debug_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    if (peers_.size() >= 32) { close(fd); return; }
    const auto token = "#" + std::to_string(++serial_);
    auto& p = peers_[token];
    p.fd = fd;
    p.socket = port_.watch(fd, EPOLLIN, [this, token](uint32_t events) { serve_debug(token, events); });
    if (!p.socket) return close_debug(token);
    p.deadline = port_.at(port_.now() + 2000, [this, token] { close_debug(token); });
}

void LineServer::close_debug(const std::string& token) {
    auto it = peers_.find(token);
    if (it == peers_.end()) return;
    auto& p = it->second;
    port_.cancel(p.socket);
    port_.cancel(p.deadline);
    close(p.fd);
    if (p.output.empty() && !p.original.empty()) disconnected(token);
    peers_.erase(it);
}

void LineServer::serve_debug(const std::string& token, uint32_t events) {
    auto it = peers_.find(token);
    if (it == peers_.end()) return;
    auto& p = it->second;
    if ((events & EPOLLIN) && p.original.empty()) {
        char buf[4096];
        const auto n = read(p.fd, buf, sizeof buf);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n > 0 && p.input.size() + n <= 65536) {
            p.input.append(buf, n);
            const size_t end = p.input.find('\n');
            if (end == std::string::npos) return;
            const size_t tab = p.input.find('\t');
            if (tab > 0 && tab < end) {
                p.original = p.input.substr(0, tab);
                port_.cancel(p.deadline);
                p.deadline = 0;
                if (!port_.update(p.socket, 0)) return close_debug(token);
                const auto request = token + p.input.substr(tab, end - tab);
                p.input.clear();
                handle_line(request); // A synchronous reply may already have erased this peer.
                return;
            }
        }
    } else if ((events & EPOLLOUT) && !p.output.empty()) {
        const auto n = send(p.fd, p.output.data() + p.sent, p.output.size() - p.sent, MSG_NOSIGNAL);
        if (n > 0) p.sent += n;
        if ((n < 0 && (errno == EAGAIN || errno == EINTR)) || (n > 0 && p.sent < p.output.size())) {
            if (!p.deadline) {
                if (!port_.update(p.socket, EPOLLOUT)) return close_debug(token);
                p.deadline = port_.at(port_.now() + 5000, [this, token] { close_debug(token); });
            }
            return;
        }
    }
    close_debug(token);
}

int line_server_send(const std::string& path, const std::vector<std::string>& request) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path || request.empty()) return 2;
    memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
        fprintf(stderr, "connect %s: %s\n", path.c_str(), strerror(errno));
        return 1;
    }
    std::string line = "d\t" + request[0];
    for (size_t i = 1; i < request.size(); ++i) line += "\t" + escape_line(request[i]);
    line += "\n";
    if (write(fd, line.data(), line.size()) != (ssize_t)line.size()) return 1;
    std::string reply;
    char buf[65536];
    for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;) reply.append(buf, (size_t)n);
    close(fd);
    // Events stay on stdout even while a debug request is outstanding.
    bool ok = false;
    for (const auto& l : split_lines(reply)) {
        const auto f = split_fields(l, '\t');
        if (f.size() >= 2 && f[0] == "d") {
            ok = f[1] == "ok";
            printf("%s%s", f.size() > 2 ? unescape_line(f[2]).c_str() : "", ok ? "" : "\n");
        }
    }
    return ok ? 0 : 1;
}

int LineServer::run() {
    signal(SIGPIPE, SIG_IGN);
    if (fcntl(out_fd_, F_SETFL, fcntl(out_fd_, F_GETFL) | O_NONBLOCK) < 0) return 1;
    emit("ready", {"1"});
    char buf[65536];
    std::vector<pollfd> fds;
    while (!quit_) {
        fds = {{in_fd_, POLLIN, 0}, {debug_fd_, POLLIN, 0}, {output_.empty() ? -1 : out_fd_, POLLOUT, 0}};
        const int timeout = prepare_wait(fds);
        const int pr = port_.wait(fds, timeout);
        if (pr < 0 && errno != EINTR) break;
        if (pr < 0) { tick(); continue; }
        if (fds[2].revents) drain_out();
        if (fds[1].revents & POLLIN) accept_debug();
        if (fds[0].revents) {
            const ssize_t n = read(in_fd_, buf, sizeof(buf));
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                quit_ = true;
            } else if (n > 0) {
                inbox_.append(buf, (size_t)n);
                size_t start = 0, nl;
                while (!quit_ && (nl = inbox_.find('\n', start)) != std::string::npos) {
                    std::string line = inbox_.substr(start, nl - start);
                    start = nl + 1;
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (!line.empty() && line.front() != '#') handle_line(line);
                }
                inbox_.erase(0, start);
                if (inbox_.size() > (1u << 20)) quit_ = true;
            }
        }
        tick();
    }
    shutdown();
    drain_out();
    for (auto& entry : peers_) close(entry.second.fd);
    if (debug_fd_ >= 0) close(debug_fd_);
    return 0;
}

} // namespace vine
