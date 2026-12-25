#ifndef ASB_AUDIO_H
#define ASB_AUDIO_H

#define ASB_MIC_UNDERRUN 0x010000u
#define ASB_MIC_OVERRUN 0x020000u
#define ASB_MIC_RATE 48000
#define ASB_MIC_FRAMES (ASB_MIC_RATE / 100)
#define ASB_MIC_PACKET_BYTES (ASB_MIC_FRAMES * 2)

#ifndef _KERNEL_MODE
#include <stdint.h>

#define AUDIO_HEADER_MAGIC 0x31415341u

#pragma pack(push, 1)
typedef struct {
    uint32_t magic, sample_rate;
    uint16_t channels, bits_per_sample, format_tag, block_align;
} AudioHeader;

typedef struct {
    uint32_t bytes;
} AudioFrameHeader;
#pragma pack(pop)

#define ASB_MIC_PROBE 0x31434d41u
#define ASB_MIC_READY 0x314b4d41u
#define ASB_MIC_UNAVAILABLE 0x314e4d41u
#define ASB_MIC_FINAL 0x80000000u
#define ASB_MIC_REPORT 0x4d000000u
#define ASB_MIC_CAPTURE_IDLE 0x040000u
#define ASB_MIC_CAPTURE_ACTIVE 0x080000u
typedef struct {
    uint32_t bytes;
    int16_t pcm[ASB_MIC_FRAMES];
} AsbMicPacket;

typedef struct {
    AsbMicPacket packet;
    unsigned used, capture, capture_frames;
    int ready;
} AsbMicReceiver;

struct AsbConn;
typedef struct AsbMicDevice AsbMicDevice;
int asb_mic_write(AsbMicDevice *device, const int16_t *pcm, unsigned frames, int final);
unsigned asb_mic_capture_state(AsbMicDevice *device);
int asb_mic_receive(struct AsbConn *client, AsbMicReceiver *rx, AsbMicDevice *device);
#endif
#endif
