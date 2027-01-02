#pragma once

#include "gpu_presenter.h"
#include "vinefb_reader.h"

#include <android/native_window.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <functional>
#include <string>
#include <thread>
#include <utility>

namespace vine::display {

// Draws vinefb frames onto a Surface as they arrive and idles when the screen is still
class DisplayBridge {
public:
    struct Info {
        bool open = false;
        bool rendering = false;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t guest_frames = 0;     // frames the guest has presented
        uint64_t frames_drawn = 0;     // frames this bridge pushed to the surface
    };

    DisplayBridge() = default;
    ~DisplayBridge();

    DisplayBridge(const DisplayBridge&) = delete;
    DisplayBridge& operator=(const DisplayBridge&) = delete;

    bool open(const std::string& vinefb_path, std::string* error);
    void close();

    // Takes its own reference on the window; pass nullptr to detach.
    void set_surface(ANativeWindow* window);

    // The guest's frame rate, which the phone's display is asked to match
    void set_frame_rate(int refresh_hz);

    // Register before starting. The callbacks run once, on the display thread.
    void on_frames(std::function<void()> available, std::function<void()> submitted);
    void on_next_frame(std::function<void()> callback);
    bool start();
    void stop();

    Info info() const;

private:
    void loop();
    bool draw_if_changed(int frames_fd);
    bool drain_frame_events(int frames_fd);
    void clear_pending_acquires();
    void prune_pending_acquires(uint32_t up_to_seq);
    void consume_control(); // render thread only

    std::mutex lifecycle_;
    mutable std::mutex mapping_;
    std::function<void()> available_, submitted_;
    int wake_ = -1;
    void wake();
    VineFbReader reader_;
    // Producers only swap retained references. The render thread owns all
    // window geometry, presentation and GPU state, including during detach.
    std::mutex control_mutex_;
    ANativeWindow* next_window_ = nullptr;
    std::function<void()> next_frame_;
    bool window_changed_ = false;
    int next_hz_ = 60;
    bool rate_changed_ = true;
    GpuPresenter gpu_;
    ANativeWindow* window_ = nullptr;
    int window_w_ = 0;
    int window_h_ = 0;
    std::atomic<bool> force_redraw_{true};
    uint32_t last_seq_ = 0;
    uint32_t subscribed_min_seq_ = 0;
    struct PendingAcquire {
        uint32_t seq = 0;
        std::vector<int> fds;
    };

    uint8_t frame_rx_buf_[4]{};
    size_t frame_rx_have_ = 0;
    std::deque<PendingAcquire> pending_acquire_fds_;
    int refresh_hz_ = 60;

    std::atomic<bool> running_{false};
    std::atomic<uint64_t> frames_drawn_{0};
    std::thread thread_;
};

} // namespace vine::display
