#include "rootless_instance.h"
#include "rootless_apex.h"
#include "../utils/vine_utils.h"
#include "../display/vinefb.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#ifdef __ANDROID__
#include "ion_system.h"
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace vine::rootless {

namespace {

const char* const kStateNames[] = {"stopped", "booting", "running", "error", "paused"};
const int64_t kBinderdStartMs = 10000;
constexpr char kSystemHeap[] = "/dev/dma_heap/system";

#ifdef __ANDROID__
int allocate_system_buffer(int heap, bool ion, size_t size) {
    if (ion) {
        tawc_ion_heap heaps[TAWC_ION_MAX_HEAPS]{};
        tawc_ion_query query{TAWC_ION_MAX_HEAPS, 0, reinterpret_cast<uintptr_t>(heaps), {}};
        if (ioctl(heap, TAWC_ION_QUERY, &query)) return -1;
        const uint32_t mask = tawc_ion_system_mask(heaps, query.count);
        if (!mask) return -1;
        tawc_ion_allocation request{size, mask, TAWC_ION_CACHED, 0, 0};
        if (ioctl(heap, TAWC_ION_ALLOC, &request)) return -1;
        return static_cast<int>(request.fd);
    }
    dma_heap_allocation_data request{};
    request.len = size;
    request.fd_flags = O_RDWR | O_CLOEXEC;
    if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC, &request)) return -1;
    return static_cast<int>(request.fd);
}

// Test in the helper's own SELinux domain. A visible character device alone
// says nothing about allocation, DMA-BUF synchronization or CPU access.
bool can_allocate_dma_buf(const char* path, bool ion) {
    const int heap = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (heap < 0) return false;
    const size_t size = getpagesize();
    const int fd = allocate_system_buffer(heap, ion, size);
    close(heap);
    if (fd < 0) return false;
    void* data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    bool ok = false;
    if (data != MAP_FAILED) {
        dma_buf_sync sync{DMA_BUF_SYNC_RW | DMA_BUF_SYNC_START};
        if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0) {
            auto* bytes = static_cast<volatile unsigned char*>(data);
            bytes[size - 1] = 0x5a;
            const bool matches = bytes[size - 1] == 0x5a;
            sync.flags = DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END;
            ok = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0 && matches;
        }
        munmap(data, size);
    }
    close(fd);
    return ok;
}
#endif

const char* system_heap_device() {
#ifdef __ANDROID__
    if (can_allocate_dma_buf(kSystemHeap, false)) return kSystemHeap;
    if (can_allocate_dma_buf("/dev/ion", true)) return "/dev/ion";
#endif
    return nullptr;
}

// Android's default PATH (init sets it, init.environ.rc does not)
const char* const kGuestPath =
    "/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:/system_ext/bin:/system/bin:/system/xbin:"
    "/odm/bin:/vendor/bin:/vendor/xbin";

std::vector<char*> cstrings(const std::vector<std::string>& v) {
    std::vector<char*> out;
    for (const auto& s : v) out.push_back(const_cast<char*>(s.c_str()));
    out.push_back(nullptr);
    return out;
}

// Every fd but 0-2 and `keep`, for a forked child that is not about to exec
// (and before exec too: the helper's pipes must not leak into guests)
void close_other_fds(int keep = -1) {
    signal(SIGCHLD, SIG_DFL); // the helper's wake fd is about to be closed
    std::vector<int> fds;
    if (DIR* d = opendir("/proc/self/fd")) {
        while (dirent* e = readdir(d)) {
            const int fd = atoi(e->d_name);
            if (fd > 2 && fd != keep && fd != dirfd(d)) fds.push_back(fd);
        }
        closedir(d);
    }
    for (int fd : fds) close(fd);
}

// stdin from /dev/null, stdout and stderr to `out_fd`
void redirect_stdio(int out_fd) {
    const int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null >= 0) dup2(null, 0);
    if (out_fd >= 0) {
        dup2(out_fd, 1);
        dup2(out_fd, 2);
    }
}

int open_log(const std::string& path, bool truncate) {
    return open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | (truncate ? O_TRUNC : 0), 0644);
}

// A host process of the instance: dies with the helper
pid_t spawn(const std::vector<std::string>& argv, const std::string& cwd, const std::string& log_path) {
    const int log = open_log(log_path, true);
    const pid_t pid = fork();
    if (pid != 0) {
        if (log >= 0) close(log);
        return pid;
    }
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    redirect_stdio(log);
    close_other_fds();
    if (chdir(cwd.c_str()) != 0) _exit(126);
    auto args = cstrings(argv);
    execve(args[0], args.data(), environ);
    fprintf(stderr, "exec %s: %s\n", args[0], strerror(errno));
    _exit(127);
}

pid_t parent_of(pid_t pid) {
    const auto stat = read_file_prefix("/proc/" + std::to_string(pid) + "/stat", 1024);
    if (!stat) return -1;
    const size_t close_paren = stat->rfind(')');
    if (close_paren == std::string::npos) return -1;
    int ppid = -1;
    char state = 0;
    return sscanf(stat->c_str() + close_paren + 1, " %c %d", &state, &ppid) == 2 ? ppid : -1;
}

std::vector<pid_t> all_pids() {
    std::vector<pid_t> pids;
    if (DIR* d = opendir("/proc")) {
        while (dirent* e = readdir(d)) {
            const pid_t p = atoi(e->d_name);
            if (p > 0) pids.push_back(p);
        }
        closedir(d);
    }
    return pids;
}

std::vector<pid_t> children_of(pid_t parent) {
    std::vector<pid_t> out;
    for (pid_t p : all_pids())
        if (parent_of(p) == parent) out.push_back(p);
    return out;
}

// Every process below `root` right now
std::vector<pid_t> descendants_of(pid_t root) {
    std::vector<std::pair<pid_t, pid_t>> links;
    for (pid_t p : all_pids()) links.emplace_back(p, parent_of(p));
    std::vector<pid_t> out, frontier{root};
    while (!frontier.empty()) {
        const pid_t parent = frontier.back();
        frontier.pop_back();
        for (const auto& [child, ppid] : links) {
            if (ppid == parent) {
                out.push_back(child);
                frontier.push_back(child);
            }
        }
    }
    return out;
}

// As a subreaper: kill every child until none is left (orphaned
// grandchildren become children as their parents die)
void kill_own_tree() {
    const int64_t deadline = monotonic_ms() + 5000;
    while (monotonic_ms() < deadline) {
        while (waitpid(-1, nullptr, WNOHANG) > 0) {
        }
        const auto kids = children_of(getpid());
        if (kids.empty()) {
            if (waitpid(-1, nullptr, WNOHANG) < 0 && errno == ECHILD) return;
        }
        for (pid_t k : kids) kill(k, SIGKILL);
        sigset_t children;
        sigemptyset(&children);
        sigaddset(&children, SIGCHLD);
        const timespec guard{0, 100000000};
        sigtimedwait(&children, nullptr, &guard);
    }
}

// A failed bootstrap can keep forking copies of init before exec. Distinguish
// those stuck children from real Android services and unrelated host apps.
bool init_storm(pid_t init) {
    int copies = 0;
    for (pid_t p : children_of(init)) {
        auto name = read_file_prefix("/proc/" + std::to_string(p) + "/comm", 32);
        if (name && *name == "init\n" && ++copies >= 12) return true;
    }
    return false;
}

// The keeper: subreaper for init and everything it starts. Exits with
// init's status (128 + signal when killed) after killing the rest, or
// with 0 after a SIGTERM.
[[noreturn]] void keeper_main(const std::vector<std::string>& argv, const std::vector<std::string>& env,
                              const std::string& cwd, int log, int report_fd) {
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    redirect_stdio(log);
    close_other_fds(report_fd);
    sigset_t set;
    sigemptyset(&set);
    for (int s : {SIGCHLD, SIGTERM, SIGINT, SIGHUP}) sigaddset(&set, s);
    sigprocmask(SIG_BLOCK, &set, nullptr);

    const pid_t init = fork();
    if (init == 0) {
        sigprocmask(SIG_UNBLOCK, &set, nullptr);
        close(report_fd);
        if (chdir(cwd.c_str()) != 0) _exit(126);
        auto args = cstrings(argv);
        auto envp = cstrings(env);
        execve(args[0], args.data(), envp.data());
        fprintf(stderr, "exec %s: %s\n", args[0], strerror(errno));
        _exit(127);
    }
    (void)!write(report_fd, &init, sizeof init);
    close(report_fd);
    if (init < 0) _exit(125);
    int64_t next_check = 0;
    bool suspect = false;
    bool booting = true;
    const timespec interval{0, 300000000};
    for (;;) {
        if (booting && monotonic_ms() >= next_check) {
            booting = !path_exists(cwd + "/../run/boot_completed");
            const bool storm = booting && init_storm(init);
            if (storm && suspect) {
                fprintf(stderr, "Stopping guest: repeated init forks without exec\n");
                kill_own_tree();
                _exit(124);
            }
            suspect = storm;
            next_check = monotonic_ms() + 300;
        }
        siginfo_t info{};
        if (sigtimedwait(&set, &info, booting ? &interval : nullptr) < 0) continue;
        if (info.si_signo != SIGCHLD) {
            kill_own_tree();
            _exit(0);
        }
        int st = 0;
        for (pid_t w; (w = waitpid(-1, &st, WNOHANG)) > 0;) {
            if (w != init) continue;
            const int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            fprintf(stderr, "--- init exited: %d\n", code);
            kill_own_tree();
            _exit(code);
        }
    }
}

// True once pid has exited (reaped), with its exit code
// The last `lines` lines of a file, NULs (kmsg records) as line breaks
std::string tail_file(const std::string& path, size_t lines, size_t max_bytes = 65536) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "";
    struct stat st{};
    fstat(fd, &st);
    const off_t from = st.st_size > (off_t)max_bytes ? st.st_size - (off_t)max_bytes : 0;
    std::string text(st.st_size - from, '\0');
    const ssize_t n = pread(fd, text.data(), text.size(), from);
    close(fd);
    text.resize(n > 0 ? (size_t)n : 0);
    std::replace(text.begin(), text.end(), '\0', '\n');
    auto all = split_lines(text);
    all.erase(std::remove(all.begin(), all.end(), std::string()), all.end());
    const size_t first = all.size() > lines ? all.size() - lines : 0;
    std::string out;
    for (size_t i = first; i < all.size(); ++i) out += all[i] + "\n";
    return out;
}

} // namespace

pid_t submit_removal(const std::string& path) {
    const pid_t child = fork();
    if (child == 0) {
        redirect_stdio(-1);
        close_other_fds();
        _exit(remove_recursive(path) ? 0 : 1);
    }
    return child;
}

// Only the helper consumes SIGCHLD. Save a service exit until its current
// lifecycle phase can consume it, even if multiple signals were coalesced.
bool Instance::record_exit(pid_t pid, int status) {
    for (pid_t owned : {prep_pid_, binderd_pid_, keeper_pid_, pulse_pid_, wl_pid_, kumquat_pid_}) {
        if (owned == pid) {
            reaped_[pid] = status;
            return true;
        }
    }
    auto it = std::find(detached_.begin(), detached_.end(), pid);
    if (it == detached_.end()) return false;
    detached_.erase(it);
    return true;
}

bool Instance::exited(pid_t pid, int* code) {
    auto it = reaped_.find(pid);
    if (it == reaped_.end()) return false;
    const int st = it->second;
    if (code) *code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    reaped_.erase(it);
    return true;
}

const char* state_name(Instance::State s) { return kStateNames[(int)s]; }

Instance::Instance(InstanceConfig cfg) : cfg_(std::move(cfg)), layout_(layout_for(cfg_.path)) {}

Instance::~Instance() {
    // The server normally drains all children before releasing this object.
    if (active() || stopping()) {
        sigset_t mask, old;
        sigemptyset(&mask);
        sigaddset(&mask, SIGCHLD);
        sigprocmask(SIG_BLOCK, &mask, &old);
        stop();
        while (stopping()) {
            const auto ms = std::max<int64_t>(0, stop_deadline_ - monotonic_ms());
            const timespec timeout{ms / 1000, (ms % 1000) * 1000000};
            sigtimedwait(&mask, nullptr, &timeout);
            finish_stop();
        }
        sigprocmask(SIG_SETMASK, &old, nullptr);
    }
}

bool Instance::start(std::string* error) {
    if (active()) {
        if (error) *error = "instance is already running";
        return false;
    }
    for (const char* tool : {"libtawcroot.so", "libbinderd.so", "libvine_wl.so", "libvine_pulse.so", "libvine_lmkd.so"}) {
        if (!is_regular_file(cfg_.lib_dir + "/" + tool)) {
            if (error) *error = std::string("this build has no ") + tool;
            return false;
        }
    }
    for (const char* tool : {"libvine_kumquat.so", "libgfxstream_backend.so", "libvine_vk_gfxstream.so",
                             "libvine_egl_gfxstream.so", "libvine_glesv1_gfxstream.so",
                             "libvine_glesv2_gfxstream.so"}) {
        if (cfg_.gpu && !is_regular_file(cfg_.lib_dir + "/" + tool)) {
            if (error) *error = "this build has no GPU acceleration";
            return false;
        }
    }
    if (!mkdirs(layout_.logs)) {
        if (error) *error = "could not create " + layout_.logs;
        return false;
    }
    error_.clear();
    booted_ = false;
    const std::string log_path = layout_.logs + "/prepare.log";
    const int log = open_log(log_path, true);
    dma_heap_ = system_heap_device();
    prep_pid_ = fork();
    if (prep_pid_ == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        redirect_stdio(log);
        close_other_fds();
        PrepOptions o;
        o.lib_dir = cfg_.lib_dir;
        o.dpi = cfg_.dpi;
        o.host_has_32bit = cfg_.host_has_32bit;
        o.gpu = cfg_.gpu;
        o.dma_heap = dma_heap_ != nullptr;
        fprintf(stderr, "Host DMA-BUF system heap: %s\n", dma_heap_ ? dma_heap_ : "unavailable");
        o.ram_mb = cfg_.ram_mb;
        std::string why;
        const bool ok = extract_rootfs(layout_, &why) && prepare_rootfs(layout_, o, &why);
        if (!ok) fprintf(stderr, "%s\n", why.c_str());
        _exit(ok ? 0 : 1);
    }
    if (log >= 0) close(log);
    if (prep_pid_ < 0) {
        if (error) *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    state_ = State::Booting;
    phase_ = Phase::Preparing;
    phase_since_ms_ = monotonic_ms();
    return true;
}

bool Instance::launch_services(std::string* error) {
    const std::string lib = cfg_.lib_dir + "/";
    const std::string& W = layout_.work;
    // Paths relative to W: the app data dir leaves no room in sun_path
    binderd_pid_ = spawn({lib + "libbinderd.so", "binderfs"}, W, layout_.logs + "/binderd.log");
    wl_pid_ = spawn({lib + "libvine_wl.so", "--socket", "run/wayland-0", "--vinefb", layout_.vinefb, "--create",
                     std::to_string(cfg_.width) + "x" + std::to_string(cfg_.height), "--input", "input",
                     "--refresh", std::to_string(std::clamp(cfg_.refresh_hz, 1, 240))},
                    W, layout_.logs + "/vine_wl.log");
    pulse_pid_ = spawn({lib + "libvine_pulse.so", "--socket", "run/pulse/native"}, W, layout_.logs + "/vine_pulse.log");
    // The guest's GPU and gralloc service, its sockets in /run/user/1000
    if (cfg_.gpu) {
        kumquat_pid_ = spawn({lib + "libvine_kumquat.so", "kumquat-gpu-0", "vine-gralloc",
                              vine::display::gpu_ahb_socket(layout_.vinefb)}, layout_.run,
                             layout_.logs + "/vine_kumquat.log");
    }
    if (binderd_pid_ < 0 || wl_pid_ < 0 || pulse_pid_ < 0 || (cfg_.gpu && kumquat_pid_ < 0)) {
        if (error) *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    return true;
}

static std::vector<std::string> binds(const Layout& l, const char* dma_heap, bool launching_init = false) {
    std::vector<std::string> out;
    for (const auto& b : std::vector<std::string>{
             l.binderfs + ":/dev/binderfs", l.data + ":/data", "/proc:/proc", "/sys:/sys", "/dev/null:/dev/null",
             "/dev/zero:/dev/zero", "/dev/random:/dev/random", "/dev/urandom:/dev/urandom", "/dev/ptmx:/dev/ptmx",
             "/dev/pts:/dev/pts", l.run + ":/run/user/1000", l.run + "/bpf/pins:/sys/fs/bpf"}) {
        out.push_back("-b");
        out.push_back(b);
    }
    if (dma_heap) {
        out.push_back("-b");
        out.push_back(std::string(dma_heap) + ":" + kSystemHeap + ":ro");
    }
    if (is_regular_file(l.rootfs + "/system/etc/init/init.waydroid.rc")) {
        // A debug host can supply read-only snapshots when app SELinux
        // prevents libvintf from querying these two kernel files directly.
        if (const auto info = kernel_info_dir(l); !info.empty()) {
            for (const std::string path : {"/sys/fs/selinux/policyvers", "/proc/config.gz"}) {
                const auto src = info + path.substr(path.rfind('/') + 1);
                if (is_regular_file(src) && access(path.c_str(), R_OK) != 0) {
                    out.push_back("-b");
                    out.push_back(src + ":" + path + ":ro");
                }
            }
        }
    }
    // Android 16 puts tmpfs over /apex before starting apexd. Keep a
    // separate read-only path to the prepared modules in both namespaces.
    if (has_packaged_apex(l.rootfs)) {
        // Extracted system APKs belong to the host app uid. Publish the
        // actual partitions read-only so ART can enforce immutable code.
        for (const std::string part : {"/system", "/vendor"}) {
            if (!is_directory(l.rootfs + part)) continue;
            out.push_back("-b");
            out.push_back(l.rootfs + part + ":" + part + ":ro");
        }
        out.push_back("-b");
        out.push_back(l.rootfs + (launching_init ? "/apex:/factory-apex:ro" : "/apex:/apex:ro"));
    }
    // Guest ELF segments are mapped by tawcroot. They do not participate in
    // the host kernel's optional file-backed VMA padding protocol.
    if (sysconf(_SC_PAGESIZE) == 4096) {
        out.push_back("-b");
        out.push_back(l.run + "/pgsize_migration:/sys/kernel/mm/pgsize_migration/enabled:ro");
    }
    return out;
}

std::vector<std::string> Instance::guest_env() const {
    std::vector<std::string> env;
    bool has_path = false;
    for (const auto& [k, v] : parse_environ_rc(read_file(layout_.rootfs + "/init.environ.rc").value_or(""))) {
        env.push_back(k + "=" + v);
        has_path = has_path || k == "PATH";
    }
    if (!has_path) env.push_back(std::string("PATH=") + kGuestPath);
    return env;
}

bool Instance::launch_init(std::string* error) {
    std::vector<std::string> argv = {cfg_.lib_dir + "/libtawcroot.so", "-r", layout_.rootfs, "--init", "--all-caps", "--fake-net", "--cgroup", "--owners"};
    for (const auto& b : binds(layout_, dma_heap_, true)) argv.push_back(b);
    for (const char* a : {"--", "/system/bin/init", "second_stage"}) argv.push_back(a);
    const auto env = guest_env();

    int report[2];
    if (pipe2(report, O_CLOEXEC | O_NONBLOCK) != 0) {
        if (error) *error = std::string("pipe: ") + strerror(errno);
        return false;
    }
    const int log = open_log(layout_.logs + "/init.log", true);
    keeper_pid_ = fork();
    if (keeper_pid_ == 0) {
        close(report[0]);
        keeper_main(argv, env, layout_.rootfs, log, report[1]); // init (and every service it forks) starts at the guest's /
    }
    close(report[1]);
    if (log >= 0) close(log);
    if (keeper_pid_ < 0) {
        close(report[0]);
        if (error) *error = std::string("fork: ") + strerror(errno);
        return false;
    }
    report_fd_ = report[0];
    return true;
}

int Instance::prepare_wait(std::vector<pollfd>& fds) const {
    if (report_fd_ >= 0) fds.push_back({report_fd_, POLLIN, 0});
    if (watch_fd_ >= 0) fds.push_back({watch_fd_, POLLIN, 0});
    if (input_fd_ >= 0 && !pending_input_.empty()) fds.push_back({input_fd_, POLLOUT, 0});
    int64_t deadline;
    if (stopping()) deadline = stop_deadline_;
    else if (phase_ == Phase::WaitBinderd) deadline = phase_since_ms_ + kBinderdStartMs;
    else if (phase_ == Phase::Booting) deadline = phase_since_ms_ + int64_t(cfg_.boot_timeout_s) * 1000;
    else return -1;
    const auto left = std::clamp<int64_t>(deadline - monotonic_ms(), 0, INT32_MAX);
    return !stopping() && watch_fd_ < 0 ? std::min<int64_t>(left, 200) : left;
}

void Instance::close_watchers() {
    if (watch_fd_ >= 0) close(watch_fd_);
    watch_fd_ = -1;
}

void Instance::poll() {
    if (stopping()) return finish_stop();
    if (report_fd_ >= 0) {
        pid_t init;
        auto n = read(report_fd_, &init, sizeof init);
        if (n == (ssize_t)sizeof init) init_pid_ = init;
        if (n >= 0 || (errno != EAGAIN && errno != EINTR)) {
            close(report_fd_);
            report_fd_ = -1;
        }
    }
    if (watch_fd_ >= 0) {
        alignas(inotify_event) char buf[4096];
        while (read(watch_fd_, buf, sizeof buf) > 0) {}
    }
    flush_input();
    if (!active()) return;
    int code = 0;
    std::string why;
    switch (phase_) {
    case Phase::Preparing:
        if (!exited(prep_pid_, &code)) return;
        prep_pid_ = -1;
        if (code != 0) {
            const std::string msg = tail_file(layout_.logs + "/prepare.log", 1);
            return fail("Preparing the rootfs failed: " + (msg.empty() ? "exit " + std::to_string(code) : msg.substr(0, msg.size() - 1)));
        }
        // Arm before starting writers. Always check file state after arming.
        watch_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        for (const auto& dir : {layout_.binderfs, layout_.run, layout_.rootfs + "/dev/input"}) {
            if (watch_fd_ < 0 || inotify_add_watch(watch_fd_, dir.c_str(), IN_CREATE | IN_MOVED_TO) < 0) {
                close_watchers();
                break;
            }
        }
        if (!launch_services(&why)) return fail(why);
        phase_ = Phase::WaitBinderd;
        phase_since_ms_ = monotonic_ms();
        return;
    case Phase::WaitBinderd:
        if (exited(binderd_pid_, &code)) {
            binderd_pid_ = -1;
            return fail("binderd exited (" + std::to_string(code) + ")");
        }
        if (!path_exists(layout_.binderfs + "/ready")) {
            if (monotonic_ms() - phase_since_ms_ >= kBinderdStartMs) fail("binderd did not start");
            return;
        }
        if (!launch_init(&why)) return fail(why);
        phase_ = Phase::Booting;
        phase_since_ms_ = monotonic_ms();
        return;
    case Phase::Booting:
    case Phase::Up:
        break;
    case Phase::Stopping:
    case Phase::Idle:
        return;
    }
    if (exited(keeper_pid_, &code)) {
        keeper_pid_ = -1;
        if (code == 124) return fail("Android init repeatedly forked without starting services; stopped this guest");
        return fail("Android stopped (init exited with " + std::to_string(code) + ")");
    }
    if (exited(binderd_pid_, &code)) {
        binderd_pid_ = -1;
        return fail("binderd exited (" + std::to_string(code) + ")");
    }
    if (exited(wl_pid_, &code)) {
        wl_pid_ = -1;
        return fail("The display server exited (" + std::to_string(code) + ")");
    }
    if (exited(kumquat_pid_, &code)) {
        kumquat_pid_ = -1;
        return fail("The GPU server exited (" + std::to_string(code) + ")");
    }
    if (exited(pulse_pid_, nullptr)) pulse_pid_ = -1; // the guest goes on without sound
    if (phase_ == Phase::Booting) {
        // Waydroid's composer creates input FIFOs before Android's input
        // services run. Keep a peer present during startup without consuming
        // any events, so a blocking open cannot stall init's service queue.
        const char* names[] = {"wl_keyboard_events", "wl_touch_events"};
        for (size_t i = 0; i < 2; ++i) {
            if (input_peers_[i] >= 0) continue;
            const auto path = layout_.rootfs + "/dev/input/" + names[i];
            struct stat st{};
            if (!lstat(path.c_str(), &st) && S_ISFIFO(st.st_mode))
                input_peers_[i] = open(path.c_str(), O_RDWR | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
        }
        if (path_exists(layout_.run + "/boot_completed")) {
            close_watchers();
            booted_ = true;
            phase_ = Phase::Up;
            if (state_ == State::Booting) state_ = State::Running;
        } else if (monotonic_ms() - phase_since_ms_ >= (int64_t)cfg_.boot_timeout_s * 1000) {
            fail("Android did not finish booting in " + std::to_string(cfg_.boot_timeout_s) + " s");
        }
    }
}

void Instance::fail(const std::string& why) {
    error_ = why;
    begin_stop();
}

void Instance::begin_stop() {
    if (stopping()) return;
    close_watchers();
    if (report_fd_ >= 0) close(report_fd_);
    report_fd_ = -1;
    for (int& fd : input_peers_) {
        if (fd >= 0) close(fd);
        fd = -1;
    }
    if (input_fd_ >= 0) close(input_fd_);
    input_fd_ = -1;
    pending_input_.clear();
    if (state_ == State::Paused) resume();
    phase_ = Phase::Stopping;
    if (prep_pid_ > 0 && !reaped_.count(prep_pid_)) kill(prep_pid_, SIGKILL);
    if (keeper_pid_ > 0 && !reaped_.count(keeper_pid_)) kill(keeper_pid_, SIGTERM);
    for (auto p : detached_) kill(p, SIGKILL);
    services_stopping_ = false;
    stop_deadline_ = monotonic_ms() + 8000;
    finish_stop();
}

void Instance::finish_stop() {
    const auto now = monotonic_ms();
    auto done = [&](pid_t& pid) {
        if (pid <= 0) return true;
        const auto w = reaped_.erase(pid) ? pid : waitpid(pid, nullptr, WNOHANG);
        if (w == pid || (w < 0 && errno == ECHILD)) {
            pid = -1;
            return true;
        }
        if (now >= stop_deadline_) kill(pid, SIGKILL);
        return false;
    };
    bool waiting = !done(prep_pid_);
    waiting |= !done(keeper_pid_);
    for (auto& p : detached_) waiting |= !done(p);
    if (!waiting) {
        // Services must outlive init, but can exit concurrently after it.
        if (!services_stopping_) {
            for (pid_t p : {binderd_pid_, kumquat_pid_, wl_pid_, pulse_pid_})
                if (p > 0 && !reaped_.count(p)) kill(p, SIGTERM);
            services_stopping_ = true;
            stop_deadline_ = now + 2000;
        }
        for (auto p : {&binderd_pid_, &kumquat_pid_, &wl_pid_, &pulse_pid_}) waiting |= !done(*p);
    }
    if (waiting) {
        if (now >= stop_deadline_) stop_deadline_ = now + 1000;
        return;
    }
    detached_.clear();
    init_pid_ = -1;
    phase_ = Phase::Idle;
    state_ = error_.empty() ? State::Stopped : State::Error;
}

void Instance::stop() {
    error_.clear();
    begin_stop();
}

bool Instance::pause() {
    if (stopping() || state_ != State::Running || keeper_pid_ <= 0) return false;
    // Twice: a process forked during the first pass is caught by the second
    for (int pass = 0; pass < 2; ++pass)
        for (pid_t p : descendants_of(keeper_pid_)) kill(p, SIGSTOP);
    state_ = State::Paused;
    return true;
}

bool Instance::resume() {
    if (state_ != State::Paused) return false;
    if (keeper_pid_ > 0)
        for (pid_t p : descendants_of(keeper_pid_)) kill(p, SIGCONT);
    state_ = State::Running;
    return true;
}

std::vector<std::string> Instance::exec_argv(const std::vector<std::string>& argv) const {
    std::vector<std::string> out = {cfg_.lib_dir + "/libtawcroot.so", "-r", layout_.rootfs, "--owners"};
    for (const auto& b : binds(layout_, dma_heap_)) out.push_back(b);
    for (const char* a : {"--", "/system/bin/sh", "-c", "exec \"$@\"", "sh"}) out.push_back(a);
    out.insert(out.end(), argv.begin(), argv.end());
    return out;
}

ExecJob Instance::submit(const std::vector<std::string>& argv, int timeout_ms) const {
    ExecJob r;
    if (phase_ != Phase::Booting && phase_ != Phase::Up) {
        r.error = "instance is not running";
        return r;
    }
    const auto args = exec_argv(argv);
    const auto env = guest_env();
    int out[2];
    if (pipe2(out, O_CLOEXEC) != 0) {
        r.error = std::string("pipe: ") + strerror(errno);
        return r;
    }
    const pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        redirect_stdio(out[1]);
        close_other_fds();
        if (chdir(layout_.rootfs.c_str()) != 0) _exit(126);
        auto a = cstrings(args);
        auto e = cstrings(env);
        execve(a[0], a.data(), e.data());
        _exit(127);
    }
    close(out[1]);
    if (pid < 0) {
        close(out[0]);
        r.error = std::string("fork: ") + strerror(errno);
        return r;
    }
    r.pid = pid;
    r.fd = out[0];
    r.deadline = monotonic_ms() + timeout_ms;
    if (fcntl(r.fd, F_SETFL, O_NONBLOCK) < 0) {
        r.error = "cannot monitor guest output";
        r.cancel();
    }
    return r;
}

void ExecJob::cancel() {
    if (fd >= 0) close(fd);
    fd = -1;
    if (pid > 0) kill(pid, SIGKILL);
    deadline = -1;
}

bool ExecJob::drain() {
    // Leave the level-triggered watch armed when we hit the fairness limit.
    char buf[16384];
    for (int i = 0; i < 8; ++i) {
        const auto n = read(fd, buf, sizeof buf);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return false;
        if (n <= 0) return true;
        output.append(buf, std::min<size_t>(n, (1u << 20) - output.size()));
    }
    return false;
}

void Instance::exec_detached(const std::vector<std::string>& argv) {
    if (phase_ != Phase::Booting && phase_ != Phase::Up) return;
    const auto args = exec_argv(argv);
    const auto env = guest_env();
    const pid_t pid = fork();
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        redirect_stdio(-1);
        const int null = open("/dev/null", O_WRONLY);
        if (null >= 0) {
            dup2(null, 1);
            dup2(null, 2);
        }
        close_other_fds();
        if (chdir(layout_.rootfs.c_str()) != 0) _exit(126);
        auto a = cstrings(args);
        auto e = cstrings(env);
        execve(a[0], a.data(), e.data());
        _exit(127);
    }
    if (pid > 0) detached_.push_back(pid);
}

bool Instance::send_input(const std::string& line) {
    if (phase_ != Phase::Booting && phase_ != Phase::Up) return false;
    if (pending_input_.size() + line.size() > 65536) return false;
    pending_input_ += line + "\n";
    flush_input();
    return input_fd_ >= 0;
}

void Instance::flush_input() {
    if (pending_input_.empty()) return;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (input_fd_ < 0) {
            // Through a dir fd: the socket's full path does not fit in sun_path
            const int dir = open(layout_.work.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (dir < 0) { pending_input_.clear(); return; }
            sockaddr_un sa{};
            sa.sun_family = AF_UNIX;
            snprintf(sa.sun_path, sizeof sa.sun_path, "/proc/self/fd/%d/input", dir);
            const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            const bool ok = fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
            close(dir);
            if (!ok) {
                if (fd >= 0) close(fd);
                pending_input_.clear();
                return;
            }
            input_fd_ = fd;
        }
        const auto n = send(input_fd_, pending_input_.data(), pending_input_.size(), MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n > 0) {
            pending_input_.erase(0, n);
            return;
        }
        close(input_fd_);
        input_fd_ = -1;
    }
    pending_input_.clear();
}

std::string Instance::diagnostics() const {
    std::string out = std::string("Engine: rootless (tawcroot)\nState: ") + state_name(state_) + (booted_ ? ", booted" : "") + "\n";
    if (!error_.empty()) out += "Error: " + error_ + "\n";
    out += "Instance: " + layout_.work + "\n";
    const std::pair<const char*, size_t> logs[] = {
        {"prepare.log", 5}, {"init.log", 30}, {"binderd.log", 10}, {"vine_wl.log", 10}, {"vine_pulse.log", 5}, {"vine_kumquat.log", 10}};
    for (const auto& [name, lines] : logs) {
        const std::string t = tail_file(layout_.logs + "/" + name, lines);
        if (!t.empty()) out += std::string("\n--- ") + name + "\n" + t;
    }
    const std::string kmsg = tail_file(layout_.rootfs + "/dev/kmsg", 40);
    if (!kmsg.empty()) out += "\n--- kmsg\n" + kmsg;
    return out;
}

} // namespace vine::rootless
