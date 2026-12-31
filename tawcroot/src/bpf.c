/* A small subset of the Linux map ABI for rootless Android. No guest
 * command is sent to the host BPF subsystem. A guest map fd names one
 * sparse file under run/bpf/objects. Pins in run/bpf/pins contain its
 * numeric id, so pinning doesn't depend on hard links being available.
 * Both directories are per boot. See also rootless_prep.cpp.
 *
 * Handler code uses only raw I/O, fixed-size records and path scratch.
 * Reopen per operation: flock on a descriptor shared by dup/fork would
 * not serialize its users. Never mmap a guest-truncatable file. */
#include <asm/unistd.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <sys/stat.h>
#include "bpf.h"
#include "errno_neg.h"
#include "io.h"
#include "namespace.h"
#include "path.h"
#include "path_scratch.h"
#include "raw_sys.h"
#include "sysnr.h"
#include "tawc_string.h"
#include "usercopy.h"

#define MAP_MAGIC 0x314d5042u
#define MAX_OBJECTS 512u
#define MAX_ENTRIES 65536u
#define MAX_KEY 256u
#define MAX_VALUE 4096u
#define MAX_BYTES (8u << 20)
#define PIN_PREFIX "/sys/fs/bpf/"
#define DIRECTORY (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

struct header {
    uint32_t magic, id, type, key, value, entries, flags;
    char name[BPF_OBJ_NAME_LEN];
};

static int pins_fd(void)
{
    for (size_t i = 0; i < tawcroot_n_binds; ++i) {
        const struct tawcroot_bind *b = &tawcroot_binds[i];
        if (b->active && !b->mount_id && tawc_streq(b->dst, "sys/fs/bpf"))
            return b->src_fd;
    }
    return -1;
}

static long read_exact(int fd, void *buf, size_t size, long offset)
{
    long n = tawc_pread64(fd, buf, size, offset);
    return n == (long)size ? 0 : n < 0 ? n : TAWC_EIO;
}

static long write_exact(int fd, const void *buf, size_t size, long offset)
{
    long n = TAWC_RAW(TAWC_SYS_pwrite64, fd, (long)buf, size, offset, 0, 0);
    return n == (long)size ? 0 : n < 0 ? n : TAWC_EIO;
}

/* An array stores just its values. A hash has one state byte per slot
 * (empty/live/deleted), followed by fixed key,value records. */
static long file_size(const struct header *h)
{
    if (h->magic != MAP_MAGIC || !h->key || !h->value || !h->entries ||
        h->key > MAX_KEY || h->value > MAX_VALUE || h->entries > MAX_ENTRIES)
        return TAWC_EINVAL;
    if (h->type == BPF_MAP_TYPE_ARRAY && h->key != 4) return TAWC_EINVAL;
    if (h->type == BPF_MAP_TYPE_LPM_TRIE &&
        (h->key <= 4 || !(h->flags & BPF_F_NO_PREALLOC))) return TAWC_EINVAL;
    if (h->type != BPF_MAP_TYPE_ARRAY && h->type != BPF_MAP_TYPE_HASH &&
        h->type != BPF_MAP_TYPE_LPM_TRIE)
        return TAWC_EOPNOTSUPP;
    long stride = h->value + (h->type == BPF_MAP_TYPE_ARRAY ? 0 : 1 + h->key);
    long size = sizeof *h + h->entries * stride;
    return size <= MAX_BYTES ? size : TAWC_E2BIG;
}

static long object(int dir, uint32_t id, int flags)
{
    char name[16];
    if (!id || id > MAX_OBJECTS) return TAWC_EINVAL;
    tawc_int_to_str(name, sizeof name, (int)id);
    return tawc_openat(dir, name, flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
}

static long create_map(int dir, struct header *h)
{
    long size = file_size(h);
    if (size < 0) return size;
    for (h->id = 1; h->id <= MAX_OBJECTS; ++h->id) {
        long fd = object(dir, h->id, O_RDWR | O_CREAT | O_EXCL);
        if (fd == TAWC_EEXIST) continue;
        if (fd < 0) return fd;
        long e = TAWC_RAW(TAWC_SYS_ftruncate, fd, size, 0, 0, 0, 0);
        if (!e) e = write_exact((int)fd, h, sizeof *h, 0);
        if (!e) return fd;
        tawc_close((int)fd);
        char name[16];
        tawc_int_to_str(name, sizeof name, (int)h->id);
        (void)TAWC_RAW(TAWC_SYS_unlinkat, dir, (long)name, 0, 0, 0, 0);
        return e;
    }
    return TAWC_ENOSPC;
}

/* A pin is an absolute bpffs name. Resolve one component at a time from
 * the startup bind. A guest symlink must never redirect a handler open. */
static long pin_file(int pins, char *path, int create)
{
    if (!tawc_starts_with(path, PIN_PREFIX)) return TAWC_EINVAL;
    char *part = path + sizeof PIN_PREFIX - 1;
    int dir = pins;
    long result = TAWC_EINVAL;
    for (unsigned depth = 0; depth < 16; ++depth) {
        char *p = part;
        while (*p && *p != '/') ++p;
        if (p == part || part[0] == '.' || p - part > 255) break;
        if (!*p) {
            int flags = create ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY;
            result = tawc_openat(dir, part, flags | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW, 0600);
            break;
        }
        *p = 0;
        long next = tawc_openat(dir, part, DIRECTORY, 0);
        if (next < 0) { result = next; break; }
        if (dir != pins) tawc_close(dir);
        dir = (int)next;
        part = p + 1;
    }
    if (dir != pins) tawc_close(dir);
    return result;
}

static long pin(int pins, char *path, uint32_t id)
{
    long fd = pin_file(pins, path, 1);
    if (fd < 0) return fd;
    long e = write_exact((int)fd, &id, sizeof id, 0);
    tawc_close((int)fd);
    return e;
}

static long get(int pins, int dir, char *path, uint32_t flags)
{
    if (flags && flags != BPF_F_RDONLY && flags != BPF_F_WRONLY) return TAWC_EINVAL;
    long fd = pin_file(pins, path, 0);
    if (fd < 0) return fd;
    uint32_t id;
    long e = read_exact((int)fd, &id, sizeof id, 0);
    tawc_close((int)fd);
    if (e) return e;
    return object(dir, id, flags == BPF_F_RDONLY ? O_RDONLY : flags == BPF_F_WRONLY ? O_WRONLY : O_RDWR);
}

static long lock_object(int dir, int fd, struct header *h)
{
    TAWCROOT_PATH_SCRATCH_AUTO(s);
    struct stat original, current;
    if (TAWC_RAW(TAWC_SYS_fstat, fd, (long)&original, 0, 0, 0, 0)) return TAWC_EBADF;
    if (!S_ISREG(original.st_mode)) return TAWC_EINVAL;
    char *path = s->buf[0];
    long end = tawcroot_proc_fd_to_host_path(fd, path, TAWCROOT_PATH_SCRATCH_SIZE);
    if (end <= 0) return TAWC_EINVAL;
    long pos = end;
    while (pos && path[pos - 1] != '/') --pos;
    if (end == pos || end - pos > 3) return TAWC_EINVAL;
    uint32_t id = 0;
    for (; pos < end; ++pos) {
        if (path[pos] < '0' || path[pos] > '9') return TAWC_EINVAL;
        id = id * 10 + path[pos] - '0';
    }
    long opened = object(dir, id, O_RDWR);
    if (opened < 0) return TAWC_EINVAL;
    long e = TAWC_RAW(TAWC_SYS_fstat, opened, (long)&current, 0, 0, 0, 0);
    if (!e && (current.st_dev != original.st_dev || current.st_ino != original.st_ino)) e = TAWC_EINVAL;
    if (!e) e = TAWC_RAW(__NR_flock, opened, 2 /*LOCK_EX*/, 0, 0, 0, 0);
    if (!e) e = read_exact((int)opened, h, sizeof *h, 0);
    if (!e && (h->id != id || file_size(h) != current.st_size)) e = TAWC_EINVAL;
    if (!e) return opened;
    tawc_close((int)opened);
    return e;
}

static long info(const struct header *h, const union bpf_attr *a, union bpf_attr *guest)
{
    struct bpf_map_info out = {
        .type = h->type, .id = h->id, .key_size = h->key, .value_size = h->value,
        .max_entries = h->entries, .map_flags = h->flags,
    };
    memcpy(out.name, h->name, sizeof out.name);
    uint32_t n = a->info.info_len;
    if (n > sizeof out) n = sizeof out;
    long e = n ? tawc_copy_to_guest((void *)(uintptr_t)a->info.info, &out, n) : 0;
    return e ? e : tawc_copy_to_guest(&guest->info.info_len, &n, sizeof n);
}

static long array_op(int fd, const struct header *h, int cmd, const union bpf_attr *a, char *buf)
{
    uint32_t i = 0;
    if (a->key || cmd != BPF_MAP_GET_NEXT_KEY) {
        if (tawc_copy_from_guest(&i, sizeof i, (void *)(uintptr_t)a->key)) return TAWC_EFAULT;
    }
    void *out = (void *)(uintptr_t)a->value;
    if (cmd == BPF_MAP_GET_NEXT_KEY) {
        i = !a->key || i >= h->entries ? 0 : i + 1;
        return i == h->entries ? TAWC_ENOENT : tawc_copy_to_guest(out, &i, sizeof i);
    }
    if (cmd == BPF_MAP_DELETE_ELEM) return TAWC_EINVAL;
    if (i >= h->entries) return cmd == BPF_MAP_UPDATE_ELEM ? TAWC_E2BIG : TAWC_ENOENT;
    long offset = sizeof *h + i * h->value;
    if (cmd == BPF_MAP_UPDATE_ELEM) {
        if (a->flags == BPF_NOEXIST) return TAWC_EEXIST;
        if (tawc_copy_from_guest(buf, h->value, out)) return TAWC_EFAULT;
        return write_exact(fd, buf, h->value, offset);
    }
    long e = read_exact(fd, buf, h->value, offset);
    return e ? e : tawc_copy_to_guest(out, buf, h->value);
}

/* LPM keys start with a native bit count, followed by network-order
 * bytes. Normalize unused bits for hash updates and exact deletion. */
static void mask_prefix(char *key, uint32_t bytes, uint32_t bits)
{
    uint32_t i = 4 + bits / 8;
    if (bits % 8) {
        key[i] = (char)((unsigned char)key[i] & (0xffu << (8 - bits % 8)));
        ++i;
    }
    memset(key + i, 0, bytes - i);
}

/* Scan occupied slots for the longest matching prefix. The Android
 * local network access map is small and normally empty. */
static long prefix_lookup(int fd, const struct header *h, uint32_t bits,
                          struct tawcroot_path_scratch *s, void *out)
{
    char *key = s->buf[0], *buf = s->buf[1], *states = s->buf[2];
    const long base = sizeof *h + h->entries, stride = h->key + h->value;
    long match = -1;
    uint32_t best = 0;
    for (uint32_t i = 0; i < h->entries;) {
        uint32_t n = h->entries - i;
        if (n > TAWCROOT_PATH_SCRATCH_SIZE) n = TAWCROOT_PATH_SCRATCH_SIZE;
        long e = read_exact(fd, states, n, sizeof *h + i);
        if (e) return e;
        for (uint32_t j = 0; j < n; ++j) {
            if (states[j] != 1) continue;
            long off = base + stride * (i + j);
            e = read_exact(fd, buf, h->key, off);
            if (e) return e;
            uint32_t len;
            memcpy(&len, buf, 4);
            if (len > bits || (match >= 0 && len <= best)) continue;
            if (memcmp(buf + 4, key + 4, len / 8)) continue;
            uint32_t k = 4 + len / 8;
            if (len % 8 && ((buf[k] ^ key[k]) & (0xffu << (8 - len % 8)))) continue;
            match = off;
            best = len;
        }
        i += n;
    }
    if (match < 0) return TAWC_ENOENT;
    long e = read_exact(fd, buf, h->value, match + h->key);
    return e ? e : tawc_copy_to_guest(out, buf, h->value);
}

static long hash_op(int fd, const struct header *h, int cmd, const union bpf_attr *a,
                    struct tawcroot_path_scratch *s)
{
    char *key = s->buf[0], *buf = s->buf[1], *states = s->buf[2];
    void *out = (void *)(uintptr_t)a->value;
    const long base = sizeof *h + h->entries, stride = h->key + h->value;
    uint32_t slot = h->entries, vacant = h->entries;
    if (a->key || cmd != BPF_MAP_GET_NEXT_KEY) {
        if (tawc_copy_from_guest(key, h->key, (void *)(uintptr_t)a->key)) return TAWC_EFAULT;
        if (h->type == BPF_MAP_TYPE_LPM_TRIE) {
            uint32_t bits;
            memcpy(&bits, key, 4);
            if (bits > (h->key - 4) * 8) return TAWC_EINVAL;
            if (cmd == BPF_MAP_LOOKUP_ELEM) return prefix_lookup(fd, h, bits, s, out);
            mask_prefix(key, h->key, bits);
        }
        uint32_t hash = 2166136261u;
        for (unsigned j = 0; j < h->key; ++j) hash = (hash ^ (uint8_t)key[j]) * 16777619u;
        uint32_t i = hash % h->entries;
        for (uint32_t n = 0; n < h->entries; ++n, i = (i + 1) % h->entries) {
            unsigned char state;
            long e = read_exact(fd, &state, 1, sizeof *h + i);
            if (e) return e;
            if (state != 1 && vacant == h->entries) vacant = i;
            if (!state) break;
            if (state == 2) continue;
            if (state != 1) return TAWC_EIO;
            e = read_exact(fd, buf, h->key, base + stride * i);
            if (e) return e;
            if (!memcmp(key, buf, h->key)) { slot = i; break; }
        }
    }
    int found = slot < h->entries;
    if (cmd == BPF_MAP_GET_NEXT_KEY) {
        for (uint32_t i = found ? slot + 1 : 0; i < h->entries;) {
            uint32_t n = h->entries - i;
            if (n > TAWCROOT_PATH_SCRATCH_SIZE) n = TAWCROOT_PATH_SCRATCH_SIZE;
            long e = read_exact(fd, states, n, sizeof *h + i);
            if (e) return e;
            for (uint32_t j = 0; j < n; ++j) {
                if (states[j] != 1) continue;
                e = read_exact(fd, buf, h->key, base + stride * (i + j));
                return e ? e : tawc_copy_to_guest(out, buf, h->key);
            }
            i += n;
        }
        return TAWC_ENOENT;
    }
    if (cmd == BPF_MAP_UPDATE_ELEM) {
        if (found && a->flags == BPF_NOEXIST) return TAWC_EEXIST;
        if (!found && a->flags == BPF_EXIST) return TAWC_ENOENT;
        if (!found && vacant == h->entries) return TAWC_E2BIG;
        if (tawc_copy_from_guest(buf, h->value, out)) return TAWC_EFAULT;
        if (!found) slot = vacant;
        long offset = base + stride * slot;
        long e = found ? 0 : write_exact(fd, key, h->key, offset);
        if (!e) e = write_exact(fd, buf, h->value, offset + h->key);
        if (!e && !found) e = write_exact(fd, "\1", 1, sizeof *h + slot);
        return e;
    }
    if (!found) return TAWC_ENOENT;
    if (cmd == BPF_MAP_DELETE_ELEM) return write_exact(fd, "\2", 1, sizeof *h + slot);
    long e = read_exact(fd, buf, h->value, base + stride * slot + h->key);
    return e ? e : tawc_copy_to_guest(out, buf, h->value);
}

static long operate(int pins, int dir, int cmd, const union bpf_attr *a, union bpf_attr *guest)
{
    if (cmd == BPF_MAP_CREATE) {
        struct header h = { MAP_MAGIC, 0, a->map_type, a->key_size, a->value_size,
                            a->max_entries, a->map_flags, {0} };
        if (h.flags & ~BPF_F_NO_PREALLOC) return TAWC_EOPNOTSUPP;
        memcpy(h.name, a->map_name, sizeof h.name);
        h.name[sizeof h.name - 1] = 0;
        return create_map(dir, &h);
    }
    TAWCROOT_PATH_SCRATCH_AUTO(s);
    char *path = s->buf[0];
    if (cmd == BPF_OBJ_PIN || cmd == BPF_OBJ_GET) {
        long e = tawc_copy_string_from_guest(path, TAWCROOT_PATH_SCRATCH_SIZE, (void *)(uintptr_t)a->pathname);
        if (e < 0) return e;
        if (cmd == BPF_OBJ_GET) return get(pins, dir, path, a->file_flags);
        if (a->file_flags) return TAWC_EINVAL;
    }
    int fd = cmd == BPF_OBJ_PIN ? a->bpf_fd : cmd == BPF_OBJ_GET_INFO_BY_FD ? a->info.bpf_fd : a->map_fd;
    long mode = tawc_fcntl(fd, F_GETFL, 0);
    if (mode < 0) return mode;
    if (mode & O_PATH) return TAWC_EBADF;
    struct header h;
    long handle = lock_object(dir, fd, &h);
    if (handle < 0) return handle;
    long e;
    if (cmd == BPF_OBJ_PIN) {
        e = pin(pins, path, h.id);
    } else if (cmd == BPF_OBJ_GET_INFO_BY_FD) {
        e = info(&h, a, guest);
    } else {
        int write = cmd == BPF_MAP_UPDATE_ELEM || cmd == BPF_MAP_DELETE_ELEM;
        mode &= O_ACCMODE;
        if ((write && mode == O_RDONLY) || (!write && mode == O_WRONLY)) e = TAWC_EPERM;
        else if (a->flags > (cmd == BPF_MAP_UPDATE_ELEM ? BPF_EXIST : 0)) e = TAWC_EINVAL;
        else if (h.type == BPF_MAP_TYPE_ARRAY) e = array_op((int)handle, &h, cmd, a, s->buf[0]);
        else e = hash_op((int)handle, &h, cmd, a, s);
    }
    tawc_close((int)handle);
    return e;
}

long tawcroot_bpf(const tawcroot_syscall_args *args, ucontext_t *uc)
{
    (void)uc;
    if (!(tawcroot_namespace.session & TAWC_NS_BPF_MAPS)) return TAWC_EPERM;
    int cmd = (int)args->a;
    size_t min;
    switch (cmd) {
    case BPF_MAP_CREATE: min = 20; break;
    case BPF_OBJ_GET: case BPF_OBJ_PIN: min = 16; break;
    case BPF_OBJ_GET_INFO_BY_FD: case BPF_MAP_DELETE_ELEM: min = 16; break;
    case BPF_MAP_LOOKUP_ELEM: case BPF_MAP_GET_NEXT_KEY: min = 24; break;
    case BPF_MAP_UPDATE_ELEM: min = 32; break;
    default: return TAWC_EOPNOTSUPP;
    }
    size_t len = (uint32_t)args->c;
    if (len < min) return TAWC_EINVAL;
    if (len > TAWCROOT_PATH_SCRATCH_SIZE) return TAWC_E2BIG;
    union bpf_attr a = {0};
    union bpf_attr *guest = (void *)(uintptr_t)args->b;
    if (len > sizeof a) len = sizeof a;
    if (tawc_copy_from_guest(&a, len, guest)) return TAWC_EFAULT;
    int pins = pins_fd();
    if (pins < 0) return TAWC_ENOENT;
    long dir = tawc_openat(pins, "../objects", DIRECTORY, 0);
    if (dir < 0) return dir;
    long e = TAWC_RAW(__NR_flock, dir, 1 /*LOCK_SH*/, 0, 0, 0, 0);
    if (!e) e = operate(pins, (int)dir, cmd, &a, guest);
    tawc_close((int)dir);
    return e;
}

/* Drain in-flight map operations before TrafficController consumes the
 * previous stats map. The guest has no kernel-side readers. */
long tawcroot_bpf_synchronize(void)
{
    int pins = pins_fd();
    if (pins < 0) return TAWC_ENOENT;
    long dir = tawc_openat(pins, "../objects", DIRECTORY, 0);
    if (dir < 0) return dir;
    long e = TAWC_RAW(__NR_flock, dir, 2 /*LOCK_EX*/, 0, 0, 0, 0);
    tawc_close((int)dir);
    return e;
}

/* Android's network service opens these before any guest can populate
 * them. Layouts match Android 13 netd_shared/netd.o and net_shared/clatd.o.
 * They start empty: this is no source of host traffic or accounting. */
long tawcroot_bpf_setup(void)
{
    int pins = pins_fd();
    if (pins < 0) return 0;  /* generic --fake-net sessions have no bpffs bind */
    long dir = tawc_openat(pins, "../objects", DIRECTORY, 0);
    if (dir < 0) return dir;
    static const char netd[] = PIN_PREFIX "netd_shared/map_netd_";
    static const char clat[] = PIN_PREFIX "net_shared/map_clatd_";
    static const struct {
        const char *prefix, *name;
        uint32_t type, key, value, entries;
    } maps[] = {
        { netd, "configuration_map", BPF_MAP_TYPE_ARRAY, 4, 4, 2 },
        { netd, "uid_permission_map", BPF_MAP_TYPE_HASH, 4, 1, 4000 },
        { netd, "uid_owner_map", BPF_MAP_TYPE_HASH, 4, 8, 4000 },
        { netd, "iface_stats_map", BPF_MAP_TYPE_HASH, 4, 32, 1000 },
        { netd, "cookie_tag_map", BPF_MAP_TYPE_HASH, 8, 8, 10000 },
        { netd, "uid_counterset_map", BPF_MAP_TYPE_HASH, 4, 1, 4000 },
        { netd, "app_uid_stats_map", BPF_MAP_TYPE_HASH, 4, 32, 10000 },
        { netd, "stats_map_A", BPF_MAP_TYPE_HASH, 16, 32, 5000 },
        { netd, "stats_map_B", BPF_MAP_TYPE_HASH, 16, 32, 5000 },
        { netd, "iface_index_name_map", BPF_MAP_TYPE_HASH, 4, 16, 1000 },
        /* Additional Android 16 netd maps, including the data saver
         * state used by the modular DNS resolver. */
        { netd, "data_saver_enabled_map", BPF_MAP_TYPE_ARRAY, 4, 1, 1 },
        { netd, "blocked_ports_map", BPF_MAP_TYPE_ARRAY, 4, 8, 1024 },
        { netd, "ingress_discard_map", BPF_MAP_TYPE_HASH, 16, 8, 100 },
        { netd, "local_net_access_map", BPF_MAP_TYPE_LPM_TRIE, 28, 1, 1000 },
        { netd, "local_net_blocked_uid_map", BPF_MAP_TYPE_HASH, 4, 1, 1000 },
        { clat, "clat_ingress6_map", BPF_MAP_TYPE_HASH, 36, 8, 16 },
        { clat, "clat_egress4_map", BPF_MAP_TYPE_HASH, 8, 40, 16 },
    };
    long e = 0;
    for (unsigned i = 0; !e && i < sizeof maps / sizeof maps[0]; ++i) {
        struct header h = { MAP_MAGIC, 0, maps[i].type,
            maps[i].key, maps[i].value, maps[i].entries, 0, {0} };
        if (h.type == BPF_MAP_TYPE_LPM_TRIE) h.flags = BPF_F_NO_PREALLOC;
        for (unsigned j = 0; j + 1 < sizeof h.name && maps[i].name[j]; ++j)
            h.name[j] = maps[i].name[j];
        char path[128];
        size_t n = 0;
        e = tawc_str_append(path, sizeof path, &n, maps[i].prefix);
        if (!e) e = tawc_str_append(path, sizeof path, &n, maps[i].name);
        if (e) break;
        long fd = create_map((int)dir, &h);
        if (fd < 0) { e = fd; break; }
        tawc_close((int)fd);
        e = pin(pins, path, h.id);
    }
    tawc_close((int)dir);
    if (!e) tawcroot_namespace.session |= TAWC_NS_BPF_MAPS;
    return e;
}
