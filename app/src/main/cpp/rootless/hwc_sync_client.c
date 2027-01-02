#include "hwc_sync_client.h"
#include "../display/wayland/wl_sync_protocol.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/system_properties.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int g_sync_fd = -1;

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void vine_hwc_sync_disconnect(void) {
    if (g_sync_fd >= 0) {
        close(g_sync_fd);
        g_sync_fd = -1;
    }
}

static int sync_connect(vine_prop_get_fn read_prop) {
    if (g_sync_fd >= 0) return g_sync_fd;
    char dir[PROP_VALUE_MAX];
    char disp[PROP_VALUE_MAX];
    if (!read_prop || read_prop("waydroid.xdg_runtime_dir", dir, "") <= 0) {
        const char* env = getenv("XDG_RUNTIME_DIR");
        strlcpy(dir, (env && env[0]) ? env : "/run/user/1000", sizeof(dir));
    }
    if (!read_prop || read_prop("waydroid.wayland_display", disp, "") <= 0) {
        const char* env = getenv("WAYLAND_DISPLAY");
        strlcpy(disp, (env && env[0]) ? env : "wayland-0", sizeof(disp));
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    const int n = snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s.sync", dir, disp);
    if (n <= 0 || (size_t)n >= sizeof(sa.sun_path)) return -1;

    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    g_sync_fd = fd;
    return fd;
}

bool vine_hwc_sync_ready(vine_prop_get_fn read_prop) {
    return sync_connect(read_prop) >= 0;
}

bool vine_hwc_sync_send_fences(uint32_t resource_word,
                               const int* fds,
                               size_t n_fds,
                               vine_prop_get_fn read_prop) {
    if ((resource_word & VINE_SYNC_RESOURCE_MASK) == 0 || !fds || n_fds == 0 || n_fds > 2) {
        return false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        const int sfd = sync_connect(read_prop);
        if (sfd < 0) return false;
        struct iovec iov = {.iov_base = &resource_word, .iov_len = sizeof(resource_word)};
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int) * 2)];
        } ctrl;
        memset(&ctrl, 0, sizeof(ctrl));
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctrl.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * n_fds);
        struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * n_fds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * n_fds);

        ssize_t sent;
        do {
            sent = sendmsg(sfd, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
        } while (sent < 0 && errno == EINTR);
        if (sent == (ssize_t)sizeof(resource_word)) return true;
        vine_hwc_sync_disconnect();
    }
    return false;
}

bool vine_hwc_sync_send_multilayer(const vine_sync_layer_desc_t* layers,
                                   size_t count,
                                   const int* fds,
                                   size_t n_fds,
                                   vine_prop_get_fn read_prop) {
    if (!layers || count == 0 || count > VINE_SYNC_MAX_LAYERS ||
        !fds || n_fds < count || n_fds > VINE_SYNC_MAX_LAYERS * 2) {
        return false;
    }
    uint32_t header = VINE_SYNC_MULTILAYER_MAGIC | (uint32_t)count;
    const size_t payload_bytes = count * sizeof(vine_sync_layer_desc_t);
    const size_t total_bytes = sizeof(header) + payload_bytes;

    for (int attempt = 0; attempt < 2; ++attempt) {
        const int sfd = sync_connect(read_prop);
        if (sfd < 0) return false;
        struct iovec iov[2] = {
            {.iov_base = &header, .iov_len = sizeof(header)},
            {.iov_base = (void*)layers, .iov_len = payload_bytes},
        };
        union {
            struct cmsghdr align;
            char buf[CMSG_SPACE(sizeof(int) * (VINE_SYNC_MAX_LAYERS * 2))];
        } ctrl;
        memset(&ctrl, 0, sizeof(ctrl));
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = iov;
        mh.msg_iovlen = 2;
        mh.msg_control = ctrl.buf;
        mh.msg_controllen = CMSG_SPACE(sizeof(int) * n_fds);
        struct cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * n_fds);
        memcpy(CMSG_DATA(cm), fds, sizeof(int) * n_fds);

        ssize_t sent;
        do {
            sent = sendmsg(sfd, &mh, MSG_NOSIGNAL | MSG_DONTWAIT);
        } while (sent < 0 && errno == EINTR);
        if (sent == (ssize_t)total_bytes) return true;
        vine_hwc_sync_disconnect();
    }
    return false;
}

void vine_hwc_wait_and_close_acquire_fence(int fd, int timeout_ms) {
    if (fd < 0) return;
    const int64_t deadline = monotonic_ms() + timeout_ms;
    for (;;) {
        const int64_t left = deadline - monotonic_ms();
        if (left <= 0) break;
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        const int pr = poll(&pfd, 1, (int)left);
        if (pr < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
}
