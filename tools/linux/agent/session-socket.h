#pragma once
#include "asb_socket_io.h"
#include <stdio.h>
#include <sys/stat.h>
#include <sys/un.h>

static inline int asb_session_connect(uid_t uid, const char *name)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    int length = snprintf(addr.sun_path, sizeof(addr.sun_path),
                          "/run/user/%u/appsandbox-%s.sock", (unsigned)uid, name);
    if (length < 0 || (size_t)length >= sizeof(addr.sun_path)) return -1;
    struct stat st;
    if (lstat(addr.sun_path, &st) || !S_ISSOCK(st.st_mode) || st.st_uid != uid) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct ucred peer;
    socklen_t peer_len = sizeof(peer);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != uid) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline int asb_session_read(int fd, void *reply, size_t size, unsigned timeout)
{
    uint64_t deadline = asb_socket_milliseconds() + timeout;
    size_t received = 0;
    while (received < size) {
        uint64_t now = asb_socket_milliseconds();
        if (now >= deadline) return 0;
        ssize_t n = asb_socket_io(fd, -1, (char *)reply + received, size - received,
                                  0, (unsigned)(deadline - now), NULL, NULL);
        if (n <= 0) return 0;
        received += (size_t)n;
    }
    return 1;
}
