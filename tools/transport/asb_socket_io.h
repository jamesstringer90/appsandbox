#pragma once
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stddef.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static inline uint64_t asb_socket_milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*1000+now.tv_nsec/1000000;
}

static inline ssize_t asb_socket_io(int fd,int wake,void *data,size_t size,int sending,unsigned timeout,
    int (*cancelled)(void *),void *context)
{
    uint64_t deadline=asb_socket_milliseconds()+timeout;
    for (;;) {
        if (cancelled && cancelled(context)) { errno=ECANCELED;return -1; }
        uint64_t now=asb_socket_milliseconds();
        if (now>=deadline) { errno=ETIMEDOUT;return -1; }
        unsigned wait=(unsigned)(deadline-now);
        if (cancelled && wait>100) wait=100;
        struct pollfd pending[]={{fd,sending?POLLOUT:POLLIN,0},{wake,POLLIN,0}};
        int ready=poll(pending,wake>=0?2:1,(int)wait);
        if (ready<0) { if (errno==EINTR) continue;return -1; }
        if (wake>=0 && pending[1].revents) { errno=ECANCELED;return -1; }
        if (!ready) continue;
        ssize_t count=sending?send(fd,data,size,MSG_NOSIGNAL|MSG_DONTWAIT):recv(fd,data,size,MSG_DONTWAIT);
        if (count<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
        return count;
    }
}
