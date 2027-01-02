#pragma once

#include "wl_server.h"

#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace vine::wl {

constexpr uint32_t kDisplayId = 1;
constexpr size_t kMaxMessage = 4096;
constexpr size_t kMaxFds = 28;
// Keep at most this many idle (not currently scanning out) GPU buffers holding
// their duplicate gralloc fds so force-stopped games never leak GPU memory
// even when hwcomposer.waydroid.so keeps old wl_buffer ids in its single-window map.
constexpr size_t kMaxIdleGpuFdBuffers = 12;
// A replaced GPU buffer goes back after this long even if the host never
// said it moved on (no display attached).
constexpr uint32_t kHoldMaxMs = 100;

inline uint32_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// Signals a non-consumable eventfd release fence (poll(POLLIN) becomes true
// for all dup()s) and closes our descriptor.
inline void signal_and_close_fence(int fd) {
    if (fd < 0) return;
    const uint64_t one = 1;
    (void)!write(fd, &one, sizeof one);
    close(fd);
}

// One request being decoded.
struct Msg {
    Client* client;
    uint32_t id;
    uint16_t opcode;
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;

    uint32_t u32() {
        if (end - p < 4) { ok = false; return 0; }
        uint32_t v;
        memcpy(&v, p, 4);
        p += 4;
        return v;
    }
    int32_t i32() { return (int32_t)u32(); }
    std::vector<int32_t> ints() {
        const uint32_t len = u32();
        const uint32_t padded = (len + 3) & ~3u;
        if (!ok || len % 4 || (size_t)(end - p) < padded) { ok = false; return {}; }
        std::vector<int32_t> v(len / 4);
        memcpy(v.data(), p, len);
        p += padded;
        return v;
    }
    std::string str() {
        const uint32_t len = u32();
        if (!ok || len == 0) return {};
        const uint32_t padded = (len + 3) & ~3u;
        if ((size_t)(end - p) < padded || p[len - 1] != 0) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p), len - 1);
        p += padded;
        return s;
    }
    int fd();
};

struct Object {
    Client* client = nullptr;
    uint32_t id = 0;
    uint32_t version = 1;
    virtual ~Object() = default;
    virtual void request(Msg& m) = 0;
};

class Client {
public:
    Client(Server* server, int fd);
    CompletionPort::Key socket_key = 0, release_key = 0;
    ~Client();

    int fd() const { return fd_; }
    bool wants_write() const { return !out_.empty(); }
    Server* server() const { return server_; }

    // Builds one event; the size is patched in when it goes out of scope.
    class Event {
    public:
        Event(Client* c, uint32_t id, uint16_t opcode) : c_(c), start_(c->out_.size()) {
            put(id);
            put(opcode);
        }
        ~Event() {
            const uint32_t size = (uint32_t)(c_->out_.size() - start_);
            uint32_t word;
            memcpy(&word, &c_->out_[start_ + 4], 4);
            word |= size << 16;
            memcpy(&c_->out_[start_ + 4], &word, 4);
        }
        Event& u32(uint32_t v) { put(v); return *this; }
        Event& i32(int32_t v) { put((uint32_t)v); return *this; }
        Event& str(const std::string& s) {
            put((uint32_t)s.size() + 1);
            bytes(s.c_str(), s.size() + 1);
            return *this;
        }
        Event& arr(const void* data, size_t n) {
            put((uint32_t)n);
            bytes(data, n);
            return *this;
        }
        Event& fd(int f) { c_->out_fds_.push_back(f); return *this; }

    private:
        void put(uint32_t v) { bytes(&v, 4); }
        void bytes(const void* data, size_t n) {
            const uint8_t* b = static_cast<const uint8_t*>(data);
            c_->out_.insert(c_->out_.end(), b, b + n);
            while (c_->out_.size() % 4) c_->out_.push_back(0);
        }
        Client* c_;
        size_t start_;
    };

    Event event(uint32_t id, uint16_t opcode) { return Event(this, id, opcode); }

    template <typename T>
    T* add(uint32_t id, uint32_t version) {
        if (id == 0 || objects_.count(id)) {
            error(kDisplayId, 0, "invalid new id " + std::to_string(id));
            return nullptr;
        }
        auto obj = std::make_unique<T>();
        obj->client = this;
        obj->id = id;
        obj->version = version;
        T* raw = obj.get();
        objects_[id] = std::move(obj);
        return raw;
    }

    template <typename T>
    T* get(uint32_t id) {
        auto it = objects_.find(id);
        return it == objects_.end() ? nullptr : dynamic_cast<T*>(it->second.get());
    }

    // Removed once the current request is done; client-created ids get delete_id.
    void destroy(uint32_t id) { dead_.push_back(id); }

    void error(uint32_t object, uint32_t code, const std::string& msg) {
        event(kDisplayId, 0).u32(object).u32(code).str(msg);
        broken_ = true;
        server_->log("wayland client error: " + msg);
    }

    uint32_t next_serial() { return ++server_->serial_; }
    void count_frame() { server_->frame_ready(); }
    void drain_sync_readable() { server_->drain_sync_readable(); }
    int take_pending_acquire_fence(uint32_t resource) {
        return server_->take_pending_acquire_fence(resource);
    }
    bool take_pending_multilayer(uint32_t base_resource, PendingMultiLayerFrame* out) {
        return server_->take_pending_multilayer(base_resource, out);
    }
    bool notify_gpu_fence(uint32_t seq, int acquire_fd) {
        return server_->notify_gpu_fence(seq, acquire_fd);
    }
    uint32_t notify_gpu_fences(uint32_t seq, const int* acquire_fds, uint32_t count) {
        return server_->notify_gpu_fences(seq, acquire_fds, count);
    }

    // false: drop the client
    bool on_readable();
    bool flush();

    int take_fd() {
        if (in_fds_.empty()) return -1;
        const int f = in_fds_.front();
        in_fds_.pop_front();
        return f;
    }

    // A GPU buffer committed on a surface stays with the host (gpu_shown_after).
    void hold(uint32_t surface, uint32_t buffer, uint32_t resource, uint32_t seq);
    void hold_with_fences(uint32_t surface, uint32_t buffer, uint32_t resource, uint32_t seq,
                          std::vector<int> release_fds);
    void supersede(uint32_t surface);
    void drop_held(uint32_t buffer);
    bool is_resource_held(uint32_t resource) const;
    bool is_buffer_held(uint32_t buffer) const;
    bool attach_release_fence(uint32_t resource, int fd);
    // Releases the buffers the host is done with; returns ms to wait or -1.
    int release_held(uint32_t now);
    // Closes duplicate gralloc fds on excess idle GPU buffers beyond kMaxIdleGpuFdBuffers.
    void trim_idle_gpu_buffers();
    void note_gpu_fd_buffer(int delta) {
        if (delta > 0) gpu_fd_buffers_ += (size_t)delta;
        else if (gpu_fd_buffers_ >= (size_t)(-delta)) gpu_fd_buffers_ -= (size_t)(-delta);
    }
    uint64_t next_buffer_use() { return ++buffer_use_seq_; }
    void feedback(uint32_t id, uint32_t seq);
    void presented(uint32_t seq, uint64_t ns);
    void discard(uint32_t object) {
        event(object, 2); // wp_presentation_feedback.discarded
        destroy(object);
    }

    // The mapped toplevel's surface id, 0 if none.
    uint32_t toplevel_surface() const;
    // Seat events for this client's touch and keyboard objects.
    void deliver(const InputEvent& e);

private:
    void dispatch(uint32_t id, uint16_t opcode, const uint8_t* body, size_t len);
    void reap() {
        for (uint32_t id : dead_) {
            if (objects_.erase(id) && id < 0xff000000u) event(kDisplayId, 1).u32(id);
        }
        dead_.clear();
    }

    Server* server_;
    int fd_;
    std::vector<uint8_t> in_;
    std::deque<int> in_fds_;
    std::vector<uint8_t> out_;
    std::vector<int> out_fds_;
    struct Held {
        uint32_t surface, buffer, resource, seq;
        bool newest;       // the surface's current buffer, never released early
        uint32_t since_ms; // when it stopped being the newest
        std::vector<int> release_fds; // eventfd release fences signaled on retirement
    };
    std::vector<Held> held_;
    struct Request { uint32_t id, seq; };
    std::deque<Request> feedback_;
    uint64_t last_present_ns_ = 0;
    std::unordered_map<uint32_t, std::unique_ptr<Object>> objects_;
    std::vector<uint32_t> dead_;
    uint64_t buffer_use_seq_ = 0;
    size_t gpu_fd_buffers_ = 0;
    bool broken_ = false;
};

} // namespace vine::wl
