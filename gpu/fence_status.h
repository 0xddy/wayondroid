// Shared-memory fence completion table between Gfxstream host and Mesa guest.
// Host exports SYNC_FD on tracked non-external VkFence submissions, watches
// completion with a per-device epoll thread (zero spinning), and advances
// per-slot monotonic completed_gen counters so guest vkGetFenceStatus /
// vkWaitForFences can observe completion without an IPC round-trip.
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

inline constexpr bool isSetupId(uint64_t id) {
    return (id & kSetupTagMask) == kSetupTag && (id & 0xFFFFFFFFULL) != 0;
}

inline constexpr uint32_t setupBlobId(uint64_t id) {
    return static_cast<uint32_t>(id & 0xFFFFFFFFULL);
}

inline constexpr uint64_t makeSetupId(uint32_t blobId) {
    return kSetupTag | static_cast<uint64_t>(blobId);
}

struct Header {
    uint32_t magic;
    uint32_t version;
    uint32_t capacity;
    std::atomic<uint32_t> flags;
    uint64_t reserved[6];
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
