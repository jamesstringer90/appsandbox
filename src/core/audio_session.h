#pragma once
#include <stdint.h>
#include "../../tools/transport/asb_audio.h"

#define ASB_MIC_DEVICE_SIZE 1024

typedef struct AsbMicrophone AsbMicrophone;
typedef struct {
    int connected, supported, authorized, enabled, active, injecting;
    uint32_t queued, sent, dropped, error, underruns, overruns, buffered, guest_capture;
} AsbMicrophoneStatus;

typedef struct {
    AudioHeader format;
    AsbMicrophone *mic;
    void *context;
    uintptr_t socket;
    uint32_t remaining;
    uint8_t pcm[16384];
} AsbAudioSession;

int asb_audio_open(AsbAudioSession *session, uint64_t id, uintptr_t socket, void *context);
int asb_audio_read(AsbAudioSession *session, void *data, int size, int idle);
unsigned asb_audio_receive(AsbAudioSession *session);
void asb_audio_close(AsbAudioSession *session);

char *asb_mic_status_json(uint64_t id);
AsbMicrophoneStatus asb_mic_status(uint64_t id);
void asb_mic_viewer_focus(uint64_t id, int focused, int allow_background);
int asb_mic_selected(uint64_t id, const char *device);
unsigned asb_mic_configure(uint64_t id, int enable, const char *local_device);
unsigned asb_mic_cancel(uint64_t id);
unsigned asb_mic_inject(uint64_t id, const void *pcm, unsigned bytes, unsigned offset, int final);
void asb_mic_samples(AsbMicrophone *mic, const int16_t *pcm, unsigned frames);
void *asb_mic_capture_start(AsbMicrophone *mic, const char *device);
int asb_mic_capture_poll(void *source);
void asb_mic_capture_stop(void *source);
