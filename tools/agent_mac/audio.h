#pragma once
#include <stdatomic.h>
#include "../transport/asb_audio.h"

#define ASB_AUDIO_SERVICE "com.appsandbox.agent.audio"
#define ASB_AUDIO_BUFFER_KEY "audio-v1"
#define ASB_AUDIO_CAPACITY (ASB_MIC_FRAMES * 16)
#define ASB_AUDIO_CAPABILITY "audio:hal"
#define ASB_AUDIO_SPEAKER_UID CFSTR("com.appsandbox.audio.output")
#define ASB_AUDIO_DRIVER "AppSandboxAudio.driver"
#define ASB_AUDIO_DIRECTORY "Library/Audio/Plug-Ins/HAL"

static const struct {
    const char *path;
    unsigned mode;
} asb_audio_files[] = {
    {"Contents/Info.plist", 0644},
    {"Contents/MacOS/AppSandboxAudio", 0755},
    {"Contents/_CodeSignature/CodeResources", 0644}
};

typedef struct {
    _Atomic uint64_t read, written, discard, end;
    _Atomic unsigned clients, underrun;
    int16_t samples[ASB_AUDIO_CAPACITY];
    _Atomic uint64_t played, produced;
    float speakers[ASB_AUDIO_CAPACITY * 2];
    _Atomic uint64_t input_time;
} AsbAudioBuffer;

int asb_mac_audio_listen(int listener);
