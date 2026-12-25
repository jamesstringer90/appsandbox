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

static inline int idd_rd_full(IddSocket fd, void *buf, int len)
{
    char *p = (char *)buf;
    int got = 0;
    while (got < len) {
        int n = (int)recv(fd, p + got, len - got, 0);
        if (n <= 0) return 0;
        got += (int)n;
    }
    return 1;
}
