#pragma once
#include <stdint.h>
#include "../../tools/transport/asb_audio.h"

#define ASB_MIC_DEVICE_SIZE 1024

typedef struct AsbMicrophone AsbMicrophone;
typedef struct {
    int connected, supported, authorized, enabled, active, injecting;
    uint32_t queued, sent, dropped, error, underruns, overruns, buffered, guest_capture;
} AsbMicrophoneStatus;

AsbMicrophone *asb_mic_open(uint64_t id, uintptr_t socket);
int asb_mic_reply(AsbMicrophone *mic, uint32_t value);
void asb_mic_close(AsbMicrophone *mic);
char *asb_mic_status_json(uint64_t id);
AsbMicrophoneStatus asb_mic_status(uint64_t id);
void asb_mic_viewer_focus(uint64_t id, int focused, int allow_background);
int asb_mic_selected(uint64_t id, const char *device);
unsigned asb_mic_configure(uint64_t id, int enable, const char *local_device);
unsigned asb_mic_inject(uint64_t id, const void *pcm, unsigned bytes, unsigned offset, int final);
void asb_mic_samples(AsbMicrophone *mic, const int16_t *pcm, unsigned frames);
void *asb_mic_capture_start(AsbMicrophone *mic, const char *device);
int asb_mic_capture_poll(void *source);
void asb_mic_capture_stop(void *source);
