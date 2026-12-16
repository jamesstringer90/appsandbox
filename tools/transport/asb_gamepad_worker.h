#pragma once
#include <threads.h>

#define PAD_QUEUE_CAPACITY 1024u

typedef struct {
    AsbConn *client;
    thrd_t thread;
    mtx_t lock, writer;
    cnd_t ready;
    int running, stop, failed;
    unsigned head, tail;
    InputPacket queue[PAD_QUEUE_CAPACITY];
} GamepadWorker;

static int gamepad_worker(void *context);

static int input_reply(GamepadWorker *w, const InputPacket *packet)
{
    if (!w->running) return asb_send(w->client, packet, sizeof(*packet)) == (int)sizeof(*packet);
    mtx_lock(&w->writer);
    if (!w->failed && asb_send(w->client, packet, sizeof(*packet)) != (int)sizeof(*packet)) w->failed = 1;
    int ok = !w->failed;
    mtx_unlock(&w->writer);
    return ok;
}

static int start_gamepads(GamepadWorker *w)
{
    if (mtx_init(&w->lock, mtx_plain) != thrd_success) return 0;
    if (mtx_init(&w->writer, mtx_plain) != thrd_success) goto lock;
    if (cnd_init(&w->ready) != thrd_success) goto writer;
    w->running = 1;
    if (thrd_create(&w->thread, gamepad_worker, w) == thrd_success) return 1;
    w->running = 0;
    cnd_destroy(&w->ready);
writer:
    mtx_destroy(&w->writer);
lock:
    mtx_destroy(&w->lock);
    return 0;
}

static void stop_gamepads(GamepadWorker *w)
{
    if (!w->running) return;
    mtx_lock(&w->lock);
    w->stop = 1;
    cnd_signal(&w->ready);
    mtx_unlock(&w->lock);
    thrd_join(w->thread, NULL);
    cnd_destroy(&w->ready);
    mtx_destroy(&w->writer);
    mtx_destroy(&w->lock);
}

static int queue_gamepad(GamepadWorker *w, const InputPacket *packet)
{
    if (!w->running) {
        if (packet->type != INPUT_PAD_QUERY) return 1;
        if (!start_gamepads(w)) {
            InputPacket reply = input_pad_reply(packet);
            reply.param1 = 0;
            return input_reply(w, &reply);
        }
    }
    mtx_lock(&w->lock);
    if (w->tail - w->head >= PAD_QUEUE_CAPACITY / 2) {
        uint32_t slot;
        InputPadState state;
        if (input_pad_decode(packet, &slot, &state)) {
            for (unsigned i = w->tail; i != w->head; ) {
                InputPacket *old = &w->queue[--i % PAD_QUEUE_CAPACITY];
                uint32_t previous;
                if (old->type == INPUT_PAD_QUERY) break;
                if (input_pad_decode(old, &previous, &state) && previous == slot) {
                    *old = *packet;
                    mtx_unlock(&w->lock);
                    return 1;
                }
            }
        }
    }
    if (w->tail - w->head < PAD_QUEUE_CAPACITY) {
        w->queue[w->tail++ % PAD_QUEUE_CAPACITY] = *packet;
        cnd_signal(&w->ready);
    }
    mtx_unlock(&w->lock);
    return 1;
}

static int next_gamepad(GamepadWorker *w, InputPacket *packet, int active)
{
    mtx_lock(&w->lock);
    while (!w->stop && w->head == w->tail) {
        if (!active) cnd_wait(&w->ready, &w->lock);
        else {
            struct timespec until;
            timespec_get(&until, TIME_UTC);
            until.tv_nsec += 4000000;
            if (until.tv_nsec >= 1000000000) {
                ++until.tv_sec;
                until.tv_nsec -= 1000000000;
            }
            if (cnd_timedwait(&w->ready, &w->lock, &until) == thrd_timedout) break;
        }
    }
    int result = w->stop ? -1 : w->head != w->tail;
    if (result > 0) *packet = w->queue[w->head++ % PAD_QUEUE_CAPACITY];
    mtx_unlock(&w->lock);
    return result;
}
