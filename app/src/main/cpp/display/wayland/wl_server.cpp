#include "wl_server.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace vine::wl {

namespace {

// Global names in the registry, and what each one binds
enum Global : uint32_t { G_COMPOSITOR = 1, G_SHM, G_WM_BASE, G_OUTPUT, G_SEAT, G_WLEGL, G_PRESENTATION, G_COUNT };

struct GlobalInfo {
    const char* interface;
    uint32_t version;
};
const GlobalInfo kGlobals[G_COUNT] = {
    {nullptr, 0},
    {"wl_compositor", 4},
    {"wl_shm", 1},
    {"xdg_wm_base", 1},
    {"wl_output", 3},
    {"wl_seat", 5},
    {"android_wlegl", 1},
    {"wp_presentation", 1},
};

constexpr uint32_t kDisplayId = 1;
constexpr size_t kMaxMessage = 4096;
constexpr size_t kMaxFds = 28;
// Keep at most this many idle (not currently scanning out) GPU buffers holding
// their duplicate gralloc fds so force-stopped games never leak GPU memory
// even when hwcomposer.waydroid.so keeps old wl_buffer ids in its single-window map.
constexpr size_t kMaxIdleGpuFdBuffers = 12;
// A replaced GPU buffer goes back after this long even if the host never
// said it moved on (no display attached)
constexpr uint32_t kHoldMaxMs = 100;

uint32_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// Signals a non-consumable eventfd release fence (poll(POLLIN) becomes true
// for all dup()s) and closes our descriptor.
void signal_and_close_fence(int fd) {
    if (fd < 0) return;
    const uint64_t one = 1;
    (void)!write(fd, &one, sizeof one);
    close(fd);
}

} // namespace

class Client;

// One request being decoded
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

// Shared mapping of a wl_shm_pool, outlives the pool while buffers use it
struct PoolMem {
    int fd = -1;
    uint8_t* data = nullptr;
    size_t size = 0;
    ~PoolMem() {
        if (data) munmap(data, size);
        if (fd >= 0) close(fd);
    }
    bool map(size_t want) {
        void* p = mmap(nullptr, want, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) return false;
        if (data) munmap(data, size);
        data = static_cast<uint8_t*>(p);
        size = want;
        return true;
    }
};

class Client {
public:
    Client(Server* server, int fd);
    CompletionPort::Key socket_key = 0, release_key = 0;
    ~Client() {
        objects_.clear();
        for (Held& h : held_) {
            for (int f : h.release_fds) signal_and_close_fence(f);
        }
        held_.clear();
        for (int f : in_fds_) close(f);
        for (int f : out_fds_) close(f);
        if (fd_ >= 0) close(fd_);
    }

    int fd() const { return fd_; }
    bool wants_write() const { return !out_.empty(); }
    Server* server() const { return server_; }

    // Builds one event; the size is patched in when it goes out of scope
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

    // Removed once the current request is done; client-created ids get delete_id
    void destroy(uint32_t id) {
        dead_.push_back(id);
    }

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
    bool notify_gpu_fence(uint32_t seq, int acquire_fd) {
        return server_->notify_gpu_fence(seq, acquire_fd);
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

    // A GPU buffer committed on a surface stays with the host (gpu_shown_after)
    void hold(uint32_t surface, uint32_t buffer, uint32_t resource, uint32_t seq);
    // The surface's buffers no longer include the newest one shown
    void supersede(uint32_t surface);
    void drop_held(uint32_t buffer);
    bool is_resource_held(uint32_t resource) const;
    bool is_buffer_held(uint32_t buffer) const;
    bool attach_release_fence(uint32_t resource, int fd);
    // Releases the buffers the host is done with; true while some wait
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

    // The mapped toplevel's surface id, 0 if none
    uint32_t toplevel_surface() const;
    // Seat events for this client's touch and keyboard objects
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

void Client::hold(uint32_t surface, uint32_t buffer, uint32_t resource, uint32_t seq) {
    supersede(surface);
    drop_held(buffer); // committed again
    Held h{surface, buffer, resource, seq, true, 0, {}};
    server_->take_pending_fences(resource, &h.release_fds);
    held_.push_back(std::move(h));
}

void Client::supersede(uint32_t surface) {
    const uint32_t now = now_ms();
    for (Held& h : held_) {
        if (h.surface == surface && h.newest) {
            h.newest = false;
            h.since_ms = now;
        }
    }
}

void Client::drop_held(uint32_t buffer) {
    for (size_t i = 0; i < held_.size(); ++i) {
        if (held_[i].buffer == buffer) {
            for (int f : held_[i].release_fds) signal_and_close_fence(f);
            held_.erase(held_.begin() + (ptrdiff_t)i);
            return;
        }
    }
}

bool Client::is_resource_held(uint32_t resource) const {
    if (!resource) return false;
    for (const Held& h : held_) {
        if (h.resource == resource) return true;
    }
    return false;
}

bool Client::is_buffer_held(uint32_t buffer) const {
    for (const Held& h : held_) {
        if (h.buffer == buffer) return true;
    }
    return false;
}

bool Client::attach_release_fence(uint32_t resource, int fd) {
    if (!resource || fd < 0) return false;
    // Prefer the newest held entry for this resource (just committed by the
    // current frame). Scan back-to-front so the latest commit wins.
    for (auto it = held_.rbegin(); it != held_.rend(); ++it) {
        if (it->resource == resource && it->newest) {
            it->release_fds.push_back(fd);
            return true;
        }
    }
    return false;
}

void Client::feedback(uint32_t object, uint32_t seq) {
    if (!seq || !server_->watching()) {
        discard(object);
        return;
    }
    // Bound outstanding feedback even for an indefinitely detached window.
    if (feedback_.size() == 16) {
        discard(feedback_.front().id);
        feedback_.pop_front();
    }
    feedback_.push_back({object, seq});
}

void Client::presented(uint32_t seq, uint64_t ns) {
    if (feedback_.empty()) return;
    const bool fresh = ns && ns > last_present_ns_;
    while (!feedback_.empty() && (int32_t)(seq - feedback_.front().seq) >= 0) {
        const auto f = feedback_.front();
        feedback_.pop_front();
        if (!fresh || f.seq != seq) {
            discard(f.id);
            continue;
        }
        // The MSC is unknown. Never count application commits as vblanks.
        const uint64_t sec = ns / 1000000000;
        event(f.id, 1).u32(sec >> 32).u32((uint32_t)sec).u32(ns % 1000000000)
            .u32(1000000000000ULL / server_->refresh_mhz()).u32(0).u32(0).u32(1);
        if (!last_present_ns_) server_->log("wp_presentation: first host fence delivered");
        last_present_ns_ = ns;
        destroy(f.id);
    }
    reap();
}

int Client::release_held(uint32_t now) {
    const FrameSink* sink = server_->sink();
    int wait = -1;
    // A late fence is still owned by the display. Only headless clients
    // without a subscriber retain the old disconnect grace period.
    const bool detached = !server_->watching();
    for (size_t i = 0; i < held_.size();) {
        const Held& h = held_[i];
        if (!h.newest && (sink->gpu_shown_after(h.seq) || (detached && now - h.since_ms >= kHoldMaxMs))) {
            event(h.buffer, 0);
            for (int f : h.release_fds) signal_and_close_fence(f);
            held_.erase(held_.begin() + (ptrdiff_t)i);
        } else {
            if (detached && !h.newest) {
                const int left = kHoldMaxMs - (now - h.since_ms);
                if (wait < 0 || left < wait) wait = left;
            }
            ++i;
        }
    }
    return wait;
}

int Msg::fd() {
    const int f = client->take_fd();
    if (f < 0) ok = false;
    return f;
}

// ---- objects ----------------------------------------------------------

struct Callback : Object {
    void request(Msg&) override {}
    void done(uint32_t data) {
        client->event(id, 0).u32(data);
        client->destroy(id);
    }
};

struct Region : Object {
    void request(Msg& m) override {
        if (m.opcode == 0) client->destroy(id); // add/subtract: input and opaque hints, unused
    }
};

struct Buffer : Object {
    std::shared_ptr<PoolMem> mem;
    int32_t offset = 0, width = 0, height = 0, stride = 0;
    uint32_t format = 0;
    // android_wlegl: a host GPU resource, its handle's fds held while the
    // buffer lives (one of them keeps the resource alive)
    uint32_t gpu_resource = 0;
    uint64_t last_used_seq = 0;
    std::vector<int> fds;
    ~Buffer() override {
        client->drop_held(id); // the id may come back as another buffer
        if (gpu_resource && !fds.empty()) client->note_gpu_fd_buffer(-1);
        for (int f : fds) close(f);
    }
    void request(Msg& m) override {
        if (m.opcode == 0) client->destroy(id);
    }
    const uint8_t* pixels() const {
        if (!mem || !mem->data || offset < 0 || width <= 0 || height <= 0 || stride < width * 4) return nullptr;
        if ((uint64_t)offset + (uint64_t)stride * (uint64_t)height > mem->size) return nullptr;
        return mem->data + offset;
    }
};

void Client::trim_idle_gpu_buffers() {
    if (gpu_fd_buffers_ <= kMaxIdleGpuFdBuffers) return;
    std::vector<Buffer*> idle;
    for (auto& [oid, obj] : objects_) {
        auto* b = dynamic_cast<Buffer*>(obj.get());
        if (b && b->gpu_resource && !b->fds.empty() && !is_buffer_held(oid)) {
            idle.push_back(b);
        }
    }
    if (idle.size() <= kMaxIdleGpuFdBuffers) return;
    std::sort(idle.begin(), idle.end(),
              [](const Buffer* a, const Buffer* b) { return a->last_used_seq < b->last_used_seq; });
    const size_t drop = idle.size() - kMaxIdleGpuFdBuffers;
    for (size_t i = 0; i < drop; ++i) {
        for (int f : idle[i]->fds) close(f);
        idle[i]->fds.clear();
        note_gpu_fd_buffer(-1);
    }
}

struct ShmPool : Object {
    std::shared_ptr<PoolMem> mem = std::make_shared<PoolMem>();
    void request(Msg& m) override {
        switch (m.opcode) {
        case 0: { // create_buffer
            const uint32_t nid = m.u32();
            const int32_t offset = m.i32(), w = m.i32(), h = m.i32(), stride = m.i32();
            const uint32_t format = m.u32();
            if (!m.ok) return;
            if (format != kShmArgb8888 && format != kShmXrgb8888 && format != kShmAbgr8888 && format != kShmXbgr8888) {
                client->error(id, 0, "unsupported shm format " + std::to_string(format) +
                              " (" + std::to_string(w) + "x" + std::to_string(h) +
                              ", stride " + std::to_string(stride) + ")");
                return;
            }
            if (Buffer* b = client->add<Buffer>(nid, 1)) {
                b->mem = mem;
                b->offset = offset;
                b->width = w;
                b->height = h;
                b->stride = stride;
                b->format = format;
            }
            break;
        }
        case 1: client->destroy(id); break;
        case 2: { // resize
            const int32_t size = m.i32();
            if (m.ok && (size <= 0 || !mem->map((size_t)size))) client->error(id, 2, "pool resize failed");
            break;
        }
        }
    }
};

struct Shm : Object {
    void request(Msg& m) override {
        if (m.opcode != 0) return;
        const uint32_t nid = m.u32();
        const int fd = m.fd();
        const int32_t size = m.i32();
        if (!m.ok) {
            if (fd >= 0) close(fd);
            client->error(id, 1, "bad create_pool");
            return;
        }
        ShmPool* pool = client->add<ShmPool>(nid, 1);
        if (!pool) {
            close(fd);
            return;
        }
        pool->mem->fd = fd;
        if (size <= 0 || !pool->mem->map((size_t)size)) client->error(id, 2, "cannot map shm pool");
    }
    void announce() {
        for (uint32_t f : {kShmArgb8888, kShmXrgb8888, kShmAbgr8888, kShmXbgr8888}) client->event(id, 0).u32(f);
    }
};

// android_wlegl: the hwcomposer sends each gralloc buffer's native
// handle. The guest's GPU gralloc (gralloc_gpu.c) makes goldfish
// cb_handle_t ones, whose host handle is the GPU resource id.
constexpr uint32_t kCbMagic = 0xABFABF05u;
constexpr size_t kCbInts = 17, kCbWidthInt = 3, kCbHeightInt = 4, kCbMagicInt = 7, kCbHostHandleInt = 8,
                 kCbFormatInt = 9;

// Inverse of hwcomposer.waydroid's hwc_transform_to_buffer_transform(0..7):
// maps wl_output_transform (0..7) back to Android HAL_TRANSFORM_* (0..7).
constexpr uint32_t wl_transform_to_hal(int32_t wl_transform) {
    constexpr uint32_t kTable[8] = {0u, 4u, 3u, 7u, 2u, 6u, 1u, 5u};
    return (wl_transform >= 0 && wl_transform < 8) ? kTable[wl_transform] : 0u;
}

struct WleglHandle : Object {
    int32_t num_fds = 0;
    std::vector<int32_t> ints;
    std::vector<int> fds;
    ~WleglHandle() override {
        for (int f : fds) close(f);
    }
    void request(Msg& m) override {
        if (m.opcode == 0) { // add_fd
            const int f = m.fd();
            if (!m.ok) return;
            if ((int32_t)fds.size() >= num_fds) {
                close(f);
                client->error(id, 0, "too many fds");
                return;
            }
            fds.push_back(f);
        } else if (m.opcode == 1) {
            client->destroy(id);
        }
    }
};

struct Wlegl : Object {
    void request(Msg& m) override {
        if (m.opcode == 0) { // create_handle
            const uint32_t nid = m.u32();
            const int32_t num_fds = m.i32();
            std::vector<int32_t> ints = m.ints();
            if (!m.ok) return;
            if (num_fds < 0 || num_fds > 4) {
                client->error(id, 1, "bad fd count");
                return;
            }
            if (WleglHandle* h = client->add<WleglHandle>(nid, 1)) {
                h->num_fds = num_fds;
                h->ints = std::move(ints);
            }
        } else if (m.opcode == 1) { // create_buffer
            const uint32_t nid = m.u32();
            const int32_t w = m.i32(), h = m.i32(), stride = m.i32(), format = m.i32();
            m.i32(); // usage
            WleglHandle* handle = client->get<WleglHandle>(m.u32());
            if (!m.ok) return;
            if (!handle || (int32_t)handle->fds.size() != handle->num_fds || handle->ints.size() < kCbInts ||
                (uint32_t)handle->ints[kCbMagicInt] != kCbMagic || handle->ints[kCbHostHandleInt] == 0) {
                client->error(id, 0, "not a GPU gralloc buffer");
                return;
            }
            if (Buffer* b = client->add<Buffer>(nid, 1)) {
                const uint32_t cb_w = (uint32_t)handle->ints[kCbWidthInt];
                const uint32_t cb_h = (uint32_t)handle->ints[kCbHeightInt];
                const uint32_t cb_fmt = (uint32_t)handle->ints[kCbFormatInt];
                const bool cb_dims_valid = cb_w > 0 && cb_w <= 16384 && cb_h > 0 && cb_h <= 16384;
                b->width = cb_dims_valid ? (int32_t)cb_w : w;
                b->height = cb_dims_valid ? (int32_t)cb_h : h;
                b->stride = stride;
                b->format = (cb_dims_valid && cb_fmt) ? cb_fmt : (uint32_t)format;
                b->gpu_resource = (uint32_t)handle->ints[kCbHostHandleInt];
                b->last_used_seq = client->next_buffer_use();
                b->fds = std::move(handle->fds);
                handle->fds.clear();
                if (!b->fds.empty()) client->note_gpu_fd_buffer(+1);
                client->trim_idle_gpu_buffers();
            }
        }
    }
};

struct XdgSurface;
struct Toplevel;

struct Surface : Object {
    uint32_t pending_buffer = 0;
    bool pending_attach = false;
    int32_t pending_wl_transform = 0;
    std::vector<uint32_t> pending_frames, pending_feedback;
    uint32_t current_seq = 0;
    XdgSurface* xdg = nullptr;
    bool initial_commit_done = false;

    void request(Msg& m) override;
    void commit();
    ~Surface() override;
};

struct Feedback : Object {
    void request(Msg&) override {}
};

struct Presentation : Object {
    void request(Msg& m) override {
        if (m.opcode == 0) {
            client->destroy(id);
        } else if (m.opcode == 1) {
            auto* s = client->get<Surface>(m.u32());
            const auto nid = m.u32();
            if (!s || !m.ok || s->pending_feedback.size() >= 16) { m.ok = false; return; }
            if (client->add<Feedback>(nid, 1)) s->pending_feedback.push_back(nid);
        }
    }
};

struct Toplevel : Object {
    XdgSurface* xdg = nullptr;
    void request(Msg& m) override {
        if (m.opcode == 0) client->destroy(id); // the rest (title, app id, maximize, ...) is ignored
    }
    ~Toplevel() override;
};

struct XdgSurface : Object {
    Surface* surface = nullptr;
    Toplevel* toplevel = nullptr;
    bool configured = false;

    void request(Msg& m) override;
    void configure() {
        FrameSink* sink = client->server()->sink();
        if (toplevel) {
            const uint32_t states[2] = {1 /*maximized*/, 4 /*activated*/};
            client->event(toplevel->id, 0).i32((int32_t)sink->width()).i32((int32_t)sink->height()).arr(states, sizeof states);
        }
        client->event(id, 0).u32(client->next_serial());
        configured = true;
    }
    ~XdgSurface() override;
};

// Each side forgets the other when either goes away first
Surface::~Surface() {
    if (xdg) xdg->surface = nullptr;
    client->supersede(id);
}
Toplevel::~Toplevel() {
    if (xdg) xdg->toplevel = nullptr;
}
XdgSurface::~XdgSurface() {
    if (surface) surface->xdg = nullptr;
    if (toplevel) toplevel->xdg = nullptr;
}

// A popup gets its configure and is never shown
struct Positioner : Object {
    void request(Msg& m) override {
        if (m.opcode == 0) client->destroy(id);
    }
};

struct Popup : Object {
    void request(Msg& m) override {
        if (m.opcode == 0) client->destroy(id);
    }
};

void Surface::request(Msg& m) {
    switch (m.opcode) {
    case 0:
        for (auto cb : pending_feedback) client->discard(cb);
        client->destroy(id);
        break;
    case 1: // attach
        pending_buffer = m.u32();
        m.i32();
        m.i32();
        pending_attach = true;
        break;
    case 3: { // frame
        const uint32_t cb = m.u32();
        if (m.ok && client->add<Callback>(cb, 1)) pending_frames.push_back(cb);
        break;
    }
    case 6: commit(); break;
    case 7: { // set_buffer_transform
        const int32_t t = m.i32();
        if (m.ok) pending_wl_transform = t;
        break;
    }
    default: break; // damage, regions, scale, damage_buffer
    }
}

void Surface::commit() {
    if (xdg && !initial_commit_done) {
        initial_commit_done = true;
        if (!xdg->configured) xdg->configure();
    }
    if (pending_attach) {
        pending_attach = false;
        uint32_t seq = 0;
        Buffer* b = pending_buffer ? client->get<Buffer>(pending_buffer) : nullptr;
        if (b && xdg && xdg->toplevel) {
            if (b->gpu_resource) {
                b->last_used_seq = client->next_buffer_use();
                client->drain_sync_readable();
                const int acquire_fd = client->take_pending_acquire_fence(b->gpu_resource);
                FrameSink* sink = client->server()->sink();
                const uint32_t next_seq = sink->next_gpu_seq();
                const bool forwarded_acquire = client->notify_gpu_fence(next_seq, acquire_fd);
                const uint32_t xform =
                    wl_transform_to_hal(pending_wl_transform) |
                    (forwarded_acquire ? kGpuTransformHasAcquireFence : 0u);
                sink->gpu_frame(b->gpu_resource, (uint32_t)b->width, (uint32_t)b->height, b->format,
                                xform);
                seq = sink->gpu_seq();
                client->count_frame();
            } else if (const uint8_t* px = b->pixels()) {
                client->server()->sink()->frame(px, (uint32_t)b->width, (uint32_t)b->height, (uint32_t)b->stride, b->format);
                client->count_frame();
            }
        }
        // Pixels are copied, the client may reuse the buffer right away. A
        // GPU buffer is shown as it is: it goes back once the host shows a
        // later frame, or the client would draw into what is on screen.
        if (b && b->gpu_resource) client->hold(id, b->id, b->gpu_resource, seq);
        else client->supersede(id);
        if (b && !b->gpu_resource) client->event(b->id, 0);
        current_seq = seq;
    }
    // Waydroid may request feedback between the layer commit and the
    // final (state-only) window commit. Both refer to the same buffer.
    for (auto cb : pending_feedback) client->feedback(cb, current_seq);
    pending_feedback.clear();
    const uint32_t t = now_ms();
    for (uint32_t cb : pending_frames)
        if (Callback* c = client->get<Callback>(cb)) c->done(t);
    pending_frames.clear();
}

void XdgSurface::request(Msg& m) {
    switch (m.opcode) {
    case 0: client->destroy(id); break;
    case 1: { // get_toplevel
        const uint32_t nid = m.u32();
        if (!m.ok) return;
        if (Toplevel* t = client->add<Toplevel>(nid, version)) {
            t->xdg = this;
            toplevel = t;
        }
        break;
    }
    case 2: { // get_popup
        const uint32_t nid = m.u32();
        if (!m.ok) return;
        if (Popup* p = client->add<Popup>(nid, version)) {
            client->event(p->id, 0).i32(0).i32(0).i32(1).i32(1); // xdg_popup.configure
            client->event(id, 0).u32(client->next_serial());
        }
        break;
    }
    default: break; // set_window_geometry, ack_configure
    }
}

struct WmBase : Object {
    void request(Msg& m) override {
        switch (m.opcode) {
        case 0: client->destroy(id); break;
        case 1: client->add<Positioner>(m.u32(), version); break;
        case 2: { // get_xdg_surface
            const uint32_t nid = m.u32();
            Surface* s = client->get<Surface>(m.u32());
            if (!m.ok) return;
            if (!s) {
                client->error(id, 0, "get_xdg_surface on a non-surface");
                return;
            }
            if (XdgSurface* x = client->add<XdgSurface>(nid, version)) {
                x->surface = s;
                s->xdg = x;
            }
            break;
        }
        default: break; // pong
        }
    }
};

struct Compositor : Object {
    void request(Msg& m) override {
        const uint32_t nid = m.u32();
        if (!m.ok) return;
        if (m.opcode == 0) client->add<Surface>(nid, version);
        else if (m.opcode == 1) client->add<Region>(nid, version);
    }
};

struct Output : Object {
    void request(Msg& m) override {
        if (m.opcode == 0) client->destroy(id);
    }
    void announce() {
        FrameSink* sink = client->server()->sink();
        const int32_t w = (int32_t)sink->width(), h = (int32_t)sink->height();
        // geometry: x, y, physical mm (about 400 dpi), subpixel unknown, make, model, normal transform
        client->event(id, 0).i32(0).i32(0).i32(w * 254 / 4000).i32(h * 254 / 4000).i32(0).str("Wayondroid").str("vinefb").i32(0);
        client->event(id, 1).u32(0x3 /*current|preferred*/).i32(w).i32(h).i32((int32_t)client->server()->refresh_mhz());
        if (version >= 2) {
            client->event(id, 3).i32(1);
            client->event(id, 2);
        }
    }
};

struct InputDevice : Object {
    enum Kind { Pointer, Keyboard, Touch };
    Kind kind = Pointer;
    uint32_t entered = 0; // keyboard: surface it entered
    void request(Msg& m) override {
        // wl_pointer.release is opcode 1, keyboard/touch release opcode 0
        if (m.opcode == 1 || (m.opcode == 0 && kind != Pointer)) client->destroy(id);
    }
    void keymap() {
        // No keymap: the hwcomposer reads evdev codes as they are
        const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) client->event(id, 0).u32(0 /*no_keymap*/).fd(fd).u32(0);
        if (version >= 4) client->event(id, 5).i32(0).i32(0); // repeat_info: no repeat
    }
};

constexpr uint32_t kSeatKeyboard = 2, kSeatTouch = 4;

struct Seat : Object {
    void request(Msg& m) override {
        if (m.opcode <= 2) {
            InputDevice* d = client->add<InputDevice>(m.u32(), version);
            if (!d) return;
            d->kind = (InputDevice::Kind)m.opcode;
            if (d->kind == InputDevice::Keyboard) d->keymap();
        } else if (m.opcode == 3) {
            client->destroy(id);
        }
    }
    void announce() {
        client->event(id, 0).u32(kSeatKeyboard | kSeatTouch);
        if (version >= 2) client->event(id, 1).str("seat0");
    }
};

struct Registry : Object {
    void request(Msg& m) override {
        if (m.opcode != 0) return;
        const uint32_t name = m.u32();
        const std::string iface = m.str();
        const uint32_t want = m.u32();
        const uint32_t nid = m.u32();
        if (!m.ok) return;
        if (name == 0 || name >= G_COUNT || iface != kGlobals[name].interface || want == 0 || want > kGlobals[name].version) {
            client->error(id, 0, "bad bind of " + iface);
            return;
        }
        switch (name) {
        case G_COMPOSITOR: client->add<Compositor>(nid, want); break;
        case G_SHM:
            if (Shm* s = client->add<Shm>(nid, want)) s->announce();
            break;
        case G_WM_BASE: client->add<WmBase>(nid, want); break;
        case G_OUTPUT:
            if (Output* o = client->add<Output>(nid, want)) o->announce();
            break;
        case G_SEAT:
            if (Seat* s = client->add<Seat>(nid, want)) s->announce();
            break;
        case G_WLEGL: client->add<Wlegl>(nid, want); break;
        case G_PRESENTATION:
            if (client->add<Presentation>(nid, want)) client->event(nid, 0).u32(CLOCK_MONOTONIC);
            break;
        }
    }
    void announce() {
        for (uint32_t g = 1; g < G_COUNT; ++g) client->event(id, 0).u32(g).str(kGlobals[g].interface).u32(kGlobals[g].version);
    }
};

struct DisplayObj : Object {
    void request(Msg& m) override {
        const uint32_t nid = m.u32();
        if (!m.ok) return;
        if (m.opcode == 0) { // sync
            if (Callback* c = client->add<Callback>(nid, 1)) c->done(client->next_serial());
        } else if (m.opcode == 1) { // get_registry
            if (Registry* r = client->add<Registry>(nid, 1)) r->announce();
        }
    }
};

// ---- input ------------------------------------------------------------

uint32_t Client::toplevel_surface() const {
    for (const auto& [oid, obj] : objects_) {
        const auto* s = dynamic_cast<const Surface*>(obj.get());
        if (s && s->xdg && s->xdg->toplevel && s->initial_commit_done) return oid;
    }
    return 0;
}

void Client::deliver(const InputEvent& e) {
    const uint32_t surface = toplevel_surface();
    if (!surface) return;
    FrameSink* sink = server_->sink();
    auto fixed = [](double v) { return (int32_t)(v * 256.0); };
    const int32_t x = fixed(e.x * sink->width()), y = fixed(e.y * sink->height());
    const uint32_t t = now_ms();
    for (const auto& [oid, obj] : objects_) {
        auto* d = dynamic_cast<InputDevice*>(obj.get());
        if (!d) continue;
        if (d->kind == InputDevice::Touch) {
            switch (e.kind) {
            case InputEvent::TouchDown: event(oid, 0).u32(next_serial()).u32(t).u32(surface).i32(e.id).i32(x).i32(y); break;
            case InputEvent::TouchUp: event(oid, 1).u32(next_serial()).u32(t).i32(e.id); break;
            case InputEvent::TouchMotion: event(oid, 2).u32(t).i32(e.id).i32(x).i32(y); break;
            case InputEvent::TouchFrame: event(oid, 3); break;
            case InputEvent::TouchCancel: event(oid, 4); break;
            case InputEvent::Key: break;
            }
        } else if (d->kind == InputDevice::Keyboard && e.kind == InputEvent::Key) {
            if (d->entered != surface) {
                event(oid, 1).u32(next_serial()).u32(surface).arr(nullptr, 0);
                d->entered = surface;
            }
            event(oid, 3).u32(next_serial()).u32(t).u32(e.key).u32(e.down ? 1 : 0);
        }
    }
    flush();
}

// ---- connection -------------------------------------------------------

Client::Client(Server* server, int fd) : server_(server), fd_(fd) {
    add<DisplayObj>(kDisplayId, 1);
}

bool Client::on_readable() {
    uint8_t buf[kMaxMessage];
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * kMaxFds)];
    iovec iov{buf, sizeof buf};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = ctrl;
    mh.msg_controllen = sizeof ctrl;
    const ssize_t n = recvmsg(fd_, &mh, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    for (cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const int* fds = reinterpret_cast<const int*>(CMSG_DATA(c));
        for (size_t i = 0; i < count; ++i) in_fds_.push_back(fds[i]);
    }
    if (n == 0) return false;
    in_.insert(in_.end(), buf, buf + n);

    size_t pos = 0;
    while (!broken_ && in_.size() - pos >= 8) {
        uint32_t id, word;
        memcpy(&id, &in_[pos], 4);
        memcpy(&word, &in_[pos + 4], 4);
        const size_t size = word >> 16;
        if (size < 8 || size % 4) {
            error(kDisplayId, 1, "bad message size");
            break;
        }
        if (in_.size() - pos < size) break;
        dispatch(id, (uint16_t)(word & 0xffff), &in_[pos + 8], size - 8);
        reap();
        pos += size;
    }
    in_.erase(in_.begin(), in_.begin() + (ptrdiff_t)pos);
    return flush() && !broken_;
}

void Client::dispatch(uint32_t id, uint16_t opcode, const uint8_t* body, size_t len) {
    auto it = objects_.find(id);
    if (it == objects_.end()) {
        // Requests on an object the client already destroyed are harmless
        return;
    }
    Msg m{this, id, opcode, body, body + len};
    it->second->request(m);
    if (!m.ok && !broken_) error(id, 1, "malformed request " + std::to_string(opcode));
}

bool Client::flush() {
    size_t sent = 0;
    while (sent < out_.size()) {
        iovec iov{out_.data() + sent, out_.size() - sent};
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * kMaxFds)];
        const size_t nfds = std::min(out_fds_.size(), kMaxFds);
        if (nfds) {
            mh.msg_control = ctrl;
            mh.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
            cmsghdr* c = CMSG_FIRSTHDR(&mh);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
            memcpy(CMSG_DATA(c), out_fds_.data(), sizeof(int) * nfds);
        }
        const ssize_t n = sendmsg(fd_, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) break;
            return false;
        }
        for (size_t i = 0; i < nfds; ++i) close(out_fds_[i]);
        out_fds_.erase(out_fds_.begin(), out_fds_.begin() + (ptrdiff_t)nfds);
        sent += (size_t)n;
    }
    out_.erase(out_.begin(), out_.begin() + (ptrdiff_t)sent);
    return true;
}

// ---- server -----------------------------------------------------------

Server::Server(FrameSink* sink, Log log) : sink_(sink), log_(std::move(log)) {
    if (pipe2(wake_, O_CLOEXEC | O_NONBLOCK) != 0) wake_[0] = wake_[1] = -1;
}

Server::~Server() {
    for (auto& pf : pending_fences_) signal_and_close_fence(pf.fd);
    pending_fences_.clear();
    for (auto& pa : pending_acquires_) {
        if (pa.fd >= 0) close(pa.fd);
    }
    pending_acquires_.clear();
    clients_.clear();
    for (auto& s : syncs_) close(s.fd);
    if (sync_fd_ >= 0) {
        close(sync_fd_);
        unlink(sync_path_.c_str());
    }
    for (auto& in : inputs_) close(in.fd);
    if (input_fd_ >= 0) {
        close(input_fd_);
        unlink(input_path_.c_str());
    }
    if (listen_fd_ >= 0) {
        close(listen_fd_);
        unlink(path_.c_str());
    }
    for (int f : wake_)
        if (f >= 0) close(f);
}

bool Server::listen(const std::string& path, std::string* error) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    if (path.size() >= sizeof sa.sun_path) {
        if (error) *error = "socket path too long: " + path;
        return false;
    }
    memcpy(sa.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        if (error) *error = std::string("socket: ") + strerror(errno);
        return false;
    }
    unlink(path.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd, 8) != 0) {
        if (error) *error = "listen on " + path + ": " + strerror(errno);
        close(fd);
        return false;
    }
    listen_fd_ = fd;
    path_ = path;

    // Companion event-driven GPU release barrier socket for guest HWC DEVICE passthrough.
    const std::string spath = path + ".sync";
    if (spath.size() < sizeof sa.sun_path) {
        sockaddr_un ssa{};
        ssa.sun_family = AF_UNIX;
        memcpy(ssa.sun_path, spath.c_str(), spath.size() + 1);
        const int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (sfd >= 0) {
            unlink(spath.c_str());
            if (bind(sfd, reinterpret_cast<sockaddr*>(&ssa), sizeof ssa) == 0 && ::listen(sfd, 4) == 0) {
                sync_fd_ = sfd;
                sync_path_ = spath;
            } else {
                close(sfd);
            }
        }
    }
    return true;
}

void Server::accept_client() {
    const int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    auto owned = std::make_unique<Client>(this, fd);
    auto* client = owned.get();
    client->socket_key = port_.watch(fd, EPOLLIN, [this, client](uint32_t events) { service(client, events); });
    if (!client->socket_key) return;
    clients_.push_back(std::move(owned));
    log("wayland client connected");
}

bool Server::listen_input(const std::string& path, std::string* error) {
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    // Publish only after listen(). A subscriber observing the rename can
    // connect immediately, without a timer between bind and listen.
    const std::string staging = path + ".new";
    if (staging.size() >= sizeof sa.sun_path) {
        if (error) *error = "socket path too long: " + path;
        return false;
    }
    memcpy(sa.sun_path, staging.c_str(), staging.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        if (error) *error = std::string("socket: ") + strerror(errno);
        return false;
    }
    unlink(staging.c_str());
    if (bind(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || ::listen(fd, 4) != 0 ||
        rename(staging.c_str(), path.c_str()) != 0) {
        if (error) *error = "listen on " + path + ": " + strerror(errno);
        unlink(staging.c_str());
        close(fd);
        return false;
    }
    input_fd_ = fd;
    input_path_ = path;
    return true;
}

bool Server::watching() const {
    return std::any_of(inputs_.begin(), inputs_.end(), [](const auto& c) { return c.watch; });
}

bool Server::is_gpu_resource_held(uint32_t resource) const {
    if (!resource) return false;
    for (const auto& client : clients_) {
        if (client->is_resource_held(resource)) return true;
    }
    return false;
}

static bool reply_sync_resource(int fd, uint32_t resource) {
    ssize_t n;
    do { n = send(fd, &resource, sizeof resource, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof resource;
}

void Server::register_release_fence(uint32_t resource, int fd, bool pre_commit) {
    if (fd < 0) return;
    if (!resource || !watching()) {
        signal_and_close_fence(fd);
        return;
    }
    if (!pre_commit) {
        for (auto it = clients_.rbegin(); it != clients_.rend(); ++it) {
            if ((*it)->attach_release_fence(resource, fd)) return;
        }
    }
    // Pre-commit registration (or wayland-0.sync arriving slightly ahead of
    // wayland-0's wl_surface.commit): hold until Client::hold() adopts it.
    if (pending_fences_.size() >= 16) {
        signal_and_close_fence(pending_fences_.front().fd);
        pending_fences_.erase(pending_fences_.begin());
    }
    pending_fences_.push_back({resource, fd, now_ms()});
    if (!pending_fence_key_) {
        pending_fence_key_ = port_.at(CompletionPort::now() + kHoldMaxMs, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
}

void Server::register_acquire_fence(uint32_t resource, int fd) {
    if (fd < 0) return;
    if (!resource || !watching()) {
        close(fd);
        return;
    }
    // Replace any older unclaimed acquire fence for the same resource.
    for (auto& pa : pending_acquires_) {
        if (pa.resource == resource) {
            if (pa.fd >= 0) close(pa.fd);
            pa.fd = fd;
            pa.since_ms = now_ms();
            return;
        }
    }
    if (pending_acquires_.size() >= 16) {
        if (pending_acquires_.front().fd >= 0) close(pending_acquires_.front().fd);
        pending_acquires_.erase(pending_acquires_.begin());
    }
    pending_acquires_.push_back({resource, fd, now_ms()});
    if (!pending_fence_key_) {
        pending_fence_key_ = port_.at(CompletionPort::now() + kHoldMaxMs, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
}

int Server::take_pending_acquire_fence(uint32_t resource) {
    if (!resource || pending_acquires_.empty()) return -1;
    int found = -1;
    for (size_t i = 0; i < pending_acquires_.size(); ++i) {
        if (pending_acquires_[i].resource == resource) {
            found = pending_acquires_[i].fd;
            pending_acquires_.erase(pending_acquires_.begin() + (ptrdiff_t)i);
            break;
        }
    }
    if (pending_fences_.empty() && pending_acquires_.empty() && pending_fence_key_) {
        port_.cancel(pending_fence_key_);
        pending_fence_key_ = 0;
    }
    return found;
}

void Server::drain_sync_readable() {
    for (auto it = syncs_.begin(); it != syncs_.end();) {
        if (!read_sync(*it)) {
            port_.cancel(it->key);
            close(it->fd);
            it = syncs_.erase(it);
        } else {
            ++it;
        }
    }
}

void Server::take_pending_fences(uint32_t resource, std::vector<int>* out) {
    if (!resource || !out || pending_fences_.empty()) return;
    for (size_t i = 0; i < pending_fences_.size();) {
        if (pending_fences_[i].resource == resource) {
            out->push_back(pending_fences_[i].fd);
            pending_fences_.erase(pending_fences_.begin() + (ptrdiff_t)i);
        } else {
            ++i;
        }
    }
    if (pending_fences_.empty() && pending_acquires_.empty() && pending_fence_key_) {
        port_.cancel(pending_fence_key_);
        pending_fence_key_ = 0;
    }
}

void Server::service_sync_waiters() {
    const bool detached = !watching();
    const uint32_t now = now_ms();
    int next_wait = -1;
    for (size_t i = 0; i < pending_fences_.size();) {
        const auto& pf = pending_fences_[i];
        if (detached || now - pf.since_ms >= kHoldMaxMs) {
            signal_and_close_fence(pf.fd);
            pending_fences_.erase(pending_fences_.begin() + (ptrdiff_t)i);
        } else {
            const int left = (int)(kHoldMaxMs - (now - pf.since_ms));
            if (next_wait < 0 || left < next_wait) next_wait = left;
            ++i;
        }
    }
    for (size_t i = 0; i < pending_acquires_.size();) {
        const auto& pa = pending_acquires_[i];
        if (detached || now - pa.since_ms >= kHoldMaxMs) {
            if (pa.fd >= 0) close(pa.fd);
            pending_acquires_.erase(pending_acquires_.begin() + (ptrdiff_t)i);
        } else {
            const int left = (int)(kHoldMaxMs - (now - pa.since_ms));
            if (next_wait < 0 || left < next_wait) next_wait = left;
            ++i;
        }
    }
    if (pending_fence_key_) {
        port_.cancel(pending_fence_key_);
        pending_fence_key_ = 0;
    }
    if (next_wait >= 0) {
        pending_fence_key_ = port_.at(CompletionPort::now() + next_wait, [this] {
            pending_fence_key_ = 0;
            service_sync_waiters();
        });
    }
    for (auto it = syncs_.begin(); it != syncs_.end();) {
        if (it->waiting_resource != 0 && (detached || !is_gpu_resource_held(it->waiting_resource))) {
            const uint32_t res = it->waiting_resource;
            it->waiting_resource = 0;
            if (!reply_sync_resource(it->fd, res)) {
                port_.cancel(it->key);
                close(it->fd);
                it = syncs_.erase(it);
                continue;
            }
        }
        ++it;
    }
}

void Server::accept_sync() {
    const int fd = accept4(sync_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    auto it = syncs_.insert(syncs_.end(), SyncConn{fd});
    it->key = port_.watch(fd, EPOLLIN, [this, it](uint32_t events) {
        if (!(events & EPOLLIN) || !read_sync(*it)) {
            port_.cancel(it->key);
            close(it->fd);
            syncs_.erase(it);
        }
    });
    if (!it->key) { close(fd); syncs_.erase(it); }
}

bool Server::read_sync(SyncConn& c) {
    for (;;) {
        iovec iov{c.buf + c.have, sizeof c.buf - c.have};
        alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int) * 4)]{};
        msghdr mh{};
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctrl;
        mh.msg_controllen = sizeof ctrl;
        const ssize_t n = recvmsg(c.fd, &mh, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        int fd0 = -1;
        int fd1 = -1;
        if (n >= 0) {
            for (cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
                if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
                const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const int* fds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                for (size_t i = 0; i < count; ++i) {
                    if (fd0 < 0) fd0 = fds[i];
                    else if (fd1 < 0) fd1 = fds[i];
                    else close(fds[i]);
                }
            }
        }
        auto drop_fds = [&] {
            if (fd0 >= 0) close(fd0);
            if (fd1 >= 0) close(fd1);
        };
        if (n < 0) {
            drop_fds();
            return errno == EAGAIN || errno == EINTR;
        }
        if (n == 0) {
            drop_fds();
            return false;
        }
        c.have += (size_t)n;
        if (c.have < sizeof c.buf) {
            // Partial 4-byte message; do not hold unassociated fds.
            drop_fds();
            continue;
        }
        uint32_t raw_word = 0;
        memcpy(&raw_word, c.buf, sizeof raw_word);
        c.have = 0;
        const bool acquire_only = (raw_word & kSyncAcquireOnlyBit) != 0;
        const bool pre_commit = (raw_word & kSyncPreCommitBit) != 0;
        const uint32_t resource = raw_word & kSyncResourceMask;
        if (acquire_only) {
            if (fd0 >= 0) register_acquire_fence(resource, fd0);
            if (fd1 >= 0) close(fd1);
        } else if (fd0 >= 0) {
            // Asynchronous eventfd release fence (+ optional GPU acquire sync_file).
            register_release_fence(resource, fd0, pre_commit);
            if (fd1 >= 0) register_acquire_fence(resource, fd1);
        } else if (!resource || !watching() || !is_gpu_resource_held(resource)) {
            c.waiting_resource = 0;
            if (!reply_sync_resource(c.fd, resource)) return false;
        } else {
            c.waiting_resource = resource;
        }
    }
}

void Server::service_watchers() {
    for (size_t i = clients_.size(); i-- > 0;) service(clients_[i].get(), 0);
    service_sync_waiters();
}

void Server::accept_input() {
    const int fd = accept4(input_fd_, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) return;
    auto it = inputs_.insert(inputs_.end(), InputConn{fd, {}});
    it->key = port_.watch(fd, EPOLLIN, [this, it](uint32_t events) {
        if (!(events & EPOLLIN) || !read_input(*it)) {
            port_.cancel(it->key);
            close(it->fd);
            const bool watch = it->watch;
            inputs_.erase(it);
            if (watch) service_watchers();
            return;
        }
        if (it->watch) service_watchers();
    });
    if (!it->key) { close(fd); inputs_.erase(it); }
}

// The payload is just a doorbell. The release-published vinefb sequence
// (and host_shown_seq on the way back) remains the source of truth. A
// full socket already contains a wakeup, so bursts can safely coalesce.
static void notify_frame(int fd) {
    ssize_t n;
    do { n = send(fd, "F", 1, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
}

static bool notify_fence_record(int fd, uint32_t seq, int acquire_fd) {
    iovec iov{&seq, sizeof seq};
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(int))]{};
    msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (acquire_fd >= 0) {
        mh.msg_control = ctrl;
        mh.msg_controllen = sizeof ctrl;
        cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &acquire_fd, sizeof(int));
    }
    ssize_t n;
    do { n = sendmsg(fd, &mh, MSG_DONTWAIT | MSG_NOSIGNAL); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)sizeof seq;
}

bool Server::notify_gpu_fence(uint32_t seq, int acquire_fd) {
    if (acquire_fd < 0) return false;
    bool delivered = false;
    if (seq) {
        for (const auto& c : inputs_) {
            if (c.watch_fence && notify_fence_record(c.fd, seq, acquire_fd)) {
                delivered = true;
            }
        }
    }
    close(acquire_fd);
    return delivered;
}

void Server::frame_ready(bool skip_fence_watchers) {
    ++frames_;
    for (const auto& c : inputs_) {
        if (!c.watch) continue;
        if (c.watch_fence) {
            if (!skip_fence_watchers) notify_fence_record(c.fd, 0, -1);
        } else {
            notify_frame(c.fd);
        }
    }
}

bool Server::read_input(InputConn& c) {
    char buf[4096];
    const ssize_t n = read(c.fd, buf, sizeof buf);
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    if (n == 0) return false;
    c.buf.append(buf, (size_t)n);
    size_t start = 0;
    for (size_t nl; (nl = c.buf.find('\n', start)) != std::string::npos; start = nl + 1) {
        if (c.buf.compare(start, nl - start, "watch") == 0) {
            c.watch = true;
            c.watch_fence = false;
            notify_frame(c.fd); // cover commits between open and subscribe
            continue;
        }
        if (c.buf.compare(start, nl - start, "watch_fence") == 0) {
            c.watch = true;
            c.watch_fence = true;
            notify_fence_record(c.fd, 0, -1);
            continue;
        }
        if (c.watch) {
            // A missing or coalesced timing report cannot authorise reuse.
            // Buffer lifetime depends on the mapped release watermark.
            unsigned seq;
            unsigned long long ns;
            char trailing;
            if (nl > start && sscanf(c.buf.substr(start, nl - start).c_str(), "a %u %llu%c",
                                     &seq, &ns, &trailing) == 2 && seq && !(seq & 1u) &&
                sink_->gpu_shown_after(seq - 2)) {
                for (const auto& client : clients_) client->presented(seq, ns);
            }
            continue;
        }
        std::vector<InputEvent> evs;
        std::string error;
        if (!parse_input_line(c.buf.substr(start, nl - start), &evs, &error)) {
            log(error);
            continue;
        }
        for (const InputEvent& e : evs) inject(e);
    }
    c.buf.erase(0, start);
    return c.buf.size() < 65536;
}

Client* Server::focus() const {
    // The newest client with a toplevel: a restarted hwcomposer replaces the old one
    for (auto it = clients_.rbegin(); it != clients_.rend(); ++it)
        if ((*it)->toplevel_surface()) return it->get();
    return nullptr;
}

bool Server::inject(const InputEvent& e) {
    Client* c = focus();
    if (!c) return false;
    c->deliver(e);
    if (c->wants_write()) port_.update(c->socket_key, EPOLLIN | EPOLLOUT);
    return true;
}

void Server::service(Client* c, uint32_t events) {
    port_.cancel(c->release_key);
    c->release_key = 0;
    bool keep = (events & EPOLLIN) ? c->on_readable() : !(events & (EPOLLHUP | EPOLLERR));
    if (keep) {
        const int left = c->release_held(now_ms());
        c->trim_idle_gpu_buffers();
        if (left >= 0) c->release_key = port_.at(CompletionPort::now() + left, [this, c] { service(c, 0); });
        keep = (!c->wants_write() || c->flush()) &&
               port_.update(c->socket_key, c->wants_write() ? EPOLLIN | EPOLLOUT : EPOLLIN);
    }
    if (!keep) {
        port_.cancel(c->socket_key);
        port_.cancel(c->release_key);
        clients_.erase(std::find_if(clients_.begin(), clients_.end(), [c](auto& p) { return p.get() == c; }));
        log("wayland client gone");
    }
    service_sync_waiters();
}

bool Server::run() {
    if (!port_.watch(wake_[0], EPOLLIN, [this](uint32_t) { port_.stop(); })) return false;
    if (!port_.watch(listen_fd_, EPOLLIN, [this](uint32_t) { accept_client(); })) return false;
    if (sync_fd_ >= 0 && !port_.watch(sync_fd_, EPOLLIN, [this](uint32_t) { accept_sync(); })) return false;
    if (input_fd_ >= 0 && !port_.watch(input_fd_, EPOLLIN, [this](uint32_t) { accept_input(); })) return false;
    return port_.run();
}

void Server::stop() {
    if (wake_[1] >= 0) (void)!write(wake_[1], "x", 1);
}

} // namespace vine::wl
