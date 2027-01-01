#include "gpu_presenter.h"
#include "vinefb.h"
#include "../utils/vine_log.h"

#include <android/rect.h>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <algorithm>
#include <poll.h>
#include <cerrno>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <type_traits>
#include <unistd.h>

struct ASurfaceTransaction;
struct ASurfaceTransactionStats;

namespace vine::display {

namespace {

constexpr size_t kMaxBuffers = 8;      // the guest cycles through 3 or so
constexpr int8_t kVisibilityShow = 1, kVisibilityHide = 0, kTransparencyOpaque = 2;

// Android 10 (API 29) NDK, looked up at run time: minSdk is lower
struct Api {
    ASurfaceControl* (*create_from_window)(ANativeWindow*, const char*);
    void (*release)(ASurfaceControl*);
    ASurfaceTransaction* (*tx_create)();
    void (*tx_delete)(ASurfaceTransaction*);
    void (*tx_apply)(ASurfaceTransaction*);
    void (*set_buffer)(ASurfaceTransaction*, ASurfaceControl*, AHardwareBuffer*, int);
    void (*set_geometry)(ASurfaceTransaction*, ASurfaceControl*, const ARect*, const ARect*, int32_t);
    void (*set_visibility)(ASurfaceTransaction*, ASurfaceControl*, int8_t);
    void (*set_transparency)(ASurfaceTransaction*, ASurfaceControl*, int8_t);
    void (*set_frame_rate)(ASurfaceTransaction*, ASurfaceControl*, float, int8_t); // API 30, may be null
    void (*set_on_complete)(ASurfaceTransaction*, void*, void (*)(void*, ASurfaceTransactionStats*));
    int (*present_fence)(ASurfaceTransactionStats*);
    int (*release_fence)(ASurfaceTransactionStats*, ASurfaceControl*);
    void (*back_pressure)(ASurfaceTransaction*, ASurfaceControl*, bool);
    bool ok = false;
};

const Api& api() {
    static const Api a = [] {
        Api x{};
        void* lib = dlopen("libandroid.so", RTLD_NOW);
        if (!lib) return x;
        auto sym = [&](auto& f, const char* name) {
            f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(lib, name));
            return f != nullptr;
        };
        x.ok = sym(x.create_from_window, "ASurfaceControl_createFromWindow") && sym(x.release, "ASurfaceControl_release") &&
               sym(x.tx_create, "ASurfaceTransaction_create") && sym(x.tx_delete, "ASurfaceTransaction_delete") &&
               sym(x.tx_apply, "ASurfaceTransaction_apply") && sym(x.set_buffer, "ASurfaceTransaction_setBuffer") &&
               sym(x.set_geometry, "ASurfaceTransaction_setGeometry") &&
               sym(x.set_visibility, "ASurfaceTransaction_setVisibility") &&
               sym(x.set_transparency, "ASurfaceTransaction_setBufferTransparency") &&
               sym(x.set_on_complete, "ASurfaceTransaction_setOnComplete") &&
               sym(x.present_fence, "ASurfaceTransactionStats_getPresentFenceFd") &&
               sym(x.release_fence, "ASurfaceTransactionStats_getPreviousReleaseFenceFd");
        sym(x.back_pressure, "ASurfaceTransaction_setEnableBackPressure");
        sym(x.set_frame_rate, "ASurfaceTransaction_setFrameRate");
        return x;
    }();
    return a;
}

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

} // namespace

// Writes vinefb's host_shown_seq once a frame is on screen: the guest
// draws into an older buffer only then. Only the display thread advances
// this watermark, after both fences of each transaction have signalled.
class GpuPresenter::ShownAck {
public:
    explicit ShownAck(const std::string& path) : fd_(open(path.c_str(), O_RDWR | O_CLOEXEC)) {
        // The publisher replaces the file by rename. Pending callbacks retain
        // this mapping and cannot acknowledge frames from a different guest.
        struct stat st{};
        if (fd_ < 0 || fstat(fd_, &st) || st.st_size < (off_t)sizeof(VineFbHeader)) return;
        void* addr = mmap(nullptr, sizeof(VineFbHeader), PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (addr != MAP_FAILED) header_ = static_cast<VineFbHeader*>(addr);
    }
    ~ShownAck() {
        if (header_) munmap(header_, sizeof(VineFbHeader));
        if (fd_ >= 0) close(fd_);
        if (notify_ >= 0) close(notify_);
    }
    void set_notifications(int fd) {
        if (notify_ >= 0) close(notify_);
        notify_ = fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    }
    void shown(uint32_t seq, uint64_t ns) {
        if (fd_ < 0 || (have_ && (int32_t)(seq - last_) <= 0)) return;
        have_ = true;
        last_ = seq;
        if (header_) __atomic_store_n(&header_->host_shown_seq, seq, __ATOMIC_RELEASE);
        else if (pwrite(fd_, &seq, sizeof seq, offsetof(VineFbHeader, host_shown_seq)) != sizeof seq) return;
        if (notify_ >= 0) {
            // A leading newline also isolates a short stream write. The
            // shared watermark is authoritative if the socket is full.
            char packet[64];
            int n = snprintf(packet, sizeof packet, "\na %u %llu\n", seq, (unsigned long long)ns);
            (void)!send(notify_, packet, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        }
    }

private:
    int fd_;
    VineFbHeader* header_ = nullptr;
    int notify_ = -1;
    bool have_ = false;
    uint32_t last_ = 0;
};

namespace {
struct Pending {
    std::shared_ptr<FrameFences::Frame> frame;
    std::shared_ptr<ASurfaceControl> surface;
};
void on_complete(void* data, ASurfaceTransactionStats* stats) {
    std::unique_ptr<Pending> p(static_cast<Pending*>(data));
    p->frame->complete(api().present_fence(stats), api().release_fence(stats, p->surface.get()));
}

// Read metadata once, only on the signal event. Never substitute callback
// time for scanout time (the scheduler can deliver the callback much later).
uint64_t signal_time(int fd) {
    if (fd < 0) return 0;
    sync_fence_info points[4]{};
    sync_file_info info{};
    info.num_fences = 4;
    info.sync_fence_info = reinterpret_cast<uintptr_t>(points);
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) < 0 || info.status != 1 || info.num_fences > 4) return 0;
    uint64_t ns = 0;
    for (unsigned i = 0; i < info.num_fences; ++i)
        ns = std::max<uint64_t>(ns, points[i].timestamp_ns);
    return ns;
}
} // namespace

void GpuPresenter::retire(const std::vector<pollfd>& fds, size_t start) {
    fences_.advance(fds, start, [this](uint32_t seq, int present) {
        if (ack_) ack_->shown(seq, signal_time(present));
    });
}

void GpuPresenter::set_vinefb(const std::string& path) {
    fences_.clear();
    vinefb_path_ = path;
    ack_ = std::make_shared<ShownAck>(path);
}

void GpuPresenter::set_notifications(int fd) {
    if (ack_) ack_->set_notifications(fd);
}

GpuPresenter::~GpuPresenter() {
    set_window(nullptr);
    disconnect();
}

bool GpuPresenter::supported() { return api().ok; }

void GpuPresenter::set_window(ANativeWindow* window) {
    if (window == window_) return;
    control_.reset();
    fences_.clear();
    shown_ = false;
    window_ = window;
    geometry_bw_ = geometry_bh_ = geometry_dw_ = geometry_dh_ = 0;
    geometry_transform_ = 0;
    attempted_.reset();
    // The buffers stay cached: they belong to the guest, not the window
}

void GpuPresenter::set_frame_rate(float hz) {
    if (hz == frame_rate_) return;
    frame_rate_ = hz;
    rate_dirty_ = true;
}

void GpuPresenter::hide() {
    if (!control_ || !shown_) return;
    const Api& a = api();
    ASurfaceTransaction* tx = a.tx_create();
    a.set_visibility(tx, control_.get(), kVisibilityHide);
    a.tx_apply(tx);
    a.tx_delete(tx);
    shown_ = false;
}

bool GpuPresenter::present(uint32_t resource, uint32_t buf_width, uint32_t buf_height,
                           uint32_t dst_width, uint32_t dst_height, uint32_t transform,
                           uint32_t seq, int* acquire_fd_inout) {
    const Api& a = api();
    if (!a.ok || !window_ || !resource || !buf_width || !buf_height || !dst_width || !dst_height)
        return false;
    // Backpressure without waiting. A completion wakes the bridge and
    // draw_if_changed re-reads the latest publication instead of queuing stale frames.
    if (!fences_.valid() || fences_.full()) return false;
    AHardwareBuffer* ahb = buffer(resource, seq);
    if (!ahb) return false;
    if (!control_) {
        auto* child = a.create_from_window(window_, "wayondroid-gpu");
        if (!child) return false;
        control_.reset(child, a.release);
        rate_dirty_ = true;
    }
    const uint32_t xform = transform & kGpuTransformMask;
    const int acquire_fd = acquire_fd_inout ? std::exchange(*acquire_fd_inout, -1) : -1;
    // Over the window's own buffer, which the caller keeps at the display's
    // size: the child takes the parent's scaling to the view
    ASurfaceTransaction* tx = a.tx_create();
    a.set_buffer(tx, control_.get(), ahb, acquire_fd);
    if (geometry_bw_ != buf_width || geometry_bh_ != buf_height ||
        geometry_dw_ != dst_width || geometry_dh_ != dst_height ||
        geometry_transform_ != xform) {
        const ARect src{0, 0, (int32_t)buf_width, (int32_t)buf_height};
        const ARect dst{0, 0, (int32_t)dst_width, (int32_t)dst_height};
        a.set_geometry(tx, control_.get(), &src, &dst, (int32_t)xform);
        a.set_transparency(tx, control_.get(), kTransparencyOpaque);
        geometry_bw_ = buf_width;
        geometry_bh_ = buf_height;
        geometry_dw_ = dst_width;
        geometry_dh_ = dst_height;
        geometry_transform_ = xform;
    }
    if (!shown_) {
        a.set_visibility(tx, control_.get(), kVisibilityShow);
        if (a.back_pressure) a.back_pressure(tx, control_.get(), true);
    }
    if (rate_dirty_ && a.set_frame_rate && frame_rate_ > 0) a.set_frame_rate(tx, control_.get(), frame_rate_, 0);
    rate_dirty_ = false;
    if (ack_) a.set_on_complete(tx, new Pending{fences_.submit(seq), control_}, on_complete);
    a.tx_apply(tx);
    a.tx_delete(tx);
    shown_ = true;
    return true;
}

AHardwareBuffer* GpuPresenter::buffer(uint32_t resource, uint32_t seq) {
    for (auto it = buffers_.begin(); it != buffers_.end(); ++it) {
        if (it->first != resource) continue;
        auto hit = *it;
        buffers_.erase(it);
        buffers_.push_back(hit);
        return hit.second;
    }
    // A resource is exported before the corresponding frame is published.
    // Do not poll a missing handle. A new frame or surface permits a new request.
    if (requested_ || attempted_ == seq) return nullptr;
    attempted_ = seq;
    if (!connect()) return nullptr;
    if (send(sock_, &resource, sizeof resource, MSG_NOSIGNAL) != sizeof resource) {
        disconnect();
        return nullptr;
    }
    requested_ = resource;
    deadline_ = now_ms() + 1000;
    return nullptr;
}

int GpuPresenter::timeout_ms() const {
    return requested_ ? (int)std::max<int64_t>(0, deadline_ - now_ms()) : -1;
}

void GpuPresenter::cancel_pending() {
    if (requested_) disconnect();
    attempted_.reset();
}

void GpuPresenter::advance(short events) {
    if (!requested_) return;
    if ((events & (POLLERR | POLLHUP | POLLNVAL)) || now_ms() >= deadline_) {
        disconnect();
        return;
    }
    if (!(events & POLLIN)) return;
    // Two distinct SEQPACKET records. Never wait for a handle after
    // receiving the status: return to the display's poll set first.
    if (!awaiting_handle_) {
        uint32_t status;
        const auto n = recv(sock_, &status, sizeof status, 0);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n != sizeof status) disconnect();
        else if (status) {
            requested_ = 0;
        } else awaiting_handle_ = true;
        return;
    }
    AHardwareBuffer* ahb = nullptr;
    if (AHardwareBuffer_recvHandleFromUnixSocket(sock_, &ahb) != 0 || !ahb) {
        disconnect();
        return;
    }
    attempted_.reset();
    const auto resource = requested_;
    requested_ = 0;
    awaiting_handle_ = false;
    if (buffers_.size() >= kMaxBuffers) {
        AHardwareBuffer_release(buffers_.front().second);
        buffers_.erase(buffers_.begin());
    }
    buffers_.emplace_back(resource, ahb);
}

bool GpuPresenter::connect() {
    if (sock_ >= 0) return true;
    const std::string name = gpu_ahb_socket(vinefb_path_);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (name.empty() || name.size() + 1 > sizeof sa.sun_path) return false;
    memcpy(sa.sun_path + 1, name.data(), name.size()); // abstract
    const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + name.size())) != 0) {
        close(fd);
        return false;
    }
    sock_ = fd;
    return true;
}

void GpuPresenter::reset() {
    attempted_.reset();
    disconnect();
    if (!vinefb_path_.empty()) set_vinefb(vinefb_path_); // a new file
}

void GpuPresenter::disconnect() {
    if (sock_ >= 0) close(sock_);
    sock_ = -1;
    requested_ = 0;
    awaiting_handle_ = false;
    // A new GPU server (a guest restart) has other buffers
    drop_buffers();
}

void GpuPresenter::drop_buffers() {
    for (auto& b : buffers_) AHardwareBuffer_release(b.second);
    buffers_.clear();
}

} // namespace vine::display
