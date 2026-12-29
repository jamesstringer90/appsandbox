#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <sys/mman.h>
#include <xpc/xpc.h>
#include "../transport/asb_socket_io.h"
#include "../transport/asb_transport.h"
#include "audio.h"

struct AsbConn { int fd; };
struct AsbMicDevice { AsbAudioBuffer *buffer; };

static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
static xpc_connection_t service, driver;
static AsbMicDevice mic;
static size_t mapped;
static int current = -1;

int asb_poll(AsbConn *client, int timeout)
{
    struct pollfd fd = {client->fd, POLLIN, 0};
    int result;
    do result = poll(&fd, 1, timeout); while (result < 0 && errno == EINTR);
    return result;
}

int asb_recv(AsbConn *client, void *data, int size)
{
    return (int)asb_socket_io(client->fd, -1, data, size, 0, 500, NULL, NULL);
}

int asb_send(AsbConn *client, const void *data, int size)
{
    int sent = 0;
    while (sent < size) {
        ssize_t n = asb_socket_io(client->fd, -1, (char *)data + sent, size - sent, 1, 500, NULL, NULL);
        if (n <= 0) return -1;
        sent += (int)n;
    }
    return sent;
}

unsigned asb_mic_capture_state(AsbMicDevice *device)
{
    uint64_t last = device->buffer->input_time;
    return last && device->buffer->clients && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - last < 100 * NSEC_PER_MSEC
        ? ASB_MIC_CAPTURE_ACTIVE : ASB_MIC_CAPTURE_IDLE;
}

int asb_mic_write(AsbMicDevice *device, const int16_t *pcm, unsigned frames, int final)
{
    AsbAudioBuffer *buffer = device->buffer;
    uint64_t tail = buffer->written;
    if (!frames || asb_mic_capture_state(device) != ASB_MIC_CAPTURE_ACTIVE) {
        buffer->discard = tail;
        buffer->underrun = 0;
        return 0;
    }
    uint64_t used = tail - buffer->read;
    if (used > ASB_AUDIO_CAPACITY - frames) {
        buffer->discard = tail;
        return ASB_MIC_OVERRUN;
    }
    for (unsigned i = 0; i < frames; i++) buffer->samples[(tail + i) % ASB_AUDIO_CAPACITY] = pcm[i];
    if (final) buffer->end = tail + frames;
    buffer->written = tail + frames;
    return (int)(used + frames) | (int)atomic_exchange(&buffer->underrun, 0);
}

static void update_driver(xpc_connection_t peer, xpc_object_t event)
{
    void *region = NULL;
    size_t size = 0;
    if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
        xpc_object_t memory = xpc_dictionary_get_value(event, ASB_AUDIO_BUFFER_KEY);
        if (!memory || xpc_get_type(memory) != XPC_TYPE_SHMEM) return;
        size = xpc_shmem_map(memory, &region);
        if (size < sizeof(AsbAudioBuffer)) {
            if (size) munmap(region, size);
            return;
        }
    }
    pthread_mutex_lock(&guard);
    if (size || driver == peer) {
        if (current >= 0) shutdown(current, SHUT_RDWR);
        if (mapped) munmap(mic.buffer, mapped);
        mic.buffer = region;
        mapped = size;
        driver = size ? peer : nil;
    }
    pthread_mutex_unlock(&guard);
}

static AudioDeviceID audio_device(CFStringRef uid)
{
    AudioObjectPropertyAddress property = {
        kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    AudioDeviceID device;
    UInt32 size = sizeof(device);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &property, sizeof(uid), &uid, &size, &device) != noErr)
        return kAudioObjectUnknown;
    return device;
}

static void select_speakers(void)
{
    AudioDeviceID legacy = audio_device(CFSTR("AVIODevice"));
    if (legacy == kAudioObjectUnknown) return;
    AudioDeviceID speakers = audio_device(ASB_AUDIO_SPEAKER_UID);
    if (speakers == kAudioObjectUnknown) return;
    const AudioObjectPropertySelector defaults[] = {
        kAudioHardwarePropertyDefaultOutputDevice, kAudioHardwarePropertyDefaultSystemOutputDevice
    };
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        AudioObjectPropertyAddress property = {defaults[i], kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioDeviceID device;
        UInt32 size = sizeof(device);
        if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &property, 0, NULL, &size, &device) == noErr && device == legacy)
            AudioObjectSetPropertyData(kAudioObjectSystemObject, &property, 0, NULL, sizeof(speakers), &speakers);
    }
}

static void serve(AsbConn *client)
{
    AudioHeader header = {AUDIO_HEADER_MAGIC, ASB_MIC_RATE, 2, 32, 3, 8};
    AsbMicReceiver receiver = {0};
    struct {
        AudioFrameHeader header;
        float samples[ASB_MIC_FRAMES * 2];
    } packet;
    pthread_mutex_lock(&guard);
    if (!mic.buffer) {
        pthread_mutex_unlock(&guard);
        return;
    }
    current = client->fd;
    mic.buffer->played = mic.buffer->produced;
    pthread_mutex_unlock(&guard);
    int ok = asb_send(client, &header, sizeof(header)) == sizeof(header);
    static dispatch_once_t once;
    if (ok) dispatch_once(&once, ^{ select_speakers(); });
    int wait = 5;
    while (ok) {
        int ready = asb_poll(client, wait);
        if (ready < 0) break;
        pthread_mutex_lock(&guard);
        AsbAudioBuffer *buffer = mic.buffer;
        if (!buffer || (ready && asb_mic_receive(client, &receiver, &mic) < 0)) {
            pthread_mutex_unlock(&guard);
            break;
        }
        uint64_t pos = buffer->played;
        uint64_t count = buffer->produced - pos;
        unsigned frames = count < ASB_MIC_FRAMES ? (unsigned)count : ASB_MIC_FRAMES;
        for (unsigned i = 0; i < frames; i++) {
            unsigned index = (pos + i) % ASB_AUDIO_CAPACITY;
            packet.samples[i * 2] = buffer->speakers[index * 2];
            packet.samples[i * 2 + 1] = buffer->speakers[index * 2 + 1];
        }
        buffer->played = pos + frames;
        pthread_mutex_unlock(&guard);
        wait = count > frames ? 0 : 5;
        if (frames) {
            packet.header.bytes = frames * header.block_align;
            int bytes = sizeof(packet.header) + packet.header.bytes;
            ok = asb_send(client, &packet, bytes) == bytes;
        }
    }
    pthread_mutex_lock(&guard);
    current = -1;
    if (mic.buffer) asb_mic_write(&mic, NULL, 0, 0);
    pthread_mutex_unlock(&guard);
}

int asb_mac_audio_listen(int listener)
{
    if (listener < 0) return 0;
    service = xpc_connection_create_mach_service(ASB_AUDIO_SERVICE, NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (xpc_connection_set_peer_code_signing_requirement(service,
        "anchor apple and (identifier \"com.apple.audio.Core-Audio-Driver-Service\" or "
        "identifier \"com.apple.audio.Core-Audio-Driver-Service.helper\")")) {
        close(listener);
        return 0;
    }
    xpc_connection_set_event_handler(service, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            update_driver(peer, event);
        });
        xpc_connection_activate(peer);
    });
    xpc_connection_activate(service);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        for (;;) {
            AsbConn client = { accept(listener, NULL, NULL) };
            if (client.fd < 0) {
                if (errno == EINTR) continue;
                break;
            }
            serve(&client);
            close(client.fd);
        }
        close(listener);
    });
    return 1;
}
