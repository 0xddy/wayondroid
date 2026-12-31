// Guest system_server's VINTF check needs the kernel's policy version.
// Prefer libselinux. If its mount discovery failed, read the same file
// through the explicit read-only bind. Never supply a default version.
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

int security_policyvers(void) {
    int (*original)(void) = (int (*)(void))dlsym(RTLD_NEXT, "security_policyvers");
    int version = original ? original() : -1;
    if (version >= 0 || getuid() != 1000) return version;
    int fd = open("/sys/fs/selinux/policyvers", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[8];
    ssize_t len = read(fd, buf, sizeof(buf));
    close(fd);
    if (len > 0 && buf[len - 1] == '\n') --len;
    if (len <= 0 || len > 4) return -1;
    version = 0;
    for (ssize_t i = 0; i < len; ++i) {
        if (buf[i] < '0' || buf[i] > '9') return -1;
        version = version * 10 + buf[i] - '0';
    }
    return version > 0 ? version : -1;
}
