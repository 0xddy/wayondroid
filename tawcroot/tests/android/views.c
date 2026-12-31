#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/sched.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "views:%d %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)
#define NS "/proc/self/ns/mnt"

static int exists(const char *path) { return access(path, F_OK) == 0; }

static int touch(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    return fd < 0 ? -1 : close(fd);
}

static int in_mountinfo(const char *path)
{
    char buf[16384] = {0};
    int fd = open("/proc/self/mountinfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int n = read(fd, buf, sizeof buf - 1);
    close(fd);
    return n < 0 ? -1 : strstr(buf, path) != NULL;
}

static int modern_mounts(void)
{
    enum { FROM_EMPTY = 4, TO_EMPTY = 0x40, RECURSIVE = 0x8000, RDONLY = 1 };
    struct { uint64_t set, clear, propagation, userns; } attr = { .set = RDONLY };
    CHECK(!mkdir("/mnt/relocated", 0755));
    CHECK(!mkdir("/mnt/private/sub", 0755));
    CHECK(!mount("tmpfs", "/mnt/private/sub", "tmpfs", 0, NULL));
    CHECK(!touch("/mnt/private/sub/original"));
    int dir = open("/mnt", O_PATH | O_DIRECTORY);
    CHECK(dir >= 0);
    int tree = syscall(__NR_open_tree, dir, "private", O_CLOEXEC);
    CHECK(tree >= 0 && (fcntl(tree, F_GETFD) & FD_CLOEXEC));
    CHECK(syscall(__NR_open_tree, dir, "private", 1) == -1 && errno == ENOSYS);
    CHECK(syscall(__NR_mount_setattr, tree, "", AT_EMPTY_PATH, NULL, sizeof attr) == -1 && errno == EFAULT);
    CHECK(!syscall(__NR_mount_setattr, tree, "", AT_EMPTY_PATH | RECURSIVE, &attr, sizeof attr));
    CHECK(touch("/mnt/private/test") == -1 && errno == EROFS);
    CHECK(touch("/mnt/private/sub/test") == -1 && errno == EROFS);
    attr.set = 2;
    CHECK(syscall(__NR_mount_setattr, dir, "private", 0, &attr, sizeof attr) == -1 && errno == EOPNOTSUPP);
    attr.set = 0;
    attr.clear = RDONLY;
    CHECK(!syscall(__NR_mount_setattr, dir, "private", RECURSIVE, &attr, sizeof attr));
    CHECK(!touch("/mnt/private/test"));
    CHECK(syscall(__NR_move_mount, tree, "", dir, "private/sub", FROM_EMPTY) == -1 && errno == EINVAL);
    int target = open("/mnt/relocated", O_PATH | O_DIRECTORY);
    CHECK(target >= 0);
    CHECK(!syscall(__NR_move_mount, tree, "", target, "", FROM_EMPTY | TO_EMPTY));
    CHECK(!exists("/mnt/private/test") && exists("/mnt/relocated/test"));
    CHECK(exists("/mnt/relocated/sub/original") && !touch("/mnt/relocated/sub/test"));
    CHECK(in_mountinfo(" /mnt/relocated/sub ") == 1);
    close(target);
    close(tree);
    close(dir);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3) {
        CHECK(exists("/mnt/shared/default") && !exists("/mnt/shared/bootstrap"));
        CHECK(!setns(atoi(argv[1]), CLONE_NEWNS));
        CHECK(exists("/mnt/shared/bootstrap") && !exists("/mnt/shared/default"));
        CHECK(!setns(atoi(argv[2]), 0));
        CHECK(exists("/mnt/shared/default"));
        return 0;
    }
    CHECK(getpid() == 1);
    char first[64] = {0}, second[64] = {0}, now[64] = {0};
    CHECK(readlink(NS, first, sizeof first - 1) > 5);
    int bootstrap = open(NS, O_RDONLY);
    CHECK(bootstrap >= 0);
    CHECK(!mkdir("/mnt/shared", 0755));
    CHECK(!mkdir("/mnt/private", 0755));
    CHECK(!unshare(CLONE_NEWNS));
    int normal = open(NS, O_RDONLY);
    CHECK(normal >= 0);
    CHECK(readlink(NS, second, sizeof second - 1) > 5);
    CHECK(strcmp(first, second) != 0 && !strncmp(second, "mnt:[", 5));
    int proc = open("/proc/self", O_PATH | O_DIRECTORY);
    CHECK(proc >= 0);
    char relative[64] = {0};
    CHECK(readlinkat(proc, "ns/mnt", relative, sizeof relative - 1) > 5 && !strcmp(second, relative));
    int other = openat(proc, "ns/mnt", O_RDONLY | O_CLOEXEC);
    CHECK(other >= 0 && (fcntl(other, F_GETFD) & FD_CLOEXEC));
    CHECK(!setns(other, 0));
    close(other);
    close(proc);
    CHECK(!mount("tmpfs", "/mnt/shared", "tmpfs", 0, NULL));
    CHECK(!touch("/mnt/shared/default"));
    CHECK(!mount("tmpfs", "/mnt/private", "tmpfs", 0, NULL));
    CHECK(in_mountinfo(" /mnt/private ") == 1);
    int old_tree = syscall(__NR_open_tree, AT_FDCWD, "/mnt/shared", O_CLOEXEC);
    CHECK(old_tree >= 0);
    CHECK(!setns(bootstrap, CLONE_NEWNS));
    CHECK(!exists("/mnt/shared/default") && in_mountinfo(" /mnt/private ") == 0);
    /* Deliberately reuse the same mount id and target in a sibling view. */
    CHECK(!mount("tmpfs", "/mnt/shared", "tmpfs", 0, NULL));
    CHECK(!touch("/mnt/shared/bootstrap"));
    uint64_t attr[4] = { 1 };
    CHECK(syscall(__NR_mount_setattr, old_tree, "", AT_EMPTY_PATH, attr, sizeof attr) == -1);
    close(old_tree);
    CHECK(!touch("/mnt/shared/still-writable"));
    for (int n = 0; n < 64; ++n) {
        CHECK(!setns(normal, 0));
        CHECK(exists("/mnt/shared/default") && !exists("/mnt/shared/bootstrap"));
        CHECK(!setns(bootstrap, CLONE_NEWNS));
        CHECK(exists("/mnt/shared/bootstrap") && !exists("/mnt/shared/default"));
    }
    CHECK(readlink(NS, now, sizeof now - 1) > 5 && !strcmp(first, now));
    CHECK(setns(normal, CLONE_NEWNET) == -1 && errno == EINVAL);
    int foreign = open("/mnt", O_PATH);
    CHECK(foreign >= 0 && setns(foreign, CLONE_NEWNS) == -1 && errno == EPERM);
    close(foreign);
    CHECK(setns(-1, CLONE_NEWNS) == -1 && errno == EBADF);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setns(normal, CLONE_NEWNS));
        char a[16], b[16];
        snprintf(a, sizeof a, "%d", bootstrap);
        snprintf(b, sizeof b, "%d", normal);
        execl("/bin/views", "views", a, b, (char *)NULL);
        _exit(9);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(exists("/mnt/shared/bootstrap") && !exists("/mnt/shared/default"));
    CHECK(!setns(normal, 0));
    CHECK(!modern_mounts());
    CHECK(!setns(bootstrap, 0));
    CHECK(!exists("/mnt/relocated/test") && !exists("/mnt/relocated/sub/original"));
    close(bootstrap);
    close(normal);
    puts("PASS views: unshare, 128 switches, same-id mounts, mountinfo, fork/exec, invalid fds, open_tree, recursive readonly, move_mount");
    return 0;
}
