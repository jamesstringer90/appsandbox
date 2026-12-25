#include <stddef.h>
#include "asb_transport.h"
#include "asb_audio.h"

int asb_mic_receive(AsbConn *client, AsbMicReceiver *rx, AsbMicDevice *device)
{
    for (unsigned i = 0; i < 32; ++i) {
        int ready = asb_poll(client, 0);
        if (ready <= 0) return ready;
        unsigned needed = sizeof(uint32_t);
        if (rx->used >= needed) needed += rx->packet.bytes & ~ASB_MIC_FINAL;
        int n = asb_recv(client, (char *)&rx->packet + rx->used, (int)(needed - rx->used));
        if (n <= 0) return -1;
        rx->used += (unsigned)n;
        if (rx->used < needed) continue;
        int probe = rx->packet.bytes == ASB_MIC_PROBE;
        uint32_t size = probe ? 0 : rx->packet.bytes & ~ASB_MIC_FINAL;
        if (size > sizeof(rx->packet.pcm) || (size & 1)) return -1;
        if (rx->used < sizeof(uint32_t) + size) continue;
        rx->used = 0;
        if (!probe && !rx->ready) continue;
        if (probe && rx->ready) {
            uint32_t response = ASB_MIC_REPORT | asb_mic_capture_state(device);
            if (asb_send(client, &response, sizeof(response)) != sizeof(response)) return -1;
            continue;
        }
        int last = (rx->packet.bytes & ASB_MIC_FINAL) != 0;
        int level = asb_mic_write(device, size ? rx->packet.pcm : NULL, size / 2, last);
        rx->ready = level >= 0;
        if (!size || !rx->ready) rx->capture = rx->capture_frames = 0;
        else {
            if (!rx->capture_frames) rx->capture = asb_mic_capture_state(device);
            rx->capture_frames += size / 2;
            if (last || rx->capture_frames >= ASB_MIC_RATE / 5) rx->capture_frames = 0;
        }
        uint32_t response = !rx->ready ? ASB_MIC_UNAVAILABLE :
            probe ? ASB_MIC_READY : ASB_MIC_REPORT | (uint32_t)level | rx->capture;
        if (asb_send(client, &response, sizeof(response)) != sizeof(response)) return -1;
    }
    return 0;
}
