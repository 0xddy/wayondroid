#pragma once

#include "line_server.h"
#include "../rootless/rootless_instance.h"

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace vine {

struct RootlessOptions {
    std::string base_dir;   // every instance path the app sends must be inside this directory
    std::string lib_dir;    // the app's native library dir: tawcroot, binderd, vine_wl, ...
};

// The rootless engine behind the helper protocol, run as the app's own
// uid (no su): Waydroid images under tawcroot (docs/rootless.md). Same
// commands as HelperServer; snapshots and icons are not supported yet.
class RootlessServer : public LineServer {
public:
    RootlessServer(int in_fd, int out_fd, RootlessOptions options);
    ~RootlessServer() override;

private:
    void dispatch(const std::string& id, const std::string& cmd, const std::vector<std::string>& args) override;
    int prepare_wait(std::vector<pollfd>& fds) override;
    void disconnected(const std::string& id) override;
    void tick() override;
    using Completion = std::function<void(const rootless::ExecJob&)>;
    struct Pending {
        std::string instance;
        rootless::ExecJob job;
        Completion complete;
        CompletionPort::Key pipe = 0, deadline = 0;
    };
    void submit(const std::string& id, rootless::Instance* in, const std::vector<std::string>& args,
                int timeout, Completion complete);
    void advance(const std::string& id);
    void retire(Pending& p);
    void reap_children();
    struct Removal { std::string id, path; };
    std::unordered_map<pid_t, Removal> removals_;
    std::unordered_map<pid_t, std::string> children_;
    bool removing(const std::string& path) const;
    void cancel_for(const std::string& name);
    std::unordered_map<std::string, Pending> jobs_;
    std::unordered_map<std::string, std::vector<std::string>> stops_;
    void shutdown() override;

    void cmd_start(const std::string& id, const std::vector<std::string>& args);
    void cmd_exec(const std::string& id, const std::vector<std::string>& args);
    void cmd_agent(const std::string& id, const std::vector<std::string>& args);
    void cmd_apps(const std::string& id, const std::vector<std::string>& args);
    void cmd_launch(const std::string& id, const std::vector<std::string>& args);
    void cmd_rmtree(const std::string& id, const std::vector<std::string>& args);

    rootless::Instance* find(const std::string& instance);
    rootless::Instance* running(const std::string& id, const std::vector<std::string>& args);
    bool path_allowed(const std::string& path) const;

    RootlessOptions options_;
    std::unordered_map<std::string, std::unique_ptr<rootless::Instance>> instances_;
    std::unordered_map<std::string, std::string> last_state_;
};

} // namespace vine
