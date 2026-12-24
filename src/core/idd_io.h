#pragma once

#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET IddSocket;
#else
#include <sys/socket.h>
typedef int IddSocket;
#endif

static inline int idd_wr_full(IddSocket fd, const void *buf, int len)
{
    const char *bytes = buf;
    while (len > 0) {
        int n = (int)send(fd, bytes, len, 0);
        if (n <= 0) return 0;
        bytes += n;
        len -= n;
    }
    return 1;
}
