#pragma once

#include "frame_fences.h"
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct ASurfaceControl;

namespace vine::display {

// Shows guest frames that stay on the host GPU (vinefb gpu_resource)
// without copying them: the GPU server hands over each resource's
// AHardwareBuffer once, and frames go to a child SurfaceControl of the
// window. Needs Android 10's SurfaceControl NDK; supported() is false
// before that and the caller keeps to CPU frames.
class GpuPresenter {
public:
    GpuPresenter() = default;
    ~GpuPresenter();
    GpuPresenter(const GpuPresenter&) = delete;
    GpuPresenter& operator=(const GpuPresenter&) = delete;

    static bool supported();
    class ShownAck; // tells the guest which frame is on screen

    // The vinefb file names the GPU server's socket (gpu_ahb_socket) and
    // takes host_shown_seq
    void set_vinefb(const std::string& path);
    // A new window (or none): the surface control goes with the old one
    void set_window(ANativeWindow* window);
    // Shows the resource (frame seq) over the window's buffer, mapping
    // buf_width x buf_height with HAL/ANativeWindow transform onto dst_width x dst_height.
    // If acquire_fd_inout is non-null and holds an owned sync_file fd >= 0,
    // ownership transfers to ASurfaceTransaction_setBuffer ONLY when present() succeeds
    // (setting *acquire_fd_inout = -1).
    bool present(uint32_t resource, uint32_t buf_width, uint32_t buf_height,
                 uint32_t dst_width, uint32_t dst_height, uint32_t transform, uint32_t seq,
                 int* acquire_fd_inout = nullptr);
    // Back to the window's own buffers
    void hide();
    // Asks the display to run at the guest's rate (Android 11+)
    void set_frame_rate(float hz);
    // The guest restarted: its GPU server and resource ids are new
    void reset();
    void set_notifications(int fd);
    int pending_fd() const { return requested_ ? sock_ : -1; }
    int timeout_ms() const;
    void advance(short events);
    void cancel_pending();
    void arm_fences(std::vector<pollfd>& fds) const { fences_.arm(fds); }
    void retire(const std::vector<pollfd>& fds, size_t start);

private:
    AHardwareBuffer* buffer(uint32_t resource, uint32_t seq);
    bool connect();
    void disconnect();
    void drop_buffers();

    std::string vinefb_path_;
    std::shared_ptr<ShownAck> ack_; // outlives us in pending transactions
    ANativeWindow* window_ = nullptr;
    std::shared_ptr<ASurfaceControl> control_;
    FrameFences fences_;
    uint32_t geometry_bw_ = 0, geometry_bh_ = 0;
    uint32_t geometry_dw_ = 0, geometry_dh_ = 0;
    uint32_t geometry_transform_ = 0;
    bool shown_ = false;
    float frame_rate_ = 0;
    bool rate_dirty_ = false;
    int sock_ = -1;
    uint32_t requested_ = 0;
    bool awaiting_handle_ = false;
    int64_t deadline_ = 0;
    std::optional<uint32_t> attempted_;
    // Newest last; resource ids are never reused, so entries stay valid
    std::vector<std::pair<uint32_t, AHardwareBuffer*>> buffers_;
};

} // namespace vine::display
