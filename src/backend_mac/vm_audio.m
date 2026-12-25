#import "vm_audio.h"
#import <AudioToolbox/AudioToolbox.h>
#include "headless_vm.h"
#include "microphone.h"
#include "idd_io.h"
#include "../../tools/transport/asb_transport.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#define PCM_RING_SZ (1u << 20)
#define PCM_CAPACITY_MS 160u
#define PCM_PREROLL_BUFFERS 2u

static void microphoneInput(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer,
                            const AudioTimeStamp *time, UInt32 packets, const AudioStreamPacketDescription *descs)
{
    (void)time; (void)packets; (void)descs;
    asb_mic_samples(context,buffer->mAudioData,buffer->mAudioDataByteSize/2);
    AudioQueueEnqueueBuffer(queue,buffer,0,NULL);
}

void *asb_mic_capture_start(AsbMicrophone *mic, const char *endpoint)
{
    AudioStreamBasicDescription format = {ASB_MIC_RATE,kAudioFormatLinearPCM,
        kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,2,1,2,1,16,0};
    AudioQueueRef queue = NULL;
    if (AudioQueueNewInput(&format,microphoneInput,mic,NULL,NULL,0,&queue)) return NULL;
    CFStringRef device = CFStringCreateWithCString(NULL, endpoint, kCFStringEncodingUTF8);
    OSStatus err = device ? AudioQueueSetProperty(queue, kAudioQueueProperty_CurrentDevice, &device, sizeof(device)) : paramErr;
    if (device) CFRelease(device);
    if (err) {
        AudioQueueDispose(queue, true);
        return NULL;
    }
    for (unsigned i=0;i<4;++i) {
        AudioQueueBufferRef buf;
        if (AudioQueueAllocateBuffer(queue,ASB_MIC_FRAMES*2,&buf) || AudioQueueEnqueueBuffer(queue,buf,0,NULL)) {
            AudioQueueDispose(queue,true);
            return NULL;
        }
    }
    if (!AudioQueueStart(queue,NULL)) {
        for (unsigned i = 0; i < 50; ++i) {
            if (asb_mic_capture_poll(queue)) return queue;
            usleep(5000);
        }
    }
    AudioQueueDispose(queue,true);
    return NULL;
}

void asb_mic_capture_stop(void *source)
{
    AudioQueueStop(source,true);
    AudioQueueDispose(source,true);
}

int asb_mic_capture_poll(void *source)
{
    UInt32 running=0, size=sizeof(running);
    return !AudioQueueGetProperty(source,kAudioQueueProperty_IsRunning,&running,&size) && running;
}

static void speaker_output(void *u, AudioQueueRef aq, AudioQueueBufferRef buf);

@implementation AsbVmAudio {
    AsbMacHeadlessTarget _target;
    _Atomic BOOL _stop;
    int _audioFd;
    AudioQueueRef _aq;
    uint8_t *_pcm;
    uint32_t _pcmHead, _pcmTail, _pcmCapacity, _pcmFrameBytes, _pcmPreroll;
    uint8_t _pcmSilence;
    pthread_mutex_t _pcmLock;
    dispatch_group_t _worker;
}

- (instancetype)initWithVmId:(uint64_t)identity {
    self = [super init];
    if (!self) return nil;
    _audioFd = -1;
    pthread_mutex_init(&_pcmLock, NULL);
    if (!asb_mac_target(identity, &_target)) return nil;
    _pcm = malloc(PCM_RING_SZ);
    if (!_pcm) return nil;
    _worker = dispatch_group_create();
    dispatch_group_async(_worker, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self audioLoop];
    });
    return self;
}

- (void)setAudioMuted:(BOOL)muted {
    pthread_mutex_lock(&_pcmLock);
    _audioMuted = muted;
    _pcmHead = _pcmTail = 0;
    _pcmPreroll = PCM_PREROLL_BUFFERS;
    pthread_mutex_unlock(&_pcmLock);
}

- (void)stop {
    _stop = YES;
    pthread_mutex_lock(&_pcmLock);
    if (_audioFd >= 0) shutdown(_audioFd, SHUT_RDWR);
    pthread_mutex_unlock(&_pcmLock);
    dispatch_group_wait(_worker, DISPATCH_TIME_FOREVER);
}

- (void)dealloc {
    asb_mac_channel_release(_target.channel);
    free(_pcm);
    pthread_mutex_destroy(&_pcmLock);
}

- (void)pcmPush:(const uint8_t *)p len:(uint32_t)n {
    pthread_mutex_lock(&_pcmLock);
    if (_audioMuted || !_pcmCapacity || n % _pcmFrameBytes) {
        pthread_mutex_unlock(&_pcmLock); return;
    }
    uint32_t limit = _pcmCapacity - _pcmFrameBytes;
    if (n > limit) { p += n - limit; n = limit; }
    uint32_t used = (_pcmTail + _pcmCapacity - _pcmHead) % _pcmCapacity;
    if (n > limit - used) _pcmHead = (_pcmHead + n - (limit - used)) % _pcmCapacity;
    uint32_t first = MIN(n, _pcmCapacity - _pcmTail);
    memcpy(_pcm + _pcmTail, p, first);
    memcpy(_pcm, p + first, n - first);
    _pcmTail = (_pcmTail + n) % _pcmCapacity;
    pthread_mutex_unlock(&_pcmLock);
}
- (void)pcmPull:(uint8_t *)out len:(uint32_t)n {
    pthread_mutex_lock(&_pcmLock);
    uint32_t got = 0;
    if (!_audioMuted && _pcmCapacity) {
        uint32_t used = (_pcmTail + _pcmCapacity - _pcmHead) % _pcmCapacity;
        if (!used) _pcmPreroll = PCM_PREROLL_BUFFERS;
        else if (_pcmPreroll) --_pcmPreroll;
        else {
            got = MIN(n - n % _pcmFrameBytes, used);
            uint32_t first = MIN(got, _pcmCapacity - _pcmHead);
            memcpy(out, _pcm + _pcmHead, first);
            memcpy(out + first, _pcm, got - first);
            _pcmHead = (_pcmHead + got) % _pcmCapacity;
        }
    }
    if (got < n) memset(out + got, _pcmSilence, n - got);
    pthread_mutex_unlock(&_pcmLock);
}

- (void)audioLoop {
    while (!_stop) {
        int fd = asb_mac_channel_connect(&_target, ASB_CH_AUDIO, !strcasecmp(_target.os_type, "macOS") ? 500 : 2000);
        if (fd < 0) { if (_stop) break; usleep(200000); continue; }
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) { close(fd); break; }
        pthread_mutex_lock(&_pcmLock);
        if (_stop) {
            pthread_mutex_unlock(&_pcmLock);
            close(fd);
            break;
        }
        _audioFd = fd;
        pthread_mutex_unlock(&_pcmLock);

        AsbMicrophone *mic = NULL;
        AudioHeader h;
        if (idd_rd_full(fd, &h, sizeof(h)) && h.magic == AUDIO_HEADER_MAGIC &&
            [self audioQueueStart:&h]) {
            mic = asb_mic_open(_target.id, (uintptr_t)fd);
            for (;;) {
                if (_stop) break;
                AudioFrameHeader fh;
                if (!idd_rd_full(fd, &fh, sizeof(fh))) break;
                if (asb_mic_reply(mic, fh.bytes)) continue;
                uint32_t remaining = fh.bytes;
                if (!remaining || remaining > 4 * 1024 * 1024 || remaining % _pcmFrameBytes) break;
                uint8_t tmp[16384];
                while (remaining > 0) {
                    uint32_t chunk = MIN(remaining, (uint32_t)sizeof(tmp));
                    chunk -= chunk % _pcmFrameBytes;
                    if (!idd_rd_full(fd, tmp, (int)chunk)) { remaining = 0; goto closed; }
                    [self pcmPush:tmp len:chunk];
                    remaining -= chunk;
                }
            }
        }
    closed:
        asb_mic_close(mic);
        if (_aq) { AudioQueueStop(_aq, true); AudioQueueDispose(_aq, true); _aq = NULL; }
        pthread_mutex_lock(&_pcmLock);
        if (_audioFd == fd) _audioFd = -1;
        pthread_mutex_unlock(&_pcmLock);
        close(fd);
        if (!_stop) usleep(100000);
    }
}

- (BOOL)audioQueueStart:(const AudioHeader *)h {
    if (!_pcm || !h->sample_rate || h->sample_rate > 384000 || !h->channels || h->channels > 32 ||
        (h->format_tag == 1 ? (h->bits_per_sample != 8 && h->bits_per_sample != 16 &&
            h->bits_per_sample != 24 && h->bits_per_sample != 32) :
            (h->format_tag != 3 || (h->bits_per_sample != 32 && h->bits_per_sample != 64))))
        return NO;
    uint32_t frameBytes = h->channels * h->bits_per_sample / 8;
    if (h->block_align && h->block_align != frameBytes) return NO;
    AudioStreamBasicDescription asbd = {0};
    asbd.mSampleRate       = h->sample_rate;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = (h->format_tag == 3) ? (kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked)
                                                  : (kAudioFormatFlagIsPacked |
                                                     (h->bits_per_sample == 8 ? 0 : kAudioFormatFlagIsSignedInteger));
    asbd.mChannelsPerFrame = h->channels;
    asbd.mBitsPerChannel   = h->bits_per_sample;
    asbd.mBytesPerFrame    = frameBytes;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerPacket   = asbd.mBytesPerFrame;
    if (AudioQueueNewOutput(&asbd, speaker_output, (__bridge void *)self, NULL, NULL, 0, &_aq) != noErr) { _aq = NULL; return NO; }
    pthread_mutex_lock(&_pcmLock);
    _pcmHead = _pcmTail = 0;
    _pcmPreroll = PCM_PREROLL_BUFFERS;
    _pcmFrameBytes = frameBytes;
    _pcmSilence = h->format_tag == 1 && h->bits_per_sample == 8 ? 0x80 : 0;
    uint32_t frames = (uint32_t)MIN((uint64_t)PCM_RING_SZ / frameBytes,
                                   MAX(2ull, 1ull + (uint64_t)h->sample_rate * PCM_CAPACITY_MS / 1000));
    _pcmCapacity = frames * frameBytes;
    pthread_mutex_unlock(&_pcmLock);
    UInt32 bufBytes = MAX(1u, h->sample_rate / 100) * frameBytes;
    for (int i = 0; i < 3; i++) {
        AudioQueueBufferRef b;
        if (AudioQueueAllocateBuffer(_aq, bufBytes, &b) != noErr) return NO;
        memset(b->mAudioData, _pcmSilence, bufBytes);
        b->mAudioDataByteSize = bufBytes;
        if (AudioQueueEnqueueBuffer(_aq, b, 0, NULL) != noErr) return NO;
    }
    return AudioQueueStart(_aq, NULL) == noErr;
}

@end

static void speaker_output(void *u, AudioQueueRef aq, AudioQueueBufferRef buf)
{
    AsbVmAudio *o = (__bridge AsbVmAudio *)u;
    uint32_t cap = buf->mAudioDataByteSize;
    [o pcmPull:(uint8_t *)buf->mAudioData len:cap];
    buf->mAudioDataByteSize = cap;
    AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
}
