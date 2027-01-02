#include "wl_internal.h"

#include <algorithm>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace vine::wl {

namespace {

// Global names in the registry, and what each one binds.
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

// Shared mapping of a wl_shm_pool, outlives the pool while buffers use it.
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

// ---- Wayland protocol objects -----------------------------------------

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

// Each side forgets the other when either goes away first.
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

// A popup gets its configure and is never shown.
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
        bool held_ml = false;
        if (b && xdg && xdg->toplevel) {
            if (b->gpu_resource) {
                b->last_used_seq = client->next_buffer_use();
                client->drain_sync_readable();
                FrameSink* sink = client->server()->sink();
                const uint32_t next_seq = sink->next_gpu_seq();
                PendingMultiLayerFrame ml;
                if (client->take_pending_multilayer(b->gpu_resource, &ml)) {
                    const uint32_t acq_mask =
                        client->notify_gpu_fences(next_seq, ml.acquire_fds, ml.count);
                    sink->gpu_frame_layers(ml.layers, ml.count, acq_mask);
                    seq = sink->gpu_seq();
                    client->count_frame();
                    client->hold_with_fences(id, b->id, b->gpu_resource, seq,
                                             std::move(ml.release_fds));
                    held_ml = true;
                } else {
                    const int acquire_fd = client->take_pending_acquire_fence(b->gpu_resource);
                    const bool forwarded_acquire = client->notify_gpu_fence(next_seq, acquire_fd);
                    const uint32_t xform =
                        wl_transform_to_hal(pending_wl_transform) |
                        (forwarded_acquire ? kGpuTransformHasAcquireFence : 0u);
                    sink->gpu_frame(b->gpu_resource, (uint32_t)b->width, (uint32_t)b->height,
                                    b->format, xform);
                    seq = sink->gpu_seq();
                    client->count_frame();
                }
            } else if (const uint8_t* px = b->pixels()) {
                client->server()->sink()->frame(px, (uint32_t)b->width, (uint32_t)b->height, (uint32_t)b->stride, b->format);
                client->count_frame();
            }
        }
        // Pixels are copied, the client may reuse the buffer right away. A
        // GPU buffer is shown as it is: it goes back once the host shows a
        // later frame, or the client would draw into what is on screen.
        if (!held_ml) {
            if (b && b->gpu_resource) client->hold(id, b->id, b->gpu_resource, seq);
            else client->supersede(id);
        }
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

} // namespace

Client::Client(Server* server, int fd) : server_(server), fd_(fd) {
    add<DisplayObj>(kDisplayId, 1);
}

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

} // namespace vine::wl
