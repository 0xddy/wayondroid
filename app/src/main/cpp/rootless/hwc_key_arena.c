#include "hwc_key_arena.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define KEY_ARENA_SLOTS_PER_CHUNK 8192u
#define KEY_ARENA_CHUNK_BYTES (KEY_ARENA_SLOTS_PER_CHUNK * VINE_HANDLE_KEY_SLOT_BYTES)

typedef struct key_arena_chunk {
    struct key_arena_chunk* next;
    uint8_t* base;
    size_t used_slots;
} key_arena_chunk_t;

static pthread_mutex_t g_arena_lock = PTHREAD_MUTEX_INITIALIZER;
static vine_device_key_cache_t g_device_keys;
static key_arena_chunk_t* g_key_arena = NULL;

static void* alloc_unique_handle_slot_locked(void) {
    if (!g_key_arena || g_key_arena->used_slots >= KEY_ARENA_SLOTS_PER_CHUNK) {
        key_arena_chunk_t* chunk = (key_arena_chunk_t*)calloc(1, sizeof(*chunk));
        if (!chunk) return NULL;
        void* mem = mmap(NULL, KEY_ARENA_CHUNK_BYTES, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            free(chunk);
            return NULL;
        }
        chunk->base = (uint8_t*)mem;
        chunk->used_slots = 0;
        chunk->next = g_key_arena;
        g_key_arena = chunk;
    }
    void* slot = g_key_arena->base + (g_key_arena->used_slots * VINE_HANDLE_KEY_SLOT_BYTES);
    ++g_key_arena->used_slots;
    return slot;
}

void vine_hwc_key_arena_reset(void) {
    pthread_mutex_lock(&g_arena_lock);
    memset(&g_device_keys, 0, sizeof(g_device_keys));
    pthread_mutex_unlock(&g_arena_lock);
}

const vine_native_handle_t* vine_hwc_key_arena_resolve(const vine_native_handle_t* src,
                                                       uint32_t host_handle,
                                                       void** new_slot_out) {
    *new_slot_out = NULL;
    if (!src || host_handle == 0) return src;
    pthread_mutex_lock(&g_arena_lock);
    void* slot = vine_device_key_find(&g_device_keys, host_handle);
    bool created = false;
    if (!slot) {
        slot = alloc_unique_handle_slot_locked();
        created = (slot != NULL);
    }
    const bool copied =
        slot && vine_copy_native_handle_to_slot(slot, VINE_HANDLE_KEY_SLOT_BYTES, src);
    pthread_mutex_unlock(&g_arena_lock);
    if (!copied) return src;
    if (created) *new_slot_out = slot;
    return (const vine_native_handle_t*)slot;
}

void vine_hwc_key_arena_commit(uint32_t host_handle, void* new_slot) {
    if (!new_slot || host_handle == 0) return;
    pthread_mutex_lock(&g_arena_lock);
    vine_device_key_insert(&g_device_keys, host_handle, new_slot);
    pthread_mutex_unlock(&g_arena_lock);
}
