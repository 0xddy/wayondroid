// Shared-memory fence completion table & async RPC contract between Gfxstream
// host and Mesa guest.
// - Host exports SYNC_FD on tracked non-external VkFence submissions, watches
//   completion with a per-device epoll thread (zero spinning), and advances
//   per-slot monotonic completed_gen counters so guest vkGetFenceStatus /
//   vkWaitForFences can observe completion without an IPC round-trip.
// - Host also assigns a globally unique 12-bit handle_prefix per VkDevice so
//   ordinary VkBuffer creations (with cached memory requirements) and tracked
//   VkFence resets can run asynchronously without blocking on a host reply.
#pragma once

#include <atomic>
#include <cstdint>

namespace gfxstream {
namespace fence_status {

static constexpr uint32_t kMagic = 0x4F444653u;  // 'ODFS'
static constexpr uint32_t kVersion = 1u;
static constexpr uint32_t kCapacity = 1020u;
static constexpr uint32_t kPageBytes = 16384u;

static constexpr uint32_t kFlagDeviceLost = 1u << 0;
static constexpr uint32_t kFlagNeedsStaging = 1u << 1;

// Bit 63 in completed_gen forces guest fallback to synchronous host RPC for
// this slot (e.g., if host export/import or submission failed).
static constexpr uint64_t kGenFallbackBit = uint64_t{1} << 63;
static constexpr uint64_t kGenMask = ~kGenFallbackBit;

// Setup sentinel sent via vkGetSemaphoreGOOGLE(device, VK_NULL_HANDLE, tag | blobId).
// Upper 32 bits never collide with 32-bit guest sync IDs (0) or the P27 probe (UINT64_MAX).
static constexpr uint64_t kSetupTagMask = 0xFFFFFFFF00000000ULL;
static constexpr uint64_t kSetupTag = 0xF57A000100000000ULL;

// Paired internal async opcodes strictly beyond OP_vkTraceAsyncGOOGLE (286553566).
static constexpr uint32_t kOpResetFencesAsync = 286553598u;
static constexpr uint32_t kOpCreateBufferAsync = 286553599u;
static constexpr uint32_t kOpBindBufferMemoryAsync = 286553600u;

// Must match BoxedHandleTypeTag::Tag_VkBuffer on the host (compile-time asserted).
static constexpr uint16_t kTagVkBuffer = 6u;
static constexpr uint32_t kAsyncBufferIndexBit = 0x80000000u;
static constexpr uint32_t kMaxAsyncBufferPrefix = 4095u;      // 12-bit device prefix (1..4095)
static constexpr uint32_t kMaxAsyncBufferLocalSeq = 0x7FFFFu;  // 524,287 async buffers per device

inline constexpr bool isSetupId(uint64_t id) {
    return (id & kSetupTagMask) == kSetupTag && (id & 0xFFFFFFFFULL) != 0;
}

inline constexpr uint32_t setupBlobId(uint64_t id) {
    return static_cast<uint32_t>(id & 0xFFFFFFFFULL);
}

inline constexpr uint64_t makeSetupId(uint32_t blobId) {
    return kSetupTag | static_cast<uint64_t>(blobId);
}

inline constexpr uint64_t makeAsyncBufferBoxedHandle(uint32_t prefix, uint32_t localSeq) {
    const uint32_t index = kAsyncBufferIndexBit | ((prefix & 0xFFFu) << 19) |
                           (localSeq & kMaxAsyncBufferLocalSeq);
    return (static_cast<uint64_t>(kTagVkBuffer) << 48) | (uint64_t{1} << 32) |
           static_cast<uint64_t>(index);
}

struct Header {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    std::atomic<uint32_t> flags;
    uint32_t handle_prefix;
    uint32_t pad0;
    std::atomic<uint64_t> completed_async_reset_seq;
    std::atomic<uint64_t> completed_async_buffer_seq;
    uint64_t reserved[3];
};
static_assert(sizeof(Header) == 64, "FenceStatus Header must be 64 bytes");

struct Slot {
    std::atomic<uint64_t> handle;
    std::atomic<uint64_t> completed_gen;
};
static_assert(sizeof(Slot) == 16, "FenceStatus Slot must be 16 bytes");

struct Page {
    Header header;
    Slot slots[kCapacity];
};
static_assert(sizeof(Page) == kPageBytes, "FenceStatus Page must be 16 KiB");

}  // namespace fence_status
}  // namespace gfxstream
