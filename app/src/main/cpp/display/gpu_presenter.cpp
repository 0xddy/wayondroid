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

constexpr size_t kMaxBuffers = 48; // up to 8 concurrent multi-layer surfaces x triple buffering
constexpr int8_t kVisibilityShow = 1, kVisibilityHide = 0;
constexpr int8_t kTransparencyTranslucent = 1, kTransparencyOpaque = 2;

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
    void (*set_alpha)(ASurfaceTransaction*, ASurfaceControl*, float);
    void (*set_z_order)(ASurfaceTransaction*, ASurfaceControl*, int32_t);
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
        sym(x.set_alpha, "ASurfaceTransaction_setBufferAlpha");
        sym(x.set_z_order, "ASurfaceTransaction_setZOrder");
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
    std::vector<std::shared_ptr<ASurfaceControl>> surfaces;
};

int merge_sync_fences(int fd1, int fd2) {
    if (fd1 < 0) return fd2;
    if (fd2 < 0) return fd1;
    sync_merge_data smd{};
    memcpy(smd.name, "vine-rel", 9);
    smd.fd2 = fd2;
    smd.fence = -1;
    if (ioctl(fd1, SYNC_IOC_MERGE, &smd) == 0 && smd.fence >= 0) {
        close(fd1);
        close(fd2);
        return smd.fence;
    }
    close(fd2);
    return fd1;
}

void on_complete(void* data, ASurfaceTransactionStats* stats) {
    std::unique_ptr<Pending> p(static_cast<Pending*>(data));
    int merged_release = -1;
    for (const auto& sc : p->surfaces) {
        const int rf = api().release_fence(stats, sc.get());
        merged_release = merge_sync_fences(merged_release, rf);
    }
    p->frame->complete(api().present_fence(stats), merged_release);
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
    for (auto& slot : slots_) slot.reset();
    fences_.clear();
    window_ = window;
    attempted_.reset();
    // The buffers stay cached: they belong to the guest, not the window
}

void GpuPresenter::set_frame_rate(float hz) {
    if (hz == frame_rate_) return;
    frame_rate_ = hz;
    rate_dirty_ = true;
}

void GpuPresenter::hide() {
    bool any_shown = false;
    for (const auto& slot : slots_) {
        if (slot.control && slot.shown) {
            any_shown = true;
            break;
        }
    }
    if (!any_shown) return;
    const Api& a = api();
    ASurfaceTransaction* tx = a.tx_create();
    for (auto& slot : slots_) {
        if (slot.control && slot.shown) {
            a.set_visibility(tx, slot.control.get(), kVisibilityHide);
            a.set_buffer(tx, slot.control.get(), nullptr, -1);
            slot.shown = false;
        }
    }
    a.tx_apply(tx);
    a.tx_delete(tx);
}

bool GpuPresenter::present(uint32_t resource, uint32_t buf_width, uint32_t buf_height,
                           uint32_t dst_width, uint32_t dst_height, uint32_t transform,
                           uint32_t seq, int* acquire_fd_inout) {
    VineFbLayer single{};
    single.resource = resource;
    single.buf_width = buf_width;
    single.buf_height = buf_height;
    single.src_left = 0;
    single.src_top = 0;
    single.src_right = (int32_t)buf_width;
    single.src_bottom = (int32_t)buf_height;
    single.dst_left = 0;
    single.dst_top = 0;
    single.dst_right = (int32_t)dst_width;
    single.dst_bottom = (int32_t)dst_height;
    single.transform = transform & kGpuTransformMask;
    single.alpha = 255u;
    single.flags = 0u;
    return present_layers(&single, 1u, dst_width, dst_height, seq, acquire_fd_inout);
}

bool GpuPresenter::present_layers(const VineFbLayer* layers, uint32_t count,
                                  uint32_t dst_width, uint32_t dst_height, uint32_t seq,
                                  int* acquire_fds_inout) {
    const Api& a = api();
    if (!a.ok || !window_ || !layers || count == 0 || count > kVineFbMaxLayers ||
        !dst_width || !dst_height) {
        return false;
    }
    if (count > 1 && (!a.set_z_order || !a.set_alpha)) return false;
    // Backpressure without waiting. A completion wakes the bridge and
    // draw_if_changed re-reads the latest publication instead of queuing stale frames.
    if (!fences_.valid() || fences_.full()) return false;

    // Resolve all layer AHardwareBuffers BEFORE creating the transaction or
    // taking ownership of any acquire fence fds.
    AHardwareBuffer* ahbs[kVineFbMaxLayers]{};
    for (uint32_t i = 0; i < count; ++i) {
        if (!layers[i].resource || !layers[i].buf_width || !layers[i].buf_height) return false;
        ahbs[i] = buffer(layers[i].resource, seq);
        if (!ahbs[i]) return false;
    }

    // Lazily create child ASurfaceControls before mutating acquire_fds_inout.
    for (uint32_t i = 0; i < count; ++i) {
        if (!slots_[i].control) {
            char name[32];
            snprintf(name, sizeof name, "wayondroid-gpu-%u", i);
            auto* child = a.create_from_window(window_, name);
            if (!child) return false;
            slots_[i].control.reset(child, a.release);
            if (i == 0) rate_dirty_ = true;
        }
    }

    std::vector<std::shared_ptr<ASurfaceControl>> touched;
    touched.reserve(kVineFbMaxLayers);
    ASurfaceTransaction* tx = a.tx_create();

    for (uint32_t i = 0; i < count; ++i) {
        const VineFbLayer& layer = layers[i];
        LayerSlot& slot = slots_[i];
        ASurfaceControl* sc = slot.control.get();

        const int acquire_fd = acquire_fds_inout ? std::exchange(acquire_fds_inout[i], -1) : -1;
        a.set_buffer(tx, sc, ahbs[i], acquire_fd);
        touched.push_back(slot.control);

        const int32_t bw = (int32_t)layer.buf_width;
        const int32_t bh = (int32_t)layer.buf_height;
        const int32_t sl = (layer.src_right > layer.src_left && layer.src_left >= 0 && layer.src_right <= bw)
                               ? layer.src_left : 0;
        const int32_t st = (layer.src_bottom > layer.src_top && layer.src_top >= 0 && layer.src_bottom <= bh)
                               ? layer.src_top : 0;
        const int32_t sr = (layer.src_right > layer.src_left && layer.src_left >= 0 && layer.src_right <= bw)
                               ? layer.src_right : bw;
        const int32_t sb = (layer.src_bottom > layer.src_top && layer.src_top >= 0 && layer.src_bottom <= bh)
                               ? layer.src_bottom : bh;
        const int32_t dl = (layer.dst_right > layer.dst_left) ? layer.dst_left : 0;
        const int32_t dt = (layer.dst_bottom > layer.dst_top) ? layer.dst_top : 0;
        const int32_t dr = (layer.dst_right > layer.dst_left) ? layer.dst_right : (int32_t)dst_width;
        const int32_t db = (layer.dst_bottom > layer.dst_top) ? layer.dst_bottom : (int32_t)dst_height;
        const uint32_t xform = layer.transform & kGpuTransformMask;

        if (!slot.geom_valid || slot.src_l != sl || slot.src_t != st ||
            slot.src_r != sr || slot.src_b != sb || slot.dst_l != dl ||
            slot.dst_t != dt || slot.dst_r != dr || slot.dst_b != db ||
            slot.transform != xform) {
            const ARect src{sl, st, sr, sb};
            const ARect dst{dl, dt, dr, db};
            a.set_geometry(tx, sc, &src, &dst, (int32_t)xform);
            slot.geom_valid = true;
            slot.src_l = sl; slot.src_t = st; slot.src_r = sr; slot.src_b = sb;
            slot.dst_l = dl; slot.dst_t = dt; slot.dst_r = dr; slot.dst_b = db;
            slot.transform = xform;
        }

        const uint32_t alpha_u8 = (layer.alpha <= 255u) ? layer.alpha : 255u;
        const bool is_translucent = ((layer.flags & kVineFbLayerPremult) != 0) || alpha_u8 < 255u;
        const int8_t transp = is_translucent ? kTransparencyTranslucent : kTransparencyOpaque;
        if (slot.transparency != transp) {
            a.set_transparency(tx, sc, transp);
            slot.transparency = transp;
        }
        if (a.set_alpha && slot.alpha != alpha_u8) {
            a.set_alpha(tx, sc, (float)alpha_u8 / 255.0f);
            slot.alpha = alpha_u8;
        }
        if (a.set_z_order && !slot.z_set) {
            a.set_z_order(tx, sc, (int32_t)(i + 1));
            slot.z_set = true;
        }
        if (!slot.shown) {
            a.set_visibility(tx, sc, kVisibilityShow);
            if (a.back_pressure) a.back_pressure(tx, sc, true);
            slot.shown = true;
        }
    }

    // Hide and detach any higher slots left over from a previous multi-layer frame
    // so host SurfaceFlinger releases their buffers in this same atomic transaction.
    for (uint32_t i = count; i < kVineFbMaxLayers; ++i) {
        LayerSlot& slot = slots_[i];
        if (slot.control && slot.shown) {
            a.set_visibility(tx, slot.control.get(), kVisibilityHide);
            a.set_buffer(tx, slot.control.get(), nullptr, -1);
            touched.push_back(slot.control);
            slot.shown = false;
        }
    }

    if (rate_dirty_ && a.set_frame_rate && frame_rate_ > 0 && slots_[0].control) {
        a.set_frame_rate(tx, slots_[0].control.get(), frame_rate_, 0);
    }
    rate_dirty_ = false;
    if (ack_) a.set_on_complete(tx, new Pending{fences_.submit(seq), std::move(touched)}, on_complete);
    a.tx_apply(tx);
    a.tx_delete(tx);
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
