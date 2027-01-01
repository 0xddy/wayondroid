#pragma once

#include <cstdint>
#include "../utils/completion_port.h"
#include <string>
#include <deque>
#include <unordered_map>
#include <vector>

namespace vine {

// The helper protocol's transport: tab separated request lines on in_fd
// ("id cmd args..."), replies ("id ok|err payload") and events
// ("* name fields...") on out_fd. See HelperProtocol.kt.
class LineServer {
public:
    LineServer(int in_fd, int out_fd) : in_fd_(in_fd), out_fd_(out_fd) {}
    virtual ~LineServer() = default;

    // Serves requests until stdin closes or "quit" arrives, then calls shutdown()
    int run();

    // Also takes requests on a unix socket (debug builds: adb run-as can
    // drive the engine as the app). Replies go back on that connection.
    bool listen_debug(const std::string& path, std::string* error);

protected:
    CompletionPort port_;
    virtual void dispatch(const std::string& id, const std::string& cmd, const std::vector<std::string>& args) = 0;
    // Return the next deadline (-1 to sleep until a descriptor is ready).
    virtual int prepare_wait(std::vector<pollfd>&) { return 200; }
    virtual void disconnected(const std::string&) {}
    virtual void tick() {}
    virtual void shutdown() {}

    void reply(const std::string& id, bool ok, const std::string& payload);
    void emit(const std::string& event, const std::vector<std::string>& fields);
    void request_quit() { quit_ = true; }

private:
    void handle_line(const std::string& line);
    void write_out(const std::string& line);
    struct Peer {
        int fd;
        CompletionPort::Key socket = 0, deadline = 0;
        std::string original, input, output;
        size_t sent = 0;
    };
    void accept_debug();
    void close_debug(const std::string& token);
    void serve_debug(const std::string& token, uint32_t events);
    void drain_out();
    std::unordered_map<std::string, Peer> peers_;
    uint64_t serial_ = 0;
    std::deque<std::string> output_;
    size_t offset_ = 0, queued_ = 0;

    int in_fd_;
    int out_fd_;
    std::string inbox_;
    bool quit_ = false;
    int debug_fd_ = -1;
};

// Sends one request line to a server's debug socket and prints the reply
int line_server_send(const std::string& path, const std::vector<std::string>& request);

} // namespace vine
