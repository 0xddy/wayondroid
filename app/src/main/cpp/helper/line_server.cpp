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
        for (auto& p : peers_) {
            if (p.token != id) continue;
            p.output = p.original + body + "\n";
            p.deadline = monotonic_ms() + 5000;
            serve_debug(p, POLLOUT);
            break;
        }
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
void LineServer::serve_debug(Peer& p, short events) {
    if (p.fd < 0) return;
    if ((events & POLLIN) && p.original.empty()) {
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
                p.deadline = -1;
                handle_line(p.token + p.input.substr(tab, end - tab));
                p.input.clear();
                return;
            }
        }
    } else if ((events & POLLOUT) && !p.output.empty()) {
        const auto n = send(p.fd, p.output.data() + p.sent, p.output.size() - p.sent, MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n > 0 && (p.sent += n) != p.output.size()) return;
    } else if (!events && (p.deadline < 0 || monotonic_ms() < p.deadline)) {
        return;
    }
    close(p.fd);
    p.fd = -1;
    if (p.output.empty()) disconnected(p.token);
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
        const auto now = monotonic_ms();
        int wait = -1;
        for (auto& p : peers_) {
            const short events = p.original.empty() ? POLLIN : p.output.empty() ? 0 : POLLOUT;
            fds.push_back({p.fd, events, 0});
            if (p.deadline < 0) continue;
            int left = (int)std::max<int64_t>(0, p.deadline - now);
            if (wait < 0 || left < wait) wait = left;
        }
        const int next = prepare_wait(fds);
        if (wait < 0 || (next >= 0 && next < wait)) wait = next;
        const int pr = poll(fds.data(), fds.size(), wait);
        if (pr < 0 && errno != EINTR) break;
        if (pr < 0) { tick(); continue; }
        if (fds[2].revents) drain_out();
        for (size_t i = peers_.size(); i-- > 0;) {
            serve_debug(peers_[i], fds[3 + i].revents);
            if (peers_[i].fd < 0) peers_.erase(peers_.begin() + i);
        }
        if (fds[1].revents & POLLIN) {
            int c = accept4(debug_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (c >= 0) {
                if (peers_.size() >= 32) close(c);
                else peers_.push_back({c, monotonic_ms() + 2000, "#" + std::to_string(++serial_), {}, {}, {}});
            }
        }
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
    for (auto& p : peers_) if (p.fd >= 0) close(p.fd);
    if (debug_fd_ >= 0) close(debug_fd_);
    return 0;
}

} // namespace vine
