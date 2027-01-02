#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "input_lines.h"
#include "wl_sync_protocol.h"
#include "../../utils/completion_port.h"
#include <deque>
#include <list>

// A small Wayland server for one kind of client: Waydroid's hwcomposer
// (hwcomposer.waydroid) in single-window mode. SurfaceFlinger composes
// everything, the client posts one wl_shm buffer per frame on one
// xdg_toplevel, and the server hands those pixels to a FrameSink.
//
// Globals: wl_compositor 4, wl_shm 1, xdg_wm_base 1, wl_output 3,
// wl_seat 5 (touch and keyboard), android_wlegl 1 (GPU gralloc buffers,
// passed on as resource ids), wp_presentation 1. No subcompositor or viewporter, so the
// client keeps to the single-surface path.
//
// Input comes in as the guest agent's lines (input_lines.h) on a second
// socket and goes to the client that owns the toplevel.
namespace vine::wl {

// wl_shm formats (fourcc, except the two legacy codes)
constexpr uint32_t kShmArgb8888 = 0;           // bytes B G R A
constexpr uint32_t kShmXrgb8888 = 1;           // bytes B G R X
constexpr uint32_t kShmAbgr8888 = 0x34324241;  // bytes R G B A
constexpr uint32_t kShmXbgr8888 = 0x34324258;  // bytes R G B X

constexpr uint32_t kGpuTransformMask = 7u;
constexpr uint32_t kGpuTransformHasAcquireFence = 0x100u;
constexpr uint32_t kGpuTransformHasLayers = 0x200u;

// High-bit flags on the 4-byte resource word sent over wayland-0.sync.
constexpr uint32_t kSyncAcquireOnlyBit = VINE_SYNC_ACQUIRE_ONLY_BIT;
constexpr uint32_t kSyncPreCommitBit = VINE_SYNC_PRECOMMIT_BIT;
constexpr uint32_t kSyncResourceMask = VINE_SYNC_RESOURCE_MASK;

class FrameSink {
public:
    virtual ~FrameSink() = default;
    // Output size in pixels, what the toplevel is configured to
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;
    // One committed buffer, valid only during the call
    virtual void frame(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t stride, uint32_t shm_format) = 0;
    // One committed buffer that is a host GPU resource (Android HAL format)
    // and optional Android HAL_TRANSFORM_* bitmask (0..7) | kGpuTransformHasAcquireFence
    virtual void gpu_frame(uint32_t /*resource*/, uint32_t /*width*/, uint32_t /*height*/,
                           uint32_t /*format*/, uint32_t /*transform*/ = 0) {}
    // Multi-layer GPU overlay frame (1..VINE_SYNC_MAX_LAYERS) for host DPU composition.
    virtual void gpu_frame_layers(const vine_sync_layer_desc_t* /*layers*/, uint32_t /*count*/,
                                  uint32_t /*acquire_mask*/ = 0) {}
    // The host shows GPU buffers as they are, so one goes back to the
    // client only once the host shows a later frame. gpu_seq() names the
    // last gpu_frame; a sink without a host frees replaced buffers at once.
    virtual uint32_t gpu_seq() const { return 0; }
    virtual uint32_t next_gpu_seq() const { return gpu_seq() + 2u; }
    virtual bool gpu_shown_after(uint32_t /*seq*/) const { return true; }
};

class Client;

struct InputConn {
    int fd = -1;
    std::string buf;
    bool watch = false;
    bool watch_fence = false;
    CompletionPort::Key key = 0;
};

struct SyncConn {
    int fd = -1;
    uint8_t buf[4 + VINE_SYNC_MAX_LAYERS * sizeof(vine_sync_layer_desc_t)]{};
    size_t have = 0;
    std::deque<int> in_fds;
    uint32_t waiting_resource = 0;
    CompletionPort::Key key = 0;
};

struct PendingMultiLayerFrame {
    vine_sync_layer_desc_t layers[VINE_SYNC_MAX_LAYERS]{};
    uint32_t count = 0;
    std::vector<int> release_fds;
    int acquire_fds[VINE_SYNC_MAX_LAYERS]{-1, -1, -1, -1, -1, -1, -1, -1};
    uint32_t since_ms = 0;
};

struct PendingReleaseFence {
    uint32_t resource = 0;
    int fd = -1;
    uint32_t since_ms = 0;
};

struct PendingAcquireFence {
    uint32_t resource = 0;
    int fd = -1;
    uint32_t since_ms = 0;
};

class Server {
public:
    using Log = std::function<void(const std::string&)>;

    Server(FrameSink* sink, Log log);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Listens on a filesystem socket (an old one at the path is replaced)
    bool listen(const std::string& path, std::string* error);
    // Input lines from the app, one connection or more
    bool listen_input(const std::string& path, std::string* error);
    // To the toplevel's client; false if there is none
    bool inject(const InputEvent& e);

    // Serves until stop(); returns false if polling failed
    bool run();
    // From any thread
    void stop();

    // The output's refresh rate in mHz, which paces the client's vsync
    void set_refresh_mhz(uint32_t mhz) { refresh_mhz_ = mhz; }
    uint32_t refresh_mhz() const { return refresh_mhz_; }

    // Frames handed to the sink so far
    uint64_t frames() const { return frames_; }
    FrameSink* sink() const { return sink_; }

private:
    friend class Client;
    void accept_client();
    void accept_input();
    void accept_sync();
    void frame_ready(bool skip_fence_watchers = false);
    // Sends (seq, optional acquire_fd) to watch_fence subscribers BEFORE
    // publishing seq to vinefb. Takes ownership of acquire_fd and closes it.
    // Returns true if acquire_fd >= 0 was delivered to at least one watcher.
    bool notify_gpu_fence(uint32_t seq, int acquire_fd);
    // Sends (seq, all non-negative layer acquire_fds) to watch_fence subscribers.
    // Closes all non-negative fds in acquire_fds and writes the delivered bitmask.
    uint32_t notify_gpu_fences(uint32_t seq, const int* acquire_fds, uint32_t count);
    void drain_sync_readable();
    bool watching() const;
    bool is_gpu_resource_held(uint32_t resource) const;
    void register_release_fence(uint32_t resource, int fd, bool pre_commit);
    void register_acquire_fence(uint32_t resource, int fd);
    void register_multilayer_frame(PendingMultiLayerFrame&& frame);
    bool take_pending_multilayer(uint32_t base_resource, PendingMultiLayerFrame* out);
    void discard_multilayer(PendingMultiLayerFrame& frame);
    void take_pending_fences(uint32_t resource, std::vector<int>* out);
    int take_pending_acquire_fence(uint32_t resource);
    void service_watchers();
    void service_sync_waiters();
    // false: drop the connection
    bool read_input(InputConn& c);
    bool read_sync(SyncConn& c);
    Client* focus() const;
    void log(const std::string& msg) const { if (log_) log_(msg); }

    FrameSink* sink_;
    Log log_;
    int listen_fd_ = -1;
    int sync_fd_ = -1;
    int wake_[2] = {-1, -1};
    std::string path_;
    std::string sync_path_;
    std::vector<std::unique_ptr<Client>> clients_;
    int input_fd_ = -1;
    std::string input_path_;
    std::list<InputConn> inputs_;
    std::list<SyncConn> syncs_;
    std::vector<PendingReleaseFence> pending_fences_;
    std::vector<PendingAcquireFence> pending_acquires_;
    std::vector<PendingMultiLayerFrame> pending_multilayer_;
    CompletionPort::Key pending_fence_key_ = 0;
    CompletionPort port_;
    void service(Client* client, uint32_t events);
    uint32_t serial_ = 0;
    uint64_t frames_ = 0;
    uint32_t refresh_mhz_ = 60000;
};

} // namespace vine::wl
