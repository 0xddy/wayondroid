#include "display_bridge.h"
#include "../utils/vine_log.h"
#include "../utils/completion_port.h"
#include <utility>

#include <cstring>
#include <cerrno>
#include <cstdio>
#include <algorithm>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <ctime>
#include <dlfcn.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <sys/syscall.h>
#endif

namespace vine::display {

namespace {
constexpr int kWindowFormatRgba8888 = 1;
// Use the private per-instance Wayland input listener for a separate
// full-duplex frame subscription. A new server means a new vinefb inode.
int watch_listener(const std::string& path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) return -1;
    const auto dir = path.substr(0, slash) + "/../rootless";
    const int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (fd >= 0 && inotify_add_watch(fd, dir.c_str(), IN_MOVED_TO) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

int subscribe(const std::string& path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) return -1;
    const auto dir = path.substr(0, slash) + "/../rootless";
    const int base = ::open(dir.c_str(), O_DIRECTORY | O_CLOEXEC | O_RDONLY);
    if (base < 0) return -1;
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "/proc/self/fd/%d/input", base);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    const bool ok = fd >= 0 && connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0 &&
                    send(fd, "watch_fence\n", 12, MSG_NOSIGNAL) == 12;
    ::close(base);
    if (fd >= 0 && !ok) ::close(fd);
    return ok ? fd : -1;
}

// API 30, looked up at run time: minSdk is lower
using SetFrameRate = int32_t (*)(ANativeWindow*, float, int8_t);
SetFrameRate window_set_frame_rate() {
    static const SetFrameRate f = [] {
        void* lib = dlopen("libnativewindow.so", RTLD_NOW);
        return lib ? reinterpret_cast<SetFrameRate>(dlsym(lib, "ANativeWindow_setFrameRate")) : nullptr;
    }();
    return f;
}

#ifdef __ANDROID__
// API 31+ ADPF performance hint session, loaded dynamically so devices without
// ADPF HAL support (preferred update rate <= 0 or null session) cleanly no-op.
struct APerformanceHintManager;
struct APerformanceHintSession;

class DisplayHintSession {
public:
    void start(int refresh_hz) {
        const auto& api = load();
        if (!api.ready) return;
        mgr_ = api.get_manager();
        if (!mgr_) return;
        if (api.get_preferred_rate(mgr_) <= 0) {
            mgr_ = nullptr;
            return;
        }
        self_tid_ = static_cast<int32_t>(syscall(SYS_gettid));
        target_ns_ = frame_budget_ns(refresh_hz);
        tids_ = {self_tid_};
        session_ = api.create_session(mgr_, tids_.data(), tids_.size(), target_ns_);
        if (session_) {
            VINE_LOGI("ADPF display hint session active (tid=%d, target=%lld ns)",
                      self_tid_, static_cast<long long>(target_ns_));
        }
    }

    void update_rate(int refresh_hz) {
        if (!session_) return;
        const int64_t next_ns = frame_budget_ns(refresh_hz);
        if (next_ns == target_ns_) return;
        target_ns_ = next_ns;
        load().update_target(session_, target_ns_);
    }

    void on_frame_presented(int64_t now_ns) {
        if (!session_) return;
        // Refresh the same-UID GPU/render TID set every ~2 seconds so PowerHAL
        // boosts kumquat RenderThreads and the foreground game render thread.
        if (now_ns - last_tid_scan_ns_ >= 2000000000LL) {
            last_tid_scan_ns_ = now_ns;
            refresh_threads();
        }
        if (last_frame_ns_ > 0) {
            const int64_t delta_ns = now_ns - last_frame_ns_;
            // Skip idle gaps (>100 ms) so static screens don't distort PowerHAL.
            if (delta_ns >= 1000000LL && delta_ns <= 100000000LL) {
                const int64_t clamped = std::min<int64_t>(delta_ns, target_ns_ * 4LL);
                load().report_actual(session_, clamped);
            }
        }
        last_frame_ns_ = now_ns;
    }

    void close() {
        if (!session_) return;
        load().close_session(session_);
        session_ = nullptr;
        mgr_ = nullptr;
        tids_.clear();
        last_frame_ns_ = 0;
        last_tid_scan_ns_ = 0;
    }

    ~DisplayHintSession() { close(); }

private:
    struct Api {
        APerformanceHintManager* (*get_manager)() = nullptr;
        int64_t (*get_preferred_rate)(APerformanceHintManager*) = nullptr;
        APerformanceHintSession* (*create_session)(
            APerformanceHintManager*, const int32_t*, size_t, int64_t) = nullptr;
        int (*update_target)(APerformanceHintSession*, int64_t) = nullptr;
        int (*report_actual)(APerformanceHintSession*, int64_t) = nullptr;
        int (*set_threads)(APerformanceHintSession*, const int32_t*, size_t) = nullptr;
        void (*close_session)(APerformanceHintSession*) = nullptr;
        bool ready = false;
    };

    static const Api& load() {
        static const Api api = [] {
            Api a;
            void* lib = dlopen("libandroid.so", RTLD_NOW);
            if (!lib) return a;
            a.get_manager = reinterpret_cast<decltype(a.get_manager)>(
                dlsym(lib, "APerformanceHint_getManager"));
            a.get_preferred_rate = reinterpret_cast<decltype(a.get_preferred_rate)>(
                dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos"));
            a.create_session = reinterpret_cast<decltype(a.create_session)>(
                dlsym(lib, "APerformanceHint_createSession"));
            a.update_target = reinterpret_cast<decltype(a.update_target)>(
                dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
            a.report_actual = reinterpret_cast<decltype(a.report_actual)>(
                dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
            a.set_threads = reinterpret_cast<decltype(a.set_threads)>(
                dlsym(lib, "APerformanceHint_setThreads"));
            a.close_session = reinterpret_cast<decltype(a.close_session)>(
                dlsym(lib, "APerformanceHint_closeSession"));
            a.ready = a.get_manager && a.get_preferred_rate && a.create_session &&
                      a.update_target && a.report_actual && a.close_session;
            return a;
        }();
        return api;
    }

    static bool read_comm(const char* path, char* out, size_t cap) {
        const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        const ssize_t n = ::read(fd, out, cap - 1);
        ::close(fd);
        if (n <= 0) return false;
        out[n] = '\0';
        for (ssize_t i = n - 1; i >= 0 && (out[i] == '\n' || out[i] == '\r'); --i) out[i] = '\0';
        return true;
    }

    static bool is_hot_render_comm(const char* comm) {
        return std::strstr(comm, "SDLThread") != nullptr ||
               std::strstr(comm, "RenderThread") != nullptr ||
               std::strstr(comm, "UnityMain") != nullptr ||
               std::strstr(comm, "GameThread") != nullptr ||
               std::strstr(comm, "surfaceflinger") != nullptr ||
               std::strstr(comm, "composer@2.1") != nullptr;
    }

    void refresh_threads() {
        if (!session_ || !mgr_) return;
        std::vector<int32_t> next = {self_tid_};
        const uid_t my_uid = getuid();
        DIR* proc = opendir("/proc");
        if (proc) {
            while (const dirent* de = readdir(proc)) {
                if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
                char pbuf[96];
                snprintf(pbuf, sizeof pbuf, "/proc/%s", de->d_name);
                struct stat st{};
                if (stat(pbuf, &st) != 0 || st.st_uid != my_uid) continue;
                char pcomm[64]{};
                snprintf(pbuf, sizeof pbuf, "/proc/%s/comm", de->d_name);
                if (!read_comm(pbuf, pcomm, sizeof pcomm)) continue;
                const bool is_kumquat = std::strstr(pcomm, "vine_kumquat") != nullptr;
                const bool is_sf = std::strstr(pcomm, "surfaceflinger") != nullptr;
                const bool is_hwc = std::strstr(pcomm, "composer@2.1") != nullptr;
                if (is_sf || is_hwc) {
                    const int32_t pid = static_cast<int32_t>(atoi(de->d_name));
                    if (pid > 0 && next.size() < 10) next.push_back(pid);
                }
                snprintf(pbuf, sizeof pbuf, "/proc/%s/task", de->d_name);
                DIR* tasks = opendir(pbuf);
                if (!tasks) continue;
                while (const dirent* te = readdir(tasks)) {
                    if (te->d_name[0] < '0' || te->d_name[0] > '9') continue;
                    const int32_t tid = static_cast<int32_t>(atoi(te->d_name));
                    if (tid <= 0 || tid == self_tid_) continue;
                    char tcomm[64]{};
                    char tpath[128];
                    snprintf(tpath, sizeof tpath, "/proc/%s/task/%s/comm", de->d_name, te->d_name);
                    if (!read_comm(tpath, tcomm, sizeof tcomm)) continue;
                    if ((is_kumquat && std::strstr(tcomm, "RenderThread") != nullptr) ||
                        is_hot_render_comm(tcomm)) {
                        next.push_back(tid);
                        if (next.size() >= 10) break;
                    }
                }
                closedir(tasks);
                if (next.size() >= 10) break;
            }
            closedir(proc);
        }
        std::sort(next.begin(), next.end());
        next.erase(std::unique(next.begin(), next.end()), next.end());
        if (next == tids_) return;
        const auto& api = load();
        if (api.set_threads && api.set_threads(session_, next.data(), next.size()) == 0) {
            tids_ = std::move(next);
        } else if (APerformanceHintSession* fresh =
                       api.create_session(mgr_, next.data(), next.size(), target_ns_)) {
            api.close_session(session_);
            session_ = fresh;
            tids_ = std::move(next);
        }
    }

    static int64_t frame_budget_ns(int refresh_hz) {
        const int hz = refresh_hz >= 24 && refresh_hz <= 240 ? refresh_hz : 60;
        return 1000000000LL / hz;
    }

    APerformanceHintManager* mgr_ = nullptr;
    APerformanceHintSession* session_ = nullptr;
    int32_t self_tid_ = 0;
    std::vector<int32_t> tids_;
    int64_t target_ns_ = 0;
    int64_t last_frame_ns_ = 0;
    int64_t last_tid_scan_ns_ = 0;
};

int64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
#endif
}

DisplayBridge::~DisplayBridge() {
    close();
    if (wake_ >= 0) ::close(wake_);
}

void DisplayBridge::wake() {
    const uint64_t one = 1;
    if (wake_ >= 0) (void)!write(wake_, &one, sizeof one);
}

bool DisplayBridge::open(const std::string& vinefb_path, std::string* error) {
    if (wake_ < 0) wake_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_ < 0) return false;
    gpu_.set_vinefb(vinefb_path);
    return reader_.open(vinefb_path, error);
}

void DisplayBridge::close() {
    stop();
    set_surface(nullptr);
    consume_control();
    std::lock_guard<std::mutex> lock(mapping_);
    reader_.close();
}

void DisplayBridge::set_surface(ANativeWindow* window) {
    if (window) ANativeWindow_acquire(window);
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        std::swap(next_window_, window);
        window_changed_ = true;
    }
    if (window) ANativeWindow_release(window);
    wake();
}

void DisplayBridge::set_frame_rate(int refresh_hz) {
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        next_hz_ = refresh_hz;
        rate_changed_ = true;
    }
    wake();
}

void DisplayBridge::consume_control() {
    ANativeWindow* next = nullptr;
    bool changed;
    {
        std::lock_guard<std::mutex> lock(control_mutex_);
        changed = std::exchange(window_changed_, false);
        if (!changed && !rate_changed_) return;
        if (changed) next = std::exchange(next_window_, nullptr);
        refresh_hz_ = next_hz_;
        rate_changed_ = false;
    }
    if (changed) {
        gpu_.set_window(next);
        if (window_) ANativeWindow_release(window_);
        window_ = next;
        window_w_ = window_h_ = 0;
        force_redraw_.store(true);
    }
    gpu_.set_frame_rate((float)refresh_hz_);
    if (window_ && window_set_frame_rate()) window_set_frame_rate()(window_, (float)refresh_hz_, 0);
}

DisplayBridge::Info DisplayBridge::info() const {
    std::lock_guard<std::mutex> lock(mapping_);
    Info i;
    i.open = reader_.is_open();
    i.rendering = running_.load();
    i.frames_drawn = frames_drawn_.load();
    FrameInfo fi;
    if (reader_.header(&fi)) {
        i.width = fi.width;
        i.height = fi.height;
        i.guest_frames = fi.frame_count;
    }
    return i;
}

void DisplayBridge::on_frames(std::function<void()> available, std::function<void()> submitted) {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (running_) return;
    available_ = std::move(available);
    submitted_ = std::move(submitted);
}

void DisplayBridge::on_next_frame(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(control_mutex_);
    next_frame_.swap(callback);
}

bool DisplayBridge::start() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (running_.load()) return true;
    if (!reader_.is_open()) return false;
    running_.store(true);
    thread_ = std::thread([this] { loop(); });
    return true;
}

void DisplayBridge::stop() {
    std::lock_guard<std::mutex> lock(lifecycle_);
    if (!running_.exchange(false)) return;
    wake();
    if (thread_.joinable()) thread_.join();
}

void DisplayBridge::loop() {
#ifdef __ANDROID__
    pthread_setname_np(pthread_self(), "VineDisplay");
    DisplayHintSession hint;
    hint.start(refresh_hz_);
#endif
    int frames = -1, listener = -1;
    CompletionPort loop;
    CompletionPort::Key subscription = 0;
    bool dirty = true;
    auto control = loop.watch(wake_, EPOLLIN, [&](uint32_t) {
        uint64_t count;
        (void)!read(wake_, &count, sizeof count);
        dirty = true;
    });
    std::vector<pollfd> transient;
    while (running_.load()) {
        if (dirty) {
            consume_control();
#ifdef __ANDROID__
            hint.update_rate(refresh_hz_);
#endif
            dirty = false;
        }
        if (frames < 0) {
            // Arm before connecting so a publication racing this attempt
            // either connects immediately or wakes the port. No retry timer.
            if (listener < 0) listener = watch_listener(reader_.path());
            frames = subscribe(reader_.path());
            if (reader_.replaced()) {
                std::lock_guard<std::mutex> lock(mapping_);
                const auto path = reader_.path();
                if (reader_.open(path, nullptr)) {
                    last_seq_ = 0;
                    force_redraw_.store(true);
                    gpu_.reset();
                    clear_pending_acquires();
                } else if (frames >= 0) {
                    ::close(frames);
                    frames = -1;
                }
            }
            if (frames >= 0) {
                subscribed_min_seq_ = reader_.sequence();
                clear_pending_acquires();
            }
            gpu_.set_notifications(frames);
            if (frames >= 0) {
                subscription = loop.watch(frames, EPOLLIN, [&](uint32_t) {
                    if (!drain_frame_events(frames)) {
                        loop.cancel(subscription);
                        gpu_.set_notifications(-1);
                        ::close(frames);
                        frames = -1;
                        clear_pending_acquires();
                    }
                });
                if (subscription && listener >= 0) {
                    ::close(listener);
                    listener = -1;
                }
                if (!subscription) {
                    gpu_.set_notifications(-1);
                    ::close(frames);
                    frames = -1;
                    clear_pending_acquires();
                }
            }
        }
        if (frames >= 0 && available_) {
            FrameInfo frame;
            if (reader_.header(&frame) && frame.frame_count && !(frame.frame_seq & 1)) {
                auto callback = std::move(available_);
                callback();
            }
        }
        if (draw_if_changed(frames)) {
#ifdef __ANDROID__
            hint.on_frame_presented(monotonic_ns());
#endif
            std::function<void()> next;
            {
                std::lock_guard<std::mutex> lock(control_mutex_);
                next.swap(next_frame_);
            }
            if (submitted_) {
                auto callback = std::move(submitted_);
                callback();
            }
            if (next) next();
        }
        const int timeout = gpu_.timeout_ms();
        transient.clear();
        if (!control) transient.push_back({wake_, POLLIN, 0});
        const auto listenerIndex = transient.size();
        if (listener >= 0) transient.push_back({listener, POLLIN, 0});
        const int gpuFd = gpu_.pending_fd();
        if (gpuFd >= 0) transient.push_back({gpuFd, POLLIN, 0});
        const size_t fences = transient.size();
        gpu_.arm_fences(transient);
        if (loop.wait(transient, timeout) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (listener >= 0 && transient[listenerIndex].revents) {
            // Rearm against the current directory before the next connect.
            ::close(listener);
            listener = -1;
        }
        if (!control && transient.front().revents) {
            uint64_t count;
            (void)!read(wake_, &count, sizeof count);
            dirty = true;
        }
        if (!running_.load()) break;
        gpu_.advance(gpuFd >= 0 ? transient[fences - 1].revents : 0);
        gpu_.retire(transient, fences);
    }
    clear_pending_acquires();
    gpu_.cancel_pending();
    gpu_.set_notifications(-1);
    if (frames >= 0) ::close(frames);
    if (listener >= 0) ::close(listener);
}

void DisplayBridge::clear_pending_acquires() {
    for (auto& pa : pending_acquire_fds_) {
        for (int fd : pa.fds) {
            if (fd >= 0) ::close(fd);
        }
    }
    pending_acquire_fds_.clear();
    frame_rx_have_ = 0;
}

void DisplayBridge::prune_pending_acquires(uint32_t up_to_seq) {
    for (auto it = pending_acquire_fds_.begin(); it != pending_acquire_fds_.end();) {
        if ((int32_t)(it->seq - up_to_seq) <= 0) {
            for (int fd : it->fds) {
                if (fd >= 0) ::close(fd);
            }
            it = pending_acquire_fds_.erase(it);
        } else {
            ++it;
        }
    }
}

bool DisplayBridge::drain_frame_events(int frames_fd) {
    if (frames_fd < 0) return true;
    for (;;) {
        iovec iov{frame_rx_buf_ + frame_rx_have_, sizeof frame_rx_buf_ - frame_rx_have_};
        alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * (kVineFbMaxLayers + 4))]{};
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctrl;
        mh.msg_controllen = sizeof ctrl;
        const ssize_t n = recvmsg(frames_fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        std::vector<int> rx_fds;
        if (n >= 0) {
            for (cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
                if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
                const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                for (size_t i = 0; i < count; ++i) {
                    if (rx_fds.size() < kVineFbMaxLayers) rx_fds.push_back(fds[i]);
                    else ::close(fds[i]);
                }
            }
        }
        auto drop_rx = [&] {
            for (int fd : rx_fds) ::close(fd);
            rx_fds.clear();
        };
        if (n < 0) {
            drop_rx();
            if (errno == EINTR) continue;
            return errno == EAGAIN;
        }
        if (n == 0) {
            drop_rx();
            return false;
        }
        frame_rx_have_ += (size_t)n;
        if (frame_rx_have_ < sizeof frame_rx_buf_) {
            drop_rx();
            continue;
        }
        uint32_t seq = 0;
        memcpy(&seq, frame_rx_buf_, sizeof seq);
        frame_rx_have_ = 0;
        if (seq && !rx_fds.empty()) {
            bool replaced = false;
            for (auto& pa : pending_acquire_fds_) {
                if (pa.seq == seq) {
                    for (int fd : pa.fds) {
                        if (fd >= 0) ::close(fd);
                    }
                    pa.fds = std::move(rx_fds);
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                while (pending_acquire_fds_.size() >= 6) {
                    for (int fd : pending_acquire_fds_.front().fds) {
                        if (fd >= 0) ::close(fd);
                    }
                    pending_acquire_fds_.pop_front();
                }
                pending_acquire_fds_.push_back(PendingAcquire{seq, std::move(rx_fds)});
            }
        } else {
            drop_rx();
        }
    }
}

bool DisplayBridge::draw_if_changed(int frames_fd) {
    if (!window_) return false;
    if (frames_fd >= 0) (void)drain_frame_events(frames_fd);

    const uint32_t seq = reader_.sequence();
    if (!force_redraw_.load() && seq == last_seq_) return false;
    if ((seq & 1u) != 0) return false; // mid-frame, the next look sees it finished

    FrameInfo hdr;
    if (!reader_.header(&hdr)) return false;
    if (hdr.gpu_resource && GpuPresenter::supported()) {
        // The frame stays on the GPU and goes to a surface control over
        // the window. A black window buffer of the display's size underneath
        // gives both the view's scaling, even when a DEVICE-passthrough layer
        // delivers a rotated or differently sized game buffer.
        const uint32_t dst_w = hdr.width ? hdr.width : hdr.gpu_width;
        const uint32_t dst_h = hdr.height ? hdr.height : hdr.gpu_height;
        if ((int)dst_w != window_w_ || (int)dst_h != window_h_) {
            if (ANativeWindow_setBuffersGeometry(window_, (int32_t)dst_w, (int32_t)dst_h,
                                                 kWindowFormatRgba8888) != 0)
                return false;
            ANativeWindow_Buffer buf{};
            if (ANativeWindow_lock(window_, &buf, nullptr) != 0) return false;
            memset(buf.bits, 0, (size_t)buf.stride * 4 * (size_t)buf.height);
            ANativeWindow_unlockAndPost(window_);
            window_w_ = (int)dst_w;
            window_h_ = (int)dst_h;
        }
        if (reader_.sequence() != seq) return false; // replaced while read, the next look gets it
        PendingAcquire* pending = nullptr;
        for (auto& pa : pending_acquire_fds_) {
            if (pa.seq == seq) {
                pending = &pa;
                break;
            }
        }
        const bool expects_acquire =
            (hdr.gpu_transform & kGpuTransformHasAcquireFence) != 0 &&
            frames_fd >= 0 &&
            seq != last_seq_ &&
            (int32_t)(seq - subscribed_min_seq_) > 0;

        if ((hdr.gpu_transform & kGpuTransformHasLayers) != 0) {
            VineFbLayerTable table{};
            if (!reader_.read_layers(&hdr, &table)) return false;
            size_t expected_fences = 0;
            for (uint32_t i = 0; i < table.count; ++i) {
                if (table.acquire_mask & (1u << i)) ++expected_fences;
            }
            if (expects_acquire && expected_fences > 0 &&
                (!pending || pending->fds.size() < expected_fences)) {
                return false;
            }
            int layer_acqs[kVineFbMaxLayers];
            for (uint32_t i = 0; i < kVineFbMaxLayers; ++i) layer_acqs[i] = -1;
            if (pending && expected_fences > 0 && pending->fds.size() >= expected_fences) {
                size_t k = 0;
                for (uint32_t i = 0; i < table.count; ++i) {
                    if (table.acquire_mask & (1u << i)) layer_acqs[i] = pending->fds[k++];
                }
            }
            if (!gpu_.present_layers(table.layers, table.count, dst_w, dst_h, seq, layer_acqs)) {
                force_redraw_.store(true);
                return false;
            }
            if (pending && expected_fences > 0 && pending->fds.size() >= expected_fences) {
                size_t k = 0;
                for (uint32_t i = 0; i < table.count; ++i) {
                    if (table.acquire_mask & (1u << i)) pending->fds[k++] = layer_acqs[i];
                }
            }
        } else {
            int* acq_ptr = (pending && !pending->fds.empty()) ? &pending->fds[0] : nullptr;
            if (expects_acquire && (!acq_ptr || *acq_ptr < 0)) {
                // Fence record hasn't been drained yet; wait for the next socket wakeup.
                return false;
            }
            if (!gpu_.present(hdr.gpu_resource, hdr.gpu_width, hdr.gpu_height,
                              dst_w, dst_h, hdr.gpu_transform, seq, acq_ptr)) {
                force_redraw_.store(true);
                return false;
            }
        }
        prune_pending_acquires(seq);
        last_seq_ = seq;
        force_redraw_.store(false);
        frames_drawn_.fetch_add(1);
        return true;
    }
    gpu_.hide();
    if ((int)hdr.width != window_w_ || (int)hdr.height != window_h_) {
        if (ANativeWindow_setBuffersGeometry(window_, (int32_t)hdr.width, (int32_t)hdr.height, kWindowFormatRgba8888) != 0) {
            VINE_LOGW("display: cannot set %ux%u on the surface", hdr.width, hdr.height);
            return false;
        }
        window_w_ = (int)hdr.width;
        window_h_ = (int)hdr.height;
    }

    ANativeWindow_Buffer buf{};
    if (ANativeWindow_lock(window_, &buf, nullptr) != 0) return false;
    FrameInfo got;
    const bool ok = reader_.copy_frame(static_cast<uint8_t*>(buf.bits), (size_t)buf.stride * 4, (uint32_t)buf.height, &got);
    ANativeWindow_unlockAndPost(window_);

    if (ok) {
        last_seq_ = got.frame_seq;
        force_redraw_.store(false);
        frames_drawn_.fetch_add(1);
    } else {
        force_redraw_.store(true); // try again next look
    }
    return ok;
}

} // namespace vine::display
