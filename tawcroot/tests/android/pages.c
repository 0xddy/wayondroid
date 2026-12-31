#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../../app/src/main/cpp/rootless/lmkd_memory.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "pages:%d %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)

int main(int argc, char **argv)
{
    CHECK(argc == 2 || argc == 3);
    size_t page = strtoul(argv[1], NULL, 10);
    CHECK(page == 4096 || page == 16384);
    CHECK(getauxval(AT_PAGESZ) == page && sysconf(_SC_PAGESIZE) == (long)page);
    if (argc == 3) {
        CHECK(!strcmp(argv[2], "edge") && !strcmp(getenv("BOUNDARY"), "yes"));
        return 0;
    }

    long kb = page / 1024;
    CHECK(lmkd_private_kb(123, 23, kb) == 100 * kb);
    CHECK(lmkd_private_kb(2, 3, kb) == 0);
    CHECK(lmkd_private_kb(LONG_MAX, 0, kb) == LONG_MAX);
    CHECK(lmkd_private_kb(1, 0, 0) == -1);
    CHECK(lmkd_total_kb(LONG_MAX - 1, 2) == LONG_MAX);

    /* The last byte of the first page is valid, the following page is not.
     * Exercise both speculative path reads and the batched exec arguments. */
    char *p = mmap(NULL, page * 4, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    CHECK(p != MAP_FAILED && !((uintptr_t)p % page));
    CHECK(!mprotect(p + page, page, PROT_NONE));
    CHECK(!mprotect(p + 3 * page, page, PROT_NONE));
    char *path = p + page - sizeof "/bin/pages";
    memcpy(path, "/bin/pages", sizeof "/bin/pages");
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    close(fd);
    p[page - 1] = 'x';
    CHECK(open(path, O_RDONLY) == -1 && errno == EFAULT);
    char *edge = p + page - sizeof "edge";
    memcpy(edge, "edge", sizeof "edge");
    char **args = (char **)(p + 3 * page) - 4;
    args[0] = "/bin/pages";
    args[1] = argv[1];
    args[2] = edge;
    args[3] = NULL;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char *env[] = {"BOUNDARY=yes", NULL};
        execve(args[0], args, env);
        _exit(2);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!munmap(p, page * 4));
    printf("PASS pages: AT_PAGESZ=%zu, usercopy, execve at guard pages, LMKD KiB arithmetic\n", page);
    return 0;
}
