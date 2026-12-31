/* Run only in the test init session created by run_avd.py. */
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/netlink.h>
#include <sys/socket.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "maps:%d %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)
#define PIN "/sys/fs/bpf/test_map"
#define PTR(x) ((uint64_t)(uintptr_t)(x))
#define ERR(call, code) CHECK((call) == -1 && errno == (code))

static int op(int cmd, union bpf_attr *a)
{
    return syscall(__NR_bpf, cmd, a, sizeof *a);
}

static int get(const char *path, int flags)
{
    union bpf_attr a = { .pathname = PTR(path), .file_flags = flags };
    return op(BPF_OBJ_GET, &a);
}

static int check_clat(const char *path, uint32_t key_size, uint32_t value_size)
{
    int fd = get(path, 0);
    CHECK(fd >= 0);
    struct bpf_map_info info = {0};
    union bpf_attr query = {};
    query.info.bpf_fd = fd;
    query.info.info_len = sizeof info;
    query.info.info = PTR(&info);
    CHECK(!op(BPF_OBJ_GET_INFO_BY_FD, &query));
    CHECK(info.type == BPF_MAP_TYPE_HASH && info.max_entries == 16);
    CHECK(info.key_size == key_size && info.value_size == value_size);
    uint8_t key[36] = {0}, value[40] = {0};
    key[key_size - 1] = 1;
    value[value_size - 1] = 2;
    union bpf_attr a = { .map_fd = fd, .key = PTR(key), .value = PTR(value) };
    CHECK(!op(BPF_MAP_UPDATE_ELEM, &a));
    memset(value, 0, sizeof value);
    CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a) && value[value_size - 1] == 2);
    CHECK(!op(BPF_MAP_DELETE_ELEM, &a));
    close(fd);
    return 0;
}

int main(int argc, char **argv)
{
    (void)argv;
    uint32_t key = 7, value = 42, next = 0;
    if (argc > 1) {
        int fd = get(PIN, 0);
        CHECK(fd >= 0);
        union bpf_attr a = { .map_fd = fd, .key = PTR(&key), .value = PTR(&value) };
        value = 0;
        CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a) && value == 42);
        value++;
        CHECK(!op(BPF_MAP_UPDATE_ELEM, &a));
        return 0;
    }
    CHECK(getpid() == 1);
    CHECK(!mount("bpf", "/sys/fs/bpf", "bpf", MS_NODEV | MS_NOSUID | MS_NOEXEC, NULL));
    struct statfs fs;
    CHECK(!statfs("/sys/fs/bpf", &fs) && fs.f_type == 0xcafe4a11L);
    int listener = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK, NETLINK_SOCK_DIAG);
    CHECK(listener >= 0);
    struct sockaddr_nl addr = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    CHECK(!bind(listener, (struct sockaddr *)&addr, sizeof addr));
    addr.nl_groups = 0;
    CHECK(!connect(listener, (struct sockaddr *)&addr, sizeof addr));
    ERR(read(listener, &next, sizeof next), EAGAIN);
    close(listener);
    int network = get("/sys/fs/bpf/netd_shared/map_netd_iface_index_name_map", BPF_F_RDONLY);
    CHECK(network >= 0);
    close(network);
    CHECK(!check_clat("/sys/fs/bpf/net_shared/map_clatd_clat_ingress6_map", 36, 8));
    CHECK(!check_clat("/sys/fs/bpf/net_shared/map_clatd_clat_egress4_map", 8, 40));
    ERR(get("/sys/fs/bpf/nonexistent", 0), ENOENT);
    ERR(get("/sys/fs/bpf/../objects/1", 0), EINVAL);
    ERR(get("/sys/fs/bpf/redirect/1", 0), ENOTDIR);
    union bpf_attr make = { .map_type = BPF_MAP_TYPE_HASH, .key_size = 4, .value_size = 4, .max_entries = 2 };
    memcpy(make.map_name, "test_map", 9);
    ERR(syscall(__NR_bpf, BPF_MAP_CREATE, &make, 4), EINVAL);
    ERR(syscall(__NR_bpf, BPF_MAP_CREATE, (void *)1, sizeof make), EFAULT);
    int fd = op(BPF_MAP_CREATE, &make);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    union bpf_attr pin = { .pathname = PTR(PIN), .bpf_fd = fd };
    CHECK(!op(BPF_OBJ_PIN, &pin));
    ERR(op(BPF_OBJ_PIN, &pin), EEXIST);
    struct bpf_map_info info = {0};
    union bpf_attr query = {};
    query.info.bpf_fd = fd;
    query.info.info_len = sizeof info;
    query.info.info = PTR(&info);
    CHECK(!op(BPF_OBJ_GET_INFO_BY_FD, &query));
    CHECK(info.type == BPF_MAP_TYPE_HASH && info.key_size == 4 && info.value_size == 4);
    CHECK(info.id && info.max_entries == 2 && !strcmp(info.name, "test_map"));
    union bpf_attr a = { .map_fd = fd, .key = PTR(&key), .value = PTR(&value) };
    ERR(op(BPF_MAP_LOOKUP_ELEM, &a), ENOENT);
    a.flags = BPF_EXIST;
    ERR(op(BPF_MAP_UPDATE_ELEM, &a), ENOENT);
    a.flags = BPF_NOEXIST;
    CHECK(!op(BPF_MAP_UPDATE_ELEM, &a));
    ERR(op(BPF_MAP_UPDATE_ELEM, &a), EEXIST);
    a.flags = 0;
    close(fd);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) { execl("/bin/maps", "maps", "child", (char *)NULL); _exit(9); }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    fd = get(PIN, BPF_F_RDONLY);
    CHECK(fd >= 0);
    a.map_fd = fd;
    CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a) && value == 43);
    ERR(op(BPF_MAP_UPDATE_ELEM, &a), EPERM);
    close(fd);
    a.map_fd = get(PIN, 0);
    key = 9; /* collide with 7 */
    CHECK(!op(BPF_MAP_UPDATE_ELEM, &a));
    key = 11;
    ERR(op(BPF_MAP_UPDATE_ELEM, &a), E2BIG);
    key = 7;
    CHECK(!op(BPF_MAP_DELETE_ELEM, &a));
    ERR(op(BPF_MAP_DELETE_ELEM, &a), ENOENT);
    key = 9;
    CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a));
    a.next_key = PTR(&next);
    a.key = 0;
    CHECK(!op(BPF_MAP_GET_NEXT_KEY, &a) && next == 9);
    a.key = PTR(&key);
    ERR(op(BPF_MAP_GET_NEXT_KEY, &a), ENOENT);
    a.key = 1;
    ERR(op(BPF_MAP_LOOKUP_ELEM, &a), EFAULT);
    CHECK(!unlink(PIN));
    ERR(get(PIN, 0), ENOENT);
    a.key = PTR(&key);
    CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a));
    close(a.map_fd);
    make.map_type = BPF_MAP_TYPE_ARRAY;
    fd = op(BPF_MAP_CREATE, &make);
    CHECK(fd >= 0);
    key = 0;
    a.map_fd = fd;
    a.value = PTR(&value);
    CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a) && value == 0);
    value = 57;
    CHECK(!op(BPF_MAP_UPDATE_ELEM, &a));
    value = 0;
    CHECK(!op(BPF_MAP_LOOKUP_ELEM, &a) && value == 57);
    ERR(op(BPF_MAP_DELETE_ELEM, &a), EINVAL);
    CHECK(!op(BPF_MAP_GET_NEXT_KEY, &a) && value == 1);
    key = 2;
    ERR(op(BPF_MAP_UPDATE_ELEM, &a), E2BIG);
    close(fd);
    make.max_entries = UINT32_MAX;
    ERR(op(BPF_MAP_CREATE, &make), EINVAL);
    puts("PASS maps: hash, array, netd, CLAT, pins, fd permissions, iteration, fork/exec, invalid inputs");
    return 0;
}
