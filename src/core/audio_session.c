#include "audio_session.h"
#include "api_operations.h"
#include "idd_io.h"
#include "asb_vm_id.h"
#include "../../tools/transport/asb_automation.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE mic_changed = CONDITION_VARIABLE_INIT;
#define enter() AcquireSRWLockExclusive(&lock)
#define leave() ReleaseSRWLockExclusive(&lock)
#define wake() WakeAllConditionVariable(&mic_changed)
#define wait_idle() SleepConditionVariableSRW(&mic_changed, &lock, INFINITE, 0)
#define now_ms() GetTickCount64()
#else
#include <sys/socket.h>
#include <sys/time.h>
#include <pthread.h>
#include <unistd.h>
#include <time.h>
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t mic_changed = PTHREAD_COND_INITIALIZER;
#define enter() pthread_mutex_lock(&lock)
#define leave() pthread_mutex_unlock(&lock)
#define wake() pthread_cond_broadcast(&mic_changed)
#define wait_idle() pthread_cond_wait(&mic_changed, &lock)
#define now_ms() (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000)
#endif

struct AsbMicrophone {
    struct AsbMicrophone *next;
    uint64_t id;
    IddSocket socket;
    AsbMicrophoneStatus status;
    int stop, reset;
    char device[ASB_MIC_DEVICE_SIZE];
    int16_t *clip;
    unsigned frames;
    int16_t live[ASB_MIC_FRAMES * 10];
    unsigned buffered;
    uint64_t start, reported;
#ifdef _WIN32
    HANDLE thread;
#else
    pthread_t thread;
#endif
};

static AsbMicrophone *sessions;
static AsbMicrophone *capture_owner;
static uint64_t last_viewer, live_viewer;
static int start_worker(AsbMicrophone *m);

static AsbMicrophone *find_mic(uint64_t id)
{
    for (AsbMicrophone *m = sessions; m; m = m->next)
        if (m->id == id) return m;
    return NULL;
}

static unsigned guest_capture(AsbMicrophone *m)
{
    return now_ms() - m->reported <= 1000 ? m->status.guest_capture : 0;
}

AsbMicrophoneStatus asb_mic_status(uint64_t id)
{
    AsbMicrophoneStatus result = {0};
    enter();
    AsbMicrophone *m = find_mic(id);
    if (m) {
        result = m->status;
        result.guest_capture = guest_capture(m);
    }
    leave();
    return result;
}

char *asb_mic_status_json(uint64_t id)
{
    AsbMicrophoneStatus s = asb_mic_status(id);
    char vm[ASB_VM_ID_TEXT_SIZE];
    asb_vm_id_format(id, vm);
    char *json = malloc(640);
    if (json) snprintf(json, 640,
        "{\"vmId\":\"%s\",\"connected\":%s,\"supported\":%s,\"authorized\":%s,"
        "\"enabled\":%s,\"active\":%s,\"guestCaptureActive\":%s,\"injecting\":%s,\"queuedFrames\":%u,"
        "\"sentFrames\":%u,\"droppedFrames\":%u,\"error\":%u,\"underruns\":%u,\"overruns\":%u,\"lastBufferFrames\":%u,\"sampleRate\":%u,\"channels\":1,\"bitsPerSample\":16}",
        vm, s.connected ? "true" : "false", s.supported ? "true" : "false", s.authorized ? "true" : "false",
        s.enabled ? "true" : "false", s.active ? "true" : "false",
        s.guest_capture == ASB_MIC_CAPTURE_ACTIVE ? "true" : s.guest_capture == ASB_MIC_CAPTURE_IDLE ? "false" : "null",
        s.injecting ? "true" : "false", s.queued, s.sent, s.dropped, s.error, s.underruns, s.overruns, s.buffered,
        (unsigned)ASB_MIC_RATE);
    return json;
}

static void reset_stream(AsbMicrophone *m)
{
    m->buffered = 0;
    m->status.guest_capture = 0;
    m->reset = 1;
    wake();
}

void asb_mic_viewer_focus(uint64_t id, int focused, int allow_background)
{
    enter();
    if (focused) last_viewer = id;
    if (last_viewer == id) {
        uint64_t target = focused || allow_background ? id : 0;
        if (target != live_viewer) {
            live_viewer = target;
            if (capture_owner && capture_owner->id != target) reset_stream(capture_owner);
            else wake();
        }
    }
    leave();
}

static int sharing(AsbMicrophone *m)
{
    return m->status.enabled && m->id == live_viewer && (!capture_owner || capture_owner == m);
}

static int live_capture(AsbMicrophone *m)
{
    return sharing(m) && guest_capture(m) == ASB_MIC_CAPTURE_ACTIVE;
}

static void release_capture(AsbMicrophone *m)
{
    if (capture_owner == m) {
        capture_owner = NULL;
        wake();
    }
}

static void clear_clip(AsbMicrophone *m)
{
    m->status.injecting = 0;
    m->status.queued = m->frames = 0;
    free(m->clip);
    m->clip = NULL;
}

static void cancel_audio(AsbMicrophone *m)
{
    m->status.enabled = 0;
    clear_clip(m);
    reset_stream(m);
}

int asb_mic_selected(uint64_t id, const char *device)
{
    enter();
    AsbMicrophone *m = find_mic(id);
    int selected = m && m->status.authorized && !strcmp(m->device, device);
    leave();
    return selected;
}

unsigned asb_mic_configure(uint64_t id, int enable, const char *local_device)
{
    unsigned error = 0;
    enter();
    AsbMicrophone *m = find_mic(id);
    if (!m) error = ASB_NOT_READY;
    else if (enable && !m->status.supported) error = ASB_NOT_IMPLEMENTED;
    else if (!local_device || (enable && !*local_device) || strlen(local_device) >= sizeof(m->device)) error = ASB_INVALID;
    else if (enable && !start_worker(m)) error = ASB_MEMORY;
    else {
        if (!enable || m->frames || m->status.enabled) cancel_audio(m);
        memcpy(m->device, local_device, strlen(local_device) + 1);
        m->status.authorized = enable;
        if (enable) {
            m->status.guest_capture = 0;
            m->status.error = 0;
            m->status.enabled = 1;
            wake();
        }
    }
    leave();
    return error;
}

unsigned asb_mic_cancel(uint64_t id)
{
    unsigned error = 0;
    enter();
    AsbMicrophone *m = find_mic(id);
    if (!m) error = ASB_NOT_READY;
    else if (!m->status.supported) error = ASB_NOT_IMPLEMENTED;
    else if (m->frames) {
        if (m->status.injecting) reset_stream(m);
        clear_clip(m);
    }
    leave();
    return error;
}

unsigned asb_mic_inject(uint64_t id, const void *pcm, unsigned bytes, unsigned offset, int final)
{
    if (!pcm || !bytes || bytes > ASB_MIC_CHUNK_BYTES || (bytes & 1) || offset > ASB_MIC_RATE * 60 - bytes / 2) return ASB_INVALID;
    unsigned error = 0;
    enter();
    AsbMicrophone *m = find_mic(id);
    if (!m) error = ASB_NOT_READY;
    else if (!m->status.supported) error = ASB_NOT_IMPLEMENTED;
    else if (m->status.enabled || m->status.active || m->status.injecting || offset != m->frames) error = ASB_BUSY;
    else if (final && !start_worker(m)) error = ASB_MEMORY;
    else {
        int16_t *clip = realloc(m->clip, offset * 2 + bytes);
        if (!clip) error = ASB_MEMORY;
        else {
            memcpy(clip + offset, pcm, bytes);
            m->clip = clip;
            m->frames = offset + bytes / 2;
            m->status.queued = m->frames;
            m->status.sent = m->status.error = 0;
            m->status.injecting = final;
            m->start = 0;
            if (final) wake();
        }
    }
    leave();
    return error;
}

void asb_mic_samples(AsbMicrophone *m, const int16_t *pcm, unsigned count)
{
    const unsigned cap = sizeof(m->live) / sizeof(int16_t);
    enter();
    if (!m->stop && !m->reset && live_capture(m)) {
        if (count > cap - m->buffered) {
            m->status.dropped += m->buffered;
            m->buffered = 0;
            if (count > cap) {
                m->status.dropped += count - cap;
                if (pcm) pcm += count - cap;
                count = cap;
            }
        }
        if (pcm) memcpy(m->live + m->buffered, pcm, count * 2);
        else memset(m->live + m->buffered, 0, count * 2);
        m->buffered += count;
    }
    leave();
}

#ifdef _WIN32
static DWORD WINAPI microphone_thread(void *arg)
#else
static void *microphone_thread(void *arg)
#endif
{
    AsbMicrophone *m = arg;
    void *source = NULL;
#ifdef _WIN32
    HRESULT init = CoInitializeEx(NULL, COINIT_MULTITHREADED);
#endif
    enter();
    while (!m->stop) {
        AsbMicPacket packet;
        unsigned count = 0;
        int final = 0, probe = 0;
        unsigned delay_ms = 3;
        if ((!live_capture(m) || m->reset) && source) {
            leave();
            asb_mic_capture_stop(source);
            source = NULL;
            enter();
            m->status.active = 0;
            if (!m->reset) reset_stream(m);
            continue;
        }
        if (m->reset) {
            m->reset = 0;
            if (!m->status.supported) {
                release_capture(m);
                continue;
            }
        } else if (m->status.injecting) {
            uint64_t now = now_ms();
            if (!m->start) m->start = now;
            uint64_t due = (now - m->start) * (ASB_MIC_RATE / 1000);
            if (due >= m->frames && !m->status.queued) {
                clear_clip(m);
                continue;
            }
            if (m->status.queued && m->status.sent < due + 6 * ASB_MIC_FRAMES) {
                count = m->status.queued < ASB_MIC_FRAMES ? m->status.queued : ASB_MIC_FRAMES;
                memcpy(packet.pcm, m->clip + m->status.sent, count * 2);
                m->status.queued -= count;
                final = !m->status.queued;
            } else goto delay;
        } else if (live_capture(m)) {
            char device[sizeof(m->device)];
            if (!source) {
                capture_owner = m;
                memcpy(device, m->device, sizeof(device));
            }
            leave();
            if (!source) source = asb_mic_capture_start(m, device);
            int ok = source && asb_mic_capture_poll(source);
            enter();
            if (m->reset || m->stop || !live_capture(m)) continue;
            if (!ok) {
                m->status.authorized = 0;
                m->status.error = ASB_NOT_READY;
                cancel_audio(m);
                continue;
            }
            m->status.active = 1;
            if (m->buffered < ASB_MIC_FRAMES) goto delay;
            count = ASB_MIC_FRAMES;
            memcpy(packet.pcm, m->live, count * 2);
            m->buffered -= count;
            memmove(m->live, m->live + count, m->buffered * 2);
        } else if (sharing(m)) {
            probe = 1;
        } else {
            wait_idle();
            continue;
        }
        packet.bytes = probe ? ASB_MIC_PROBE : count * 2 | (final ? ASB_MIC_FINAL : 0);
        leave();
        int ok = idd_wr_full(m->socket, &packet, 4 + (int)count * 2);
        enter();
        if (!count) release_capture(m);
        if (!ok) {
            m->status.error = ASB_WRITE;
            m->status.supported = m->status.authorized = 0;
            cancel_audio(m);
            m->stop = 1;
            break;
        }
        if (!m->reset) m->status.sent += count;
        if (!probe) continue;
        delay_ms = 50;
delay:
        leave();
#ifdef _WIN32
        Sleep(delay_ms);
#else
        usleep(delay_ms * 1000);
#endif
        enter();
    }
    leave();
    if (source) asb_mic_capture_stop(source);
    enter();
    m->status.active = 0;
    release_capture(m);
    leave();
#ifdef _WIN32
    if (SUCCEEDED(init)) CoUninitialize();
#endif
    return 0;
}

static int start_worker(AsbMicrophone *m)
{
    if (m->thread) return 1;
#ifdef _WIN32
    m->thread = CreateThread(NULL, 0, microphone_thread, m, 0, NULL);
    return m->thread != NULL;
#else
    pthread_t thread;
    if (pthread_create(&thread, NULL, microphone_thread, m)) return 0;
    m->thread = thread;
    return 1;
#endif
}

static AsbMicrophone *mic_open(uint64_t id, uintptr_t socket)
{
    AsbMicrophone *m = calloc(1, sizeof(*m));
    if (!m) return NULL;
    m->id = id;
    m->socket = (IddSocket)socket;
    m->status.connected = 1;
    uint32_t probe = ASB_MIC_PROBE;
#ifdef _WIN32
    DWORD timeout = 500;
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
#else
    struct timeval timeout = {0, 500000};
    int yes = 1;
    setsockopt((int)socket, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
    setsockopt((int)socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#endif
    if (!idd_wr_full(m->socket, &probe, sizeof(probe))) { free(m); return NULL; }
    enter();
    m->next = sessions;
    sessions = m;
    leave();
    return m;
}

static int mic_reply(AsbMicrophone *m, uint32_t value)
{
    if ((value & 0xff000000) == ASB_MIC_REPORT) {
        if (m) {
            enter();
            m->status.buffered = value & 0xffff;
            if (!m->reset && (sharing(m) || m->status.injecting)) {
                m->status.guest_capture = value & (ASB_MIC_CAPTURE_IDLE | ASB_MIC_CAPTURE_ACTIVE);
                m->reported = now_ms();
            }
            if (value & ASB_MIC_UNDERRUN) ++m->status.underruns;
            if (value & ASB_MIC_OVERRUN) ++m->status.overruns;
            leave();
        }
        return 1;
    }
    if (value != ASB_MIC_READY && value != ASB_MIC_UNAVAILABLE) return 0;
    if (m) {
        enter();
        m->status.supported = !m->stop && value == ASB_MIC_READY;
        if (!m->status.supported) {
            m->status.authorized = 0;
            m->status.error = ASB_NOT_IMPLEMENTED;
            cancel_audio(m);
        }
        leave();
    }
    return 1;
}

int asb_audio_open(AsbAudioSession *session, uint64_t id, uintptr_t socket, void *context)
{
    AudioHeader *h = &session->format;
    session->socket = socket;
    session->context = context;
    session->mic = NULL;
    session->remaining = 0;
    if (!asb_audio_read(session, h, sizeof(*h), 0) || h->magic != AUDIO_HEADER_MAGIC ||
        !h->sample_rate || h->sample_rate > 384000 || !h->channels || h->channels > 32)
        return 0;
    unsigned bits = h->bits_per_sample;
    if (h->format_tag == 1) {
        if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return 0;
    } else if (h->format_tag != 3 || (bits != 32 && bits != 64)) return 0;
    uint16_t align = (uint16_t)(h->channels * bits / 8);
    if (h->block_align && h->block_align != align) return 0;
    h->block_align = align;
    session->mic = mic_open(id, socket);
    return 1;
}

unsigned asb_audio_receive(AsbAudioSession *session)
{
    unsigned align = session->format.block_align;
    while (!session->remaining) {
        AudioFrameHeader header;
        if (!asb_audio_read(session, &header, sizeof(header), 1)) return 0;
        if (mic_reply(session->mic, header.bytes)) continue;
        if (!header.bytes || header.bytes > 4 * 1024 * 1024 || header.bytes % align) return 0;
        session->remaining = header.bytes;
    }
    unsigned bytes = session->remaining;
    if (bytes > sizeof(session->pcm)) {
        bytes = sizeof(session->pcm);
        bytes -= bytes % align;
    }
    if (!asb_audio_read(session, session->pcm, (int)bytes, 0)) return 0;
    session->remaining -= bytes;
    return bytes / align;
}

void asb_audio_close(AsbAudioSession *session)
{
    AsbMicrophone *m = session->mic;
    session->mic = NULL;
    if (!m) return;
    enter();
    AsbMicrophone **p = &sessions;
    while (*p && *p != m) p = &(*p)->next;
    if (*p) *p = m->next;
    m->stop = 1;
    cancel_audio(m);
    leave();
#ifdef _WIN32
    if (m->thread) {
        WaitForSingleObject(m->thread, INFINITE);
        CloseHandle(m->thread);
    }
#else
    if (m->thread) pthread_join(m->thread, NULL);
#endif
    free(m);
}
