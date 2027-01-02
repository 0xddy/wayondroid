// Guest side of the vinefb display contract, header only
#pragma once

#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace vinefb {

constexpr uint32_t kMagic = 0x31424656; // "VFB1"
constexpr uint32_t kVersion = 1;
constexpr uint32_t kHeaderSize = 4096; // v1 file layout, never passed as an mmap offset

constexpr uint32_t kGpuTransformMask = 7u;
constexpr uint32_t kGpuTransformHasAcquireFence = 0x100u;
constexpr uint32_t kGpuTransformHasLayers = 0x200u;
constexpr uint32_t kMaxLayers = 8u;
constexpr uint32_t kLayerTableOffset = 256u;

struct Layer {
    uint32_t resource;
    uint32_t buf_width;
    uint32_t buf_height;
    uint32_t format;
    int32_t  src_left;
    int32_t  src_top;
    int32_t  src_right;
    int32_t  src_bottom;
    int32_t  dst_left;
    int32_t  dst_top;
    int32_t  dst_right;
    int32_t  dst_bottom;
    uint32_t transform;
    uint32_t alpha;
    uint32_t flags;
    uint32_t reserved;
};
static_assert(sizeof(Layer) == 64, "vinefb::Layer must be 64 bytes");

struct LayerTable {
    uint32_t count;
    uint32_t acquire_mask;
    uint32_t reserved[14];
    Layer layers[kMaxLayers];
};
static_assert(sizeof(LayerTable) == 64 + kMaxLayers * 64, "vinefb::LayerTable size");
static_assert(kLayerTableOffset + sizeof(LayerTable) <= kHeaderSize, "LayerTable fits in 4KB header");

enum Format : uint32_t { RGBA_8888 = 0, BGRA_8888 = 1, RGB_565 = 2, RGBX_8888 = 3 };

struct Header {
    uint32_t magic, version, width, height, stride, format, data_offset, capacity;
    uint32_t frame_seq, frame_count;
    // Nonzero: the frame is the host GPU resource with this id (a
    // gfxstream ColorBuffer, gpu_format an Android HAL format), not the
    // pixels at data_offset
    uint32_t gpu_resource, gpu_width, gpu_height, gpu_format;
    // Written by the host: frame_seq of the newest gpu_resource frame on
    // screen. Older GPU buffers are free to draw into again.
    uint32_t host_shown_seq;
    // Android HAL_TRANSFORM_* / ANATIVEWINDOW_TRANSFORM_* bitmask (0..7)
    uint32_t gpu_transform;
};
static_assert(sizeof(Header) == 64, "Header is part of the guest ABI");

class Writer {
public:
    Writer() = default;
    ~Writer() { close(); }
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // Maps the file the host created at <instance>/shared/vinefb, visible in the guest as /vine/vinefb
    bool open(const char* path = "/vine/vinefb") {
        const int fd = ::open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) return false;
        struct stat st {};
        if (fstat(fd, &st) != 0 || st.st_size < (off_t)kHeaderSize) {
            ::close(fd);
            return false;
        }
        void* p = mmap(nullptr, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        ::close(fd);
        if (p == MAP_FAILED) return false;
        base_ = static_cast<uint8_t*>(p);
        size_ = (size_t)st.st_size;
        const Header* h = header();
        const bool ok = h->magic == kMagic && h->version == kVersion && h->data_offset == kHeaderSize &&
                        h->width && h->width <= 16384 && h->height && h->height <= 16384 &&
                        h->format <= RGBX_8888 && h->stride >= h->width * bpp(h->format) &&
                        (uint64_t)h->stride * h->height <= h->capacity &&
                        (uint64_t)h->data_offset + h->capacity <= size_;
        if (!ok) close();
        return ok;
    }

    void close() {
        if (base_) munmap(base_, size_);
        base_ = nullptr;
        size_ = 0;
    }

    bool is_open() const { return base_ != nullptr; }
    const Header* header() const { return reinterpret_cast<const Header*>(base_); }
    uint32_t width() const { return header()->width; }
    uint32_t height() const { return header()->height; }
    uint32_t format() const { return header()->format; }
    uint32_t frame_seq() const { return __atomic_load_n(&header()->frame_seq, __ATOMIC_RELAXED); }
    uint32_t next_gpu_seq() const { return base_ ? ((header()->frame_seq & ~1u) + 2u) : 0; }
    uint32_t host_shown_seq() const { return __atomic_load_n(&header()->host_shown_seq, __ATOMIC_ACQUIRE); }

    // Publishes one full frame, src_stride in bytes, a reader never sees a half-written frame
    bool present(const void* pixels, uint32_t src_stride) {
        if (!base_ || !pixels) return false;
        Header* h = hdr();
        const uint32_t row = h->width * bpp(h->format);
        if (src_stride < row) return false;
        const uint32_t base_seq = h->frame_seq & ~1u; // an odd value means an earlier write was cut short
        __atomic_store_n(&h->frame_seq, base_seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        uint8_t* dst = base_ + h->data_offset;
        const uint8_t* src = static_cast<const uint8_t*>(pixels);
        if (src_stride == h->stride) {
            memcpy(dst, src, (size_t)h->stride * h->height);
        } else {
            for (uint32_t y = 0; y < h->height; ++y) memcpy(dst + (size_t)y * h->stride, src + (size_t)y * src_stride, row);
        }
        h->gpu_resource = 0;
        h->gpu_transform = 0;
        layer_table()->count = 0;
        layer_table()->acquire_mask = 0;
        h->frame_count = h->frame_count + 1;
        __atomic_store_n(&h->frame_seq, base_seq + 2, __ATOMIC_RELEASE);
        return true;
    }

    // Publishes a frame that stays on the host GPU
    bool present_gpu(uint32_t resource, uint32_t width, uint32_t height, uint32_t format,
                     uint32_t transform = 0) {
        if (!base_ || !resource) return false;
        Header* h = hdr();
        const uint32_t base_seq = h->frame_seq & ~1u;
        __atomic_store_n(&h->frame_seq, base_seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        h->gpu_resource = resource;
        h->gpu_width = width;
        h->gpu_height = height;
        h->gpu_format = format;
        h->gpu_transform = transform & (kGpuTransformMask | kGpuTransformHasAcquireFence);
        layer_table()->count = 0;
        layer_table()->acquire_mask = 0;
        h->frame_count = h->frame_count + 1;
        __atomic_store_n(&h->frame_seq, base_seq + 2, __ATOMIC_RELEASE);
        return true;
    }

    // Publishes 1..kMaxLayers GPU overlay layers in the 4 KB header extension
    // while keeping v1 Header populated with layer 0 for backward compatibility.
    bool present_gpu_layers(const Layer* layers, uint32_t count, uint32_t acquire_mask = 0) {
        if (!base_ || !layers || count == 0 || count > kMaxLayers || !layers[0].resource) return false;
        Header* h = hdr();
        const uint32_t base_seq = h->frame_seq & ~1u;
        __atomic_store_n(&h->frame_seq, base_seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        LayerTable* tbl = layer_table();
        tbl->count = count;
        tbl->acquire_mask = acquire_mask;
        memset(tbl->reserved, 0, sizeof tbl->reserved);
        memcpy(tbl->layers, layers, count * sizeof(Layer));
        h->gpu_resource = layers[0].resource;
        h->gpu_width = layers[0].buf_width;
        h->gpu_height = layers[0].buf_height;
        h->gpu_format = layers[0].format;
        h->gpu_transform = (layers[0].transform & kGpuTransformMask) | kGpuTransformHasLayers |
                           (acquire_mask ? kGpuTransformHasAcquireFence : 0u);
        h->frame_count = h->frame_count + 1;
        __atomic_store_n(&h->frame_seq, base_seq + 2, __ATOMIC_RELEASE);
        return true;
    }

private:
    static uint32_t bpp(uint32_t format) { return format == RGB_565 ? 2u : 4u; }
    Header* hdr() { return reinterpret_cast<Header*>(base_); }
    LayerTable* layer_table() { return reinterpret_cast<LayerTable*>(base_ + kLayerTableOffset); }

    uint8_t* base_ = nullptr;
    size_t size_ = 0;
};

} // namespace vinefb
