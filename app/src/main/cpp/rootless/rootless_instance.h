#pragma once

#include "rootless_prep.h"

#include <cstdint>
#include <poll.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <sys/types.h>

namespace vine::rootless {

struct InstanceConfig {
    std::string id;
    std::string run;           // opaque generation echoed on every lifecycle completion
    std::string path;            // the instance dir
    std::string lib_dir;         // libtawcroot.so, libbinderd.so, libvine_wl.so, ...
    int width = 720;
    int height = 1440;
    int dpi = 320;
    int refresh_hz = 60;         // the guest display's frame rate
    int ram_mb = 0;              // vine_lmkd's budget for the guest's apps, 0: none
    int boot_timeout_s = 900;    // first boots compile every app
    bool host_has_32bit = false;
    bool gpu = false;            // graphics=gfxstream: vine_kumquat on the host GPU
};

struct ExecJob {
    pid_t pid = -1;
    int fd = -1;
    int64_t deadline = 0;
    void cancel();
    bool drain();

    int exit_code = -1;          // -1 when killed on timeout or not started
    bool timed_out = false;
    std::string output;          // stdout and stderr together
    std::string error;           // why it could not start
};

// One rootless guest: rootfs preparation in a child process, then binderd,
// vine_wl and vine_pulse, then tawcroot --init under a keeper process
// that is the subreaper of every guest process (zygotes outlive init), so
// stopping the instance kills exactly its own processes.
class Instance {
public:
    enum class State { Stopped, Booting, Running, Error, Paused };

    explicit Instance(InstanceConfig cfg);
    ~Instance();
    Instance(const Instance&) = delete;
    Instance& operator=(const Instance&) = delete;

    bool start(std::string* error);
    // Advances the boot and notices exits; never blocks
    void poll();
    bool record_exit(pid_t pid, int status);
    void stop();
    bool stopping() const { return phase_ == Phase::Stopping; }
    int prepare_wait(std::vector<pollfd>& fds) const;
    bool pause();
    bool resume();

    State state() const { return state_; }
    bool active() const { return state_ == State::Booting || state_ == State::Running || state_ == State::Paused; }
    const std::string& error() const { return error_; }
    bool booted() const { return booted_; }
    pid_t init_pid() const { return init_pid_; }
    const InstanceConfig& config() const { return cfg_; }
    const Layout& layout() const { return layout_; }

    // Runs a command in the guest as root, through the guest's sh and PATH
    ExecJob submit(const std::vector<std::string>& argv, int timeout_ms) const;
    // The same without waiting; its output is dropped
    void exec_detached(const std::vector<std::string>& argv);
    // One input line for vine_wl (input_lines.h)
    bool send_input(const std::string& line);
    std::string diagnostics() const;

private:
    enum class Phase { Idle, Preparing, WaitBinderd, Booting, Up, Stopping };

    bool exited(pid_t pid, int* code);
    std::unordered_map<pid_t, int> reaped_;
    void fail(const std::string& why);
    void begin_stop();
    void finish_stop();
    void flush_input();
    void close_watchers();
    bool launch_services(std::string* error);
    bool launch_init(std::string* error);
    std::vector<std::string> exec_argv(const std::vector<std::string>& argv) const;
    std::vector<std::string> guest_env() const;

    InstanceConfig cfg_;
    Layout layout_;
    State state_ = State::Stopped;
    const char* dma_heap_ = nullptr;  // validated host device, static lifetime
    Phase phase_ = Phase::Idle;
    std::string error_;
    bool booted_ = false;
    int input_peers_[2] = {-1, -1};
    int64_t phase_since_ms_ = 0;
    pid_t prep_pid_ = -1, binderd_pid_ = -1, wl_pid_ = -1, pulse_pid_ = -1, kumquat_pid_ = -1, keeper_pid_ = -1, init_pid_ = -1;
    std::vector<pid_t> detached_;
    int input_fd_ = -1;
    int watch_fd_ = -1, report_fd_ = -1;
    int64_t stop_deadline_ = 0;
    bool services_stopping_ = false;
    std::string pending_input_;
};

pid_t submit_removal(const std::string& path);
const char* state_name(Instance::State s);

} // namespace vine::rootless
