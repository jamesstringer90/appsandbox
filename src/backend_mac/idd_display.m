#include "asb_events.h"
#include "idd_io.h"
/*
 * idd_display.m -- live Windows-guest IDD desktop + input over ivshmem (ch2 + ch3).
 *
 * Production host-side IDD DISPLAY consumer for ivshmem Windows guests, the peer
 * of vz_display.m. ("IDD" = the guest's Indirect Display Driver / VDD; this is its
 * host-side window, not tied to QEMU — QEMU just happens to carry the transport.) It connects the VDD's ch2 DISPLAY stream and ch3 INPUT stream
 * through the existing AsbIvshmemTransport (-connectChannel:timeoutMs:), which
 * returns a blocking AF_UNIX fd bridged to the slot's rings by a background pump.
 * So this file never touches the rings directly: it blocking-reads the VDD wire
 * protocol off the ch2 fd into a framebuffer, and blocking-writes InputPacket
 * records to the ch3 fd. A reconnect (EOF) makes the VDD send a fresh full frame,
 * exactly like reopening the IDD window on a Windows host.
 *
 * The ring reads/writes go through the transport's fd bridge (the controller never touches
 * the rings directly), and all per-connection state lives in the controller so multiple VMs
 * each get their own window.
 */

#import "idd_display.h"
#import "asb_core_mac.h"
#import "asb_ivshmem_transport.h"
#import "asb_gpu_display.h"
#import "vm_dir.h"
#import "agent_overlay.h"
#import "vm_gamepad.h"
#include "headless_vm.h"
#include "../../tools/transport/asb_clipboard_temp.h"
#import <AudioToolbox/AudioToolbox.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <IOSurface/IOSurface.h>
#import <Carbon/Carbon.h>
#import <IOKit/hidsystem/IOLLEvent.h>

#include <unistd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <fcntl.h>
#include "../../tools/transport/asb-gpu-host-readiness.h"
#include <dlfcn.h>
#include <pwd.h>
#include <sys/stat.h>
#include <mach/mach_time.h>
#include "../../tools/transport/asb_transport.h"   /* ASB_CH_DISPLAY/INPUT/AUDIO/CLIPBOARD[_READER], AsbCursor, ASB_CURSOR_MAGIC */
#include "../core/input_router.h"
#include "../../tools/transport/asb_gpu_display.h"

enum { DirectReceiveToDraw,DirectDrawableWait,DirectViewerGpu,
       DirectReceiveToPresentedCallback,DirectArrivalInterval,DirectReceiveToPresented,
       DirectPresentedToCallback,DirectReceiveToGpuComplete,DirectEncodeCpu,DirectTimingCount,DirectTimingCapacity=512 };
static const char *directTimingNames[]={"receiveToDrawMs","nextDrawableMs","viewerGpuMs","receiveToPresentedCallbackMs","receivedFrameIntervalMs","receiveToPresentedMs","presentedToCallbackMs","receiveToGpuCompleteCallbackMs","encodeCpuMs"};

typedef struct {
    uint64_t actuallyPresented, reportedPresented, metricOverflow, lastDrawnReceivedTicks;
    uint64_t displayed;
    CFTimeInterval presentationReportTime;
    BOOL enabled, inputEnabled, report;
    double timing[DirectTimingCount][DirectTimingCapacity];
    unsigned timingCount[DirectTimingCount];
} AsbViewerMetrics;

static double direct_milliseconds(uint64_t start,uint64_t end) {
    static mach_timebase_info_data_t timebase;
    static dispatch_once_t once;
    dispatch_once(&once,^{mach_timebase_info(&timebase);});
    return end>=start?(double)(end-start)*timebase.numer/timebase.denom/1e6:0;
}
// All aggregation runs on the main queue. GPU callbacks only enqueue scalars.
static void direct_timing(AsbViewerMetrics *state,unsigned metric,double value) {
    unsigned n=state->timingCount[metric];
    if(n<DirectTimingCapacity){state->timing[metric][n]=value;state->timingCount[metric]++;}
    else state->metricOverflow++;
}
static int direct_compare_double(const void *a,const void *b) {
    double x=*(const double *)a,y=*(const double *)b;return (x>y)-(x<y);
}
static void direct_report_timing(AsbViewerMetrics *state) {
    fprintf(stdout,"{\"directTiming\":true,\"actuallyPresented\":%llu,\"overflow\":%llu,\"metrics\":{",
        (unsigned long long)state->actuallyPresented,(unsigned long long)state->metricOverflow);
    BOOL comma=NO;
    for(unsigned i=0;i<DirectTimingCount;i++) {
        unsigned n=state->timingCount[i];if(!n)continue;
        double *values=state->timing[i],sum=0;
        for(unsigned j=0;j<n;j++)sum+=values[j];
        qsort(values,n,sizeof(*values),direct_compare_double);
        fprintf(stdout,"%s\"%s\":{\"samples\":%u,\"mean\":%.3f,\"p50\":%.3f,\"p95\":%.3f,\"max\":%.3f}",
            comma?",":"",directTimingNames[i],n,sum/n,values[(n-1)/2],values[(n-1)*95/100],values[n-1]);
        comma=YES;state->timingCount[i]=0;
    }
    fprintf(stdout,"}}\n");state->metricOverflow=0;
}


/* ---- VDD wire protocol (mirror of tools/vdd/vdd.h + src/backend_win/vm_display_idd.c).
 * The VDD pushes the same stream it sends over HvSocket on a
 * Windows host: VDD_FRAME (header + dirty rects + pixels) and VDD_CURSOR (header + shape). ---- */
#define VDD_FRAME_MAGIC    0x52465341u        /* 'ASFR' */
#define VDD_CURSOR_MAGIC   0x52435341u        /* 'ASCR' */
#define VDD_MAX_DIRTY      64u
#define VDD_MAX_CURSOR_DIM 256u
#define VDD_MAX_CURSOR_SIZE (4u * 1024u * 1024u)
#pragma pack(push, 1)
typedef struct { uint32_t magic, width, height, stride; uint64_t frame_seq; uint32_t dirty_rect_count; } WireFrameHeader;
typedef struct { int32_t left, top, right, bottom; } WireRect;   /* Windows RECT */
typedef struct {
    uint32_t magic; int32_t x, y; uint32_t visible, shape_updated, shape_id,
             width, height, pitch, xhot, yhot, cursor_type, shape_data_size;
} WireCursorHeader;
#pragma pack(pop)

#define PCM_RING_SZ        (1u << 20)          /* 1 MiB PCM jitter buffer */
/* ---- ch5/ch6 CLIPBOARD wire protocol (mirror of src/backend_win/vm_clipboard.c). Host is the
 * connector on both: ch5 = Mac->Win writer, ch6 = Win->Mac reader.
 * FORMAT_LIST -> DATA_REQ -> DATA_RESP; the guest sends CLIP_READY_MAGIC once it accepts. ---- */
#define CLIP_MAGIC          0x504C4341u       /* 'ACLP' */
#define CLIP_READY_MAGIC    0x59444C43u       /* 'CLDY' */
#define CLIP_MSG_FORMAT_LIST      1
#define CLIP_MSG_FORMAT_DATA_REQ  2
#define CLIP_MSG_FORMAT_DATA_RESP 3
#define CLIP_MSG_FILE_DATA        4
#define CLIP_MSG_SYNC_ENABLE      12
/* Windows clipboard format IDs we bridge (synthetic >=0xC000 for named/registered formats). */
#define WF_TEXT   13u                          /* CF_UNICODETEXT */
#define WF_DIB    8u                           /* CF_DIB */
#define WF_HDROP  15u                          /* CF_HDROP */
#define WF_HTML   0xC010u                      /* "HTML Format" */
#define WF_RTF    0xC011u                      /* "Rich Text Format" */
#pragma pack(push, 1)
typedef struct { uint32_t magic, msg_type, format, data_size; } ClipHeader;
typedef struct { uint32_t path_len; uint64_t file_size; uint8_t is_directory; } ClipFileInfo;
#pragma pack(pop)

/* pthread trampolines + the blocking fd reader/writer (defined after the controller; used by it). */
void *idd_display_thread(void *arg);
void *idd_input_thread(void *arg);
void *idd_audio_thread(void *arg);
void *idd_clip_writer_thread(void *arg);
void *idd_clip_reader_thread(void *arg);
int   idd_rd_full(int fd, void *buf, int len);
static BOOL idd_clip_discard(int fd, uint32_t length) {
    uint8_t bytes[4096];
    while (length) {
        int count = length > sizeof(bytes) ? (int)sizeof(bytes) : (int)length;
        if (!idd_rd_full(fd, bytes, count)) return NO;
        length -= (uint32_t)count;
    }
    return YES;
}
/* AudioQueue output callback: pull from the owning window's PCM jitter buffer (pad silence on underrun). */
static void idd_aq_cb(void *u, AudioQueueRef aq, AudioQueueBufferRef buf);
/* Clipboard format converters (Windows wire form <-> Mac pasteboard data). */
static NSData *idd_cfhtml_to_html(const uint8_t *d, uint32_t n);
static NSData *idd_html_to_cfhtml(NSData *frag);
static NSData *idd_dib_to_png(const uint8_t *d, uint32_t n);
static NSData *idd_image_to_dib(NSData *img);
/* Aspect-preserving fit (letterbox); shared by the Metal render (viewport/scissor), input mapping, and
   the cursor scale. Defined near IddDisplayView; forward-declared here for renderMetal above it. */
static CGRect idd_letterbox(double viewW, double viewH, double frameW, double frameH, double *outScale);

/* macOS virtual keycode -> Windows VK (US layout). Built once. */
static uint8_t g_vk[128];
static pthread_once_t g_vkOnce = PTHREAD_ONCE_INIT;
static void build_keymap(void)
{
    memset(g_vk, 0, sizeof(g_vk));
    /* letters */
    g_vk[0x00]='A'; g_vk[0x0B]='B'; g_vk[0x08]='C'; g_vk[0x02]='D'; g_vk[0x0E]='E';
    g_vk[0x03]='F'; g_vk[0x05]='G'; g_vk[0x04]='H'; g_vk[0x22]='I'; g_vk[0x26]='J';
    g_vk[0x28]='K'; g_vk[0x25]='L'; g_vk[0x2E]='M'; g_vk[0x2D]='N'; g_vk[0x1F]='O';
    g_vk[0x23]='P'; g_vk[0x0C]='Q'; g_vk[0x0F]='R'; g_vk[0x01]='S'; g_vk[0x11]='T';
    g_vk[0x20]='U'; g_vk[0x09]='V'; g_vk[0x0D]='W'; g_vk[0x07]='X'; g_vk[0x10]='Y';
    g_vk[0x06]='Z';
    /* number row */
    g_vk[0x12]='1'; g_vk[0x13]='2'; g_vk[0x14]='3'; g_vk[0x15]='4'; g_vk[0x17]='5';
    g_vk[0x16]='6'; g_vk[0x1A]='7'; g_vk[0x1C]='8'; g_vk[0x19]='9'; g_vk[0x1D]='0';
    /* whitespace / edit */
    g_vk[0x24]=0x0D; /* Return */     g_vk[0x35]=0x1B; /* Esc */
    g_vk[0x31]=0x20; /* Space */      g_vk[0x30]=0x09; /* Tab */
    g_vk[0x33]=0x08; /* Backspace */  g_vk[0x75]=0x2E; /* Delete(fwd) */
    /* arrows */
    g_vk[0x7B]=0x25; g_vk[0x7C]=0x27; g_vk[0x7D]=0x28; g_vk[0x7E]=0x26;
    /* nav cluster */
    g_vk[0x73]=0x24; /* Home */ g_vk[0x77]=0x23; /* End */
    g_vk[0x74]=0x21; /* PgUp */ g_vk[0x79]=0x22; /* PgDn */
    /* function keys */
    g_vk[0x7A]=0x70; g_vk[0x78]=0x71; g_vk[0x63]=0x72; g_vk[0x76]=0x73;
    g_vk[0x60]=0x74; g_vk[0x61]=0x75; g_vk[0x62]=0x76; g_vk[0x64]=0x77;
    g_vk[0x65]=0x78; g_vk[0x6D]=0x79; g_vk[0x67]=0x7A; g_vk[0x6F]=0x7B;
    /* punctuation (US layout) */
    g_vk[0x29]=0xBA; g_vk[0x18]=0xBB; g_vk[0x2B]=0xBC; g_vk[0x1B]=0xBD;
    g_vk[0x2F]=0xBE; g_vk[0x2C]=0xBF; g_vk[0x32]=0xC0; g_vk[0x21]=0xDB;
    g_vk[0x2A]=0xDC; g_vk[0x1E]=0xDD; g_vk[0x27]=0xDE;
}

/* Set-1 make codes; 0xe000 marks the Windows E0 prefix. */
#include "input_keys.h"

static BOOL idd_modifier_down(NSEventModifierFlags flags, unsigned short kc) {
    NSEventModifierFlags side = 0, pair = 0, common = 0;
    switch (kc) {
    case kVK_Shift:        side = NX_DEVICELSHIFTKEYMASK; pair = NX_DEVICERSHIFTKEYMASK; common = NSEventModifierFlagShift; break;
    case kVK_RightShift:   side = NX_DEVICERSHIFTKEYMASK; pair = NX_DEVICELSHIFTKEYMASK; common = NSEventModifierFlagShift; break;
    case kVK_Control:      side = NX_DEVICELCTLKEYMASK; pair = NX_DEVICERCTLKEYMASK; common = NSEventModifierFlagControl; break;
    case kVK_RightControl: side = NX_DEVICERCTLKEYMASK; pair = NX_DEVICELCTLKEYMASK; common = NSEventModifierFlagControl; break;
    case kVK_Option:       side = NX_DEVICELALTKEYMASK; pair = NX_DEVICERALTKEYMASK; common = NSEventModifierFlagOption; break;
    case kVK_RightOption:  side = NX_DEVICERALTKEYMASK; pair = NX_DEVICELALTKEYMASK; common = NSEventModifierFlagOption; break;
    case kVK_Command:      side = NX_DEVICELCMDKEYMASK; pair = NX_DEVICERCMDKEYMASK; common = NSEventModifierFlagCommand; break;
    case kVK_RightCommand: side = NX_DEVICERCMDKEYMASK; pair = NX_DEVICELCMDKEYMASK; common = NSEventModifierFlagCommand; break;
    default: return NO;
    }
    if (!(flags & common)) return NO;
    return (flags & (side | pair)) ? (flags & side) != 0 : YES;
}

/* extended-key keycodes (arrows + nav + fwd-delete) */
static int is_extended(unsigned short kc)
{
    switch (kc) {
    case 0x7B: case 0x7C: case 0x7D: case 0x7E:   /* arrows */
    case 0x73: case 0x77: case 0x74: case 0x79:   /* home/end/pgup/pgdn */
    case 0x75:                                    /* fwd delete */
        return 1;
    }
    return 0;
}

/* Private WindowServer hotkey controls; resolve at runtime so an unavailable API
   disables capture without preventing the viewer from opening. */
static int32_t (*idd_cgs_connection)(void);
static CGError (*idd_cgs_get_hotkeys)(int32_t, int *);
static CGError (*idd_cgs_set_hotkeys)(int32_t, int);
static void idd_load_hotkey_api(void)
{
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        idd_cgs_connection = dlsym(RTLD_DEFAULT, "_CGSDefaultConnection");
        idd_cgs_get_hotkeys = dlsym(RTLD_DEFAULT, "CGSGetGlobalHotKeyOperatingMode");
        idd_cgs_set_hotkeys = dlsym(RTLD_DEFAULT, "CGSSetGlobalHotKeyOperatingMode");
    });
}

/* Resolve the GUI console user (the one who will paste) so root-created clipboard files can be chowned
   to them. The daemon runs as root (for vmnet), where NSTemporaryDirectory() is root's PRIVATE temp,
   unreadable by the logged-in user — see -clipRecvFiles. Prefer /dev/console's owner (the logged-in GUI
   user); fall back to SUDO_USER. Returns NO if no non-root target can be identified. */
static BOOL idd_console_user(uid_t *uid, gid_t *gid)
{
    struct stat st;
    if (stat("/dev/console", &st) == 0 && st.st_uid != 0) {
        struct passwd *pw = getpwuid(st.st_uid);
        *uid = st.st_uid; *gid = pw ? pw->pw_gid : st.st_gid;
        return YES;
    }
    const char *su = getenv("SUDO_USER");
    if (su && *su) {
        struct passwd *pw = getpwnam(su);
        if (pw && pw->pw_uid != 0) { *uid = pw->pw_uid; *gid = pw->pw_gid; return YES; }
    }
    return NO;
}

/* ---- Build an NSCursor from the VDD cursor record. Both QueryHardwareCursor3 types are 32bpp BGRA:
   ALPHA(2)=premultiplied; MASKED_COLOR(1)=BGR with the alpha channel as the AND mask (0xFF=transparent).
   Mirrors create_cursor_from_bitmap in vm_display_idd.c. A hidden guest
   cursor maps to a fully transparent cursor so the pointer disappears over the view. ---- */
static void cur_data_free(void *info, const void *data, size_t size) { (void)info; (void)size; free((void *)data); }

static BOOL idd_cursor_geometry_valid(uint32_t width, uint32_t height, uint32_t pitch,
                                      uint32_t xhot, uint32_t yhot,
                                      uint32_t cursorType, uint32_t imageSize)
{
    if (width == 0 || height == 0 || width > VDD_MAX_CURSOR_DIM || height > VDD_MAX_CURSOR_DIM ||
        xhot >= width || yhot >= height ||
        (cursorType != 1 && cursorType != 2) || imageSize == 0 || imageSize > VDD_MAX_CURSOR_SIZE)
        return NO;
    uint64_t rowBytes = (uint64_t)width * 4u;
    return (uint64_t)pitch >= rowBytes && (uint64_t)pitch * height <= imageSize;
}

static NSCursor *buildGuestCursor(AsbCursor *cur, double scale)
{
    if (scale <= 0) scale = 1.0;
    if (!cur->visible) {
        NSImage *blank = [[NSImage alloc] initWithSize:NSMakeSize(1, 1)];
        return [[NSCursor alloc] initWithImage:blank hotSpot:NSZeroPoint];
    }
    uint32_t w = cur->width, h = cur->height, pitch = cur->pitch, type = cur->cursor_type;
    if (!idd_cursor_geometry_valid(w, h, pitch, cur->xhot, cur->yhot, type, cur->image_size)) return nil;
    const uint8_t *src = (const uint8_t *)cur + sizeof(AsbCursor);
    size_t rowBytes = (size_t)w * 4u;
    size_t outsz = rowBytes * h;
    uint8_t *cpy = malloc(outsz);
    if (!cpy) return nil;
    for (uint32_t row = 0; row < h; row++) {
        const uint8_t *s = src + (size_t)row * pitch;
        uint8_t *d = cpy + (size_t)row * rowBytes;
        if (type == 2) {
            memcpy(d, s, rowBytes);                               /* ALPHA: premultiplied BGRA */
        } else {
            for (uint32_t c = 0; c < w; c++) {                    /* MASKED_COLOR: AND mask in alpha */
                uint8_t B = s[c*4+0], G = s[c*4+1], R = s[c*4+2], A = s[c*4+3];
                if (A == 0) {                                     /* opaque colour */
                    d[c*4+0] = B; d[c*4+1] = G; d[c*4+2] = R; d[c*4+3] = 255;
                } else if (B || G || R) {                         /* XOR/invert pixel (e.g. I-beam strokes) */
                    d[c*4+0] = 0; d[c*4+1] = 0; d[c*4+2] = 0; d[c*4+3] = 255;  /* approximate as opaque black */
                } else {                                          /* transparent */
                    d[c*4+0] = 0; d[c*4+1] = 0; d[c*4+2] = 0; d[c*4+3] = 0;
                }
            }
        }
    }
    CGColorSpaceRef cs2 = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef cdp = CGDataProviderCreateWithData(NULL, cpy, outsz, cur_data_free);
    CGImageRef cg = CGImageCreate(w, h, 8, 32, rowBytes, cs2,
        kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little, cdp, NULL, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(cdp);
    CGColorSpaceRelease(cs2);
    if (!cg) return nil;
    /* Display at content scale (VM px * window/guest ratio). The NSImage is in points; the OS then
       applies the retina backing factor, so the cursor matches the scaled frame on a retina display. */
    NSImage *img = [[NSImage alloc] initWithCGImage:cg size:NSMakeSize(w * scale, h * scale)];
    CGImageRelease(cg);
    return [[NSCursor alloc] initWithImage:img hotSpot:NSMakePoint(cur->xhot * scale, cur->yhot * scale)];
}

/* ================================================================================
 * IddDisplayView -- frame-rendering + input NSView. The owning controller stashes the
 * reconstructed frame (render buffer) + cursor + geometry under its lock; this view's
 * render timer copies the working buffer into the render buffer when a new frame arrives
 * (so drawRect never races the ch2 reader) and applies the VDD HW cursor as its NSCursor.
 * Input (coalesced moves + discrete events) is written to the ch3 fd by the controller.
 * ================================================================================ */
@class IddDisplayWindow;
static __weak IddDisplayWindow *g_hotkeyOwner;
static __weak IddDisplayWindow *g_mouseOwner;

@interface IddClipboardFiles : NSObject
@property (nonatomic, assign) AsbClipboardTemp *temp;
@end

@implementation IddClipboardFiles
- (void)dealloc {
    asb_clipboard_temp_discard(_temp);
}
@end

@interface IddDisplayView : NSView
@property (nonatomic, weak) IddDisplayWindow *owner;
@property (nonatomic, strong) NSTrackingArea *track;
- (void)updateGuestCursor;   /* mirror the guest HW cursor onto this view's NSCursor (render timer) */
- (void)recordAbsoluteMove:(NSPoint)point;
@end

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

@interface IddDisplayWindow () <NSWindowDelegate>
@property (nonatomic, copy)   NSString *name;
@property (nonatomic, strong) AsbIvshmemTransport *transport;
@property (nonatomic, strong) IddDisplayView *view;
@property (nonatomic, strong) NSTimer *timer;

/* ch2/ch3/ch4/ch5/ch6 reader loops, run on pthreads via the C trampolines below. */
- (void)displayLoop;
- (void)inputLoop;
- (void)audioLoop;
- (void)clipWriterLoop;
- (void)clipReaderLoop;
/* ch4 audio: published fd (so teardown can shutdown() the blocking recv) + PCM jitter buffer. */
- (void)pcmPush:(const uint8_t *)p len:(uint32_t)n;
- (void)pcmPull:(uint8_t *)out len:(uint32_t)n;
- (BOOL)audioQueueStart:(const AudioHeader *)h;
/* ch5/ch6 clipboard: published fds for teardown + protocol helpers. */
- (void)setClipWriterFd:(int)fd;
- (void)setClipReaderFd:(int)fd;
- (BOOL)clipSendFormatList:(int)fd;
- (BOOL)clipServe:(int)fd format:(uint32_t)fmt;
- (BOOL)clipSendFileEntry:(int)fd full:(NSString *)full rel:(NSString *)rel generation:(uint64_t)generation;
- (BOOL)clipFetch:(int)fd format:(uint32_t)fmt pbType:(NSString *)pbType
            items:(NSMutableDictionary *)items urls:(NSMutableArray *)urls files:(IddClipboardFiles *)files;
- (BOOL)clipRecvFiles:(int)fd urls:(NSMutableArray *)urls files:(IddClipboardFiles *)files;
/* View callbacks (main thread): render-buffer + cursor access and input dispatch. */
- (void)renderTick;
- (void)renderMetal;   /* the view calls this on resize so the frame redraws synchronously while dragging */
- (void)scheduleRender;
- (void)startGpuDisplay:(DisplayGpuPacket)packet fd:(int)fd;
- (void)stopGpuDisplay;
- (uint32_t)frameWidth;
- (uint32_t)frameHeight;
- (NSCursor *)currentCursorForScale:(double)scale;
- (NSCursor *)appliedCursor;
- (void)sendInput:(uint32_t)type p1:(uint32_t)p1 p2:(uint32_t)p2 p3:(uint32_t)p3;
- (void)enqueueInputLocked:(InputPacket)packet;
- (void)recordMoveX:(double)x y:(double)y width:(uint32_t)width height:(uint32_t)height;
- (void)flushMove;
- (BOOL)recordRelativeMove:(NSEvent *)event;
- (void)releaseMouseCapture;
- (void)updateMouseCapture;
- (void)discardMouseMovesLocked;
- (void)beginMousePosition;
- (void)fallbackMousePosition;
- (void)finishMousePosition:(InputPacket)reply connection:(uint64_t)connection;
- (void)forwardKeyEvent:(NSEvent *)event;
- (BOOL)handleUnicode:(NSString *)text;
- (void)releaseHeldKeys;
- (void)releaseKeyboardCapture;
- (void)updateKeyboardCapture;
- (BOOL)canMatchWindowSize:(BOOL *)smallModes;
- (void)updateDisplaySize:(BOOL)follow;
- (void)flushDisplaySize;
- (void)scheduleDisplaySize;
- (void)toggleMatchWindowSize:(id)sender;
- (BOOL)readDisplay:(int)fd bytes:(void *)bytes length:(int)length
            session:(uint64_t)session idle:(BOOL)idle;
@end

@implementation IddDisplayWindow {
    AsbGamepads *_gamepads;
    AsbMacInput *_asbInput;
    AsbAgentOverlay *_agentOverlay;
    /* ch2 framebuffer, reconstructed from the VDD wire stream by the reader thread. The reader writes
       _fb (+ bumps _fbSeq under _fbLock); the render timer copies it once into a GPU surface when _fbSeq
       advances, so the GPU never races the reader. */
    uint8_t          *_fb;          /* working buffer (reader thread) */
    uint32_t          _fbW, _fbH, _fbStride;
    BOOL              _fbValid;
    volatile uint32_t _fbSeq;       /* bumped on each applied frame */
    uint32_t          _renderSeq;   /* last _fbSeq uploaded to the GPU */
    pthread_mutex_t   _fbLock;
    BOOL              _matchWindowPreferred, _matchWindow, _followDisplaySize, _adjustingDisplaySize, _fullscreenSizing;
    BOOL              _windowsGuest, _resizeSupported, _smallModes, _refreshSupported, _hasDisplayFrame, _displaySizing;
    uint32_t          _guestRefresh;
    uint32_t          _guestSizeMode, _displayGeneration;
    uint64_t          _displaySession;
    BOOL              _gpuPresentationPending;
    DisplayGpuPacket  _sizeRequest, _lastSizeRequest;
    NSSize            _normalMinSize, _normalMaxSize;

    /* Metal GPU render (zero-copy, mirrors the Windows D3D11 path). The reconstructed frame is copied
       ONCE into a pool of IOSurface-backed MTLTextures (the same Map+memcpy floor Windows has), then the
       GPU SAMPLES that surface in place — no CPU→GPU upload — with a LINEAR (bilinear) sampler into a
       letterboxed viewport+scissor, exactly like compute_letterbox + the D3D11 viewport. The CAMetalLayer
       is the view's backing layer; triple-buffered with an in-flight semaphore. */
    id<MTLDevice>              _mtlDev;
    id<MTLCommandQueue>        _mtlQ;
    id<MTLRenderPipelineState> _mtlPS;
    id<MTLRenderPipelineState> _mtlHdrPS;
    id<MTLRenderPipelineState> _mtlPqPS;
    BOOL _gpuColorPQ;
    id<MTLSamplerState>        _mtlSamp;
    CAMetalLayer              *_metalLayer;   /* == the view's backing layer */
    AsbViewerMetrics           _viewerMetrics;
    NSUInteger                 _framesInFlight;
    NSUInteger                 _surfaceReads[3];
    BOOL                       _renderScheduled, _needsRedraw;
    AsbGpuDisplay              *_gpuDisplay;
    AsbGpuDisplayFrame         *_gpuFrame;
    NSString                  *_gpuSocketPath;
    uint64_t                   _gpuDisplaySession;
    BOOL                       _confirmGpuPresentation, _clearGpuFrame, _gpuOutputFP16;
    uint64_t                   _gpuOutputRange;
    #define IDD_SURF_COUNT 3
    IOSurfaceRef               _surf[IDD_SURF_COUNT];
    id<MTLTexture>             _surfTex[IDD_SURF_COUNT];
    uint32_t                   _surfW, _surfH;
    int                        _frontIdx;     /* last surface written = what the GPU samples */
    BOOL                       _frontValid;
    CGSize                     _drawableSize;

    /* Guest cursor stashed by the ch2 reader (AsbCursor blob + shape bytes), applied on the
       main thread by the render timer (rebuilt on shape/visibility/scale change). */
    pthread_mutex_t   _curLock;
    uint8_t          *_curBlob;     /* sizeof(AsbCursor) + image bytes */
    volatile uint32_t _curBlobSeq;
    uint32_t          _curBlobApplied;
    double            _curScale;
    NSCursor         *_nsCursor;
    BOOL              _displayReady;
    BOOL              _cursorKnown;
    BOOL              _guestCursorVisible;

    int               _hasMove;
    double            _moveX, _moveY;
    uint32_t          _moveWidth, _moveHeight;
    double            _relativeX, _relativeY;
    NSTimeInterval    _mousePositionDeadline, _mousePositionResumeTime;

    id                _eventMonitor;
    BOOL              _transmitHotkeys;
    BOOL              _hotkeysCaptured;
    int32_t           _hotkeyConnection;
    int               _savedHotkeyMode;
    NSUInteger        _trackingMenus;
    BOOL              _heldKeys[128];
    pid_t             _postedKeys[128];
    InputPacket       _heldPackets[128];

    /* Published reader fds shared with teardown. */
    pthread_mutex_t   _inputLock;

    /* Input send queue: the AppKit main thread (-sendInput:) enqueues InputPackets here and returns
       immediately; the input worker thread (inputLoop) drains it and does the actual ch3 send +
       reconnect. This is what makes the window structurally immune to a guest input-helper/agent/VDD
       restart — ch3 backpressure or a dead slot can only ever stall the worker, never the UI (or the
       HTTP API served on the main run loop). Bounded ring, drop-OLDEST when full (input is droppable;
       the latest mouse position wins). Guarded by _inqLock; the worker waits on _inqCond. */
    #define IDD_INQ_CAP 256
    InputPacket       _inq[IDD_INQ_CAP];
    uint32_t          _inqHead, _inqTail;
    BOOL              _inputReady;
    int               _keyboardVersion;
    int               _mouseVersion;
    BOOL              _relativeMouse;
    uint32_t          _mousePositionRequest, _mousePositionSerial;
    uint64_t          _inputConnection, _mouseCaptureConnection, _mouseMoveGeneration;
    pthread_mutex_t   _inqLock;
    pthread_cond_t    _inqCond;
    /* Display thread's current ch2 fd, published so teardown can shutdown() it to unblock the
       thread's blocking recv (idd_rd_full). Guarded by _inputLock (shared fd-publication lock). */
    volatile int      _displayFd;

    /* ch4 AUDIO. The reader thread connects ch4, reads the AudioHeader + PCM frames into the PCM
       jitter buffer; a CoreAudio AudioQueue callback pulls from it. _audioFd is published (like
       _displayFd) so teardown can shutdown() the blocking recv. */
    volatile int      _audioFd;
    AudioQueueRef     _aq;
    uint8_t          *_pcm;          /* PCM_RING_SZ jitter buffer */
    volatile uint32_t _pcmHead, _pcmTail;
    uint32_t          _pcmCapacity, _pcmFrameBytes;
    uint8_t           _pcmSilence;
    pthread_mutex_t   _pcmLock;

    /* ch5/ch6 CLIPBOARD published fds (guarded by _inputLock, the shared fd-publication lock). The
       NSPasteboard changeCount we set ourselves, so the writer doesn't echo a Windows->Mac paste
       straight back. */
    volatile int      _clipWriterFd;   /* ch5 Mac->Win */
    volatile int      _clipReaderFd;   /* ch6 Win->Mac */
    _Atomic long      _clipSuppress;
    _Atomic BOOL      _shareClipboard;
    _Atomic BOOL      _clipSyncEnabled;
    _Atomic uint64_t  _clipGeneration;

    /* Reader threads + lifecycle. _stop is set on close; the threads connect, loop, and exit. */
    pthread_t         _displayThread;
    pthread_t         _inputThread;
    pthread_t         _audioThread;
    pthread_t         _clipWriterThread;
    pthread_t         _clipReaderThread;
    BOOL              _threadsStarted;
    volatile int      _stop;
}

- (instancetype)initWithName:(NSString *)name
                   transport:(AsbIvshmemTransport *)transport vmId:(uint64_t)vmId
                    metalGpu:(BOOL)metalGpu
{
    pthread_once(&g_vkOnce, build_keymap);

    NSRect frame = NSMakeRect(0, 0, 1280, 720);
    NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                              NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    AsbViewerWindow *window = [[AsbViewerWindow alloc] initWithContentRect:frame
                                                  styleMask:style
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
    window.title = [NSString stringWithFormat:@"%@ — Display", name];
    [window setAcceptsMouseMovedEvents:YES];
    [window center];

    self = [super initWithWindow:window];
    if (!self) return nil;

    _name = [name copy];
    _vmId = vmId;
    AsbVmMac *vm = asb_mac_vm_find_by_id(vmId);
    _windowsGuest = vm && !strcasecmp(vm->os_type, "Windows");
    window.vmName = _name;
    __weak IddDisplayWindow *weakSelf = self;
    window.populateViewerOptions = ^(NSMenu *menu) { [weakSelf populateViewerOptions:menu]; };
    window.gridDidShow = ^{ [weakSelf updateDisplaySize:NO]; };
    window.vmId = self.vmId;
    _transport = transport;
    if (metalGpu)
        _gpuSocketPath = [transport.backingPath.stringByDeletingLastPathComponent
            stringByAppendingPathComponent:@ASB_GPU_DISPLAY_SOCKET_NAME];
    const char *metrics = getenv("ASB_DIRECT_METRICS");
    _viewerMetrics.enabled = metrics && !strcmp(metrics, "1");
    const char *stats = getenv("ASB_VIEWER_STATS");
    _viewerMetrics.report = _viewerMetrics.enabled || (stats && !strcmp(stats, "1"));
    const char *inputMetrics = getenv("ASB_DIRECT_INPUT_METRICS");
    _viewerMetrics.inputEnabled = inputMetrics && !strcmp(inputMetrics, "1");
    _stop = 1;
    _displayFd = -1;
    _audioFd = -1;
    _clipWriterFd = -1;
    _clipReaderFd = -1;
    atomic_init(&_clipSuppress, -1);
    atomic_init(&_shareClipboard, YES);
    atomic_init(&_clipSyncEnabled, NO);
    atomic_init(&_clipGeneration, 1);
    _pcm = malloc(PCM_RING_SZ);
    pthread_mutex_init(&_fbLock, NULL);
    pthread_mutex_init(&_curLock, NULL);
    pthread_mutex_init(&_inputLock, NULL);
    pthread_mutex_init(&_pcmLock, NULL);
    pthread_mutex_init(&_inqLock, NULL);
    pthread_cond_init(&_inqCond, NULL);

    _view = [[IddDisplayView alloc] initWithFrame:frame];
    _view.owner = self;
    _view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    window.contentView = _view;
    window.delegate = self;
    _normalMinSize = window.contentMinSize;
    _normalMaxSize = window.contentMaxSize;
    [self loadDisplaySettings];
    [self setupMetal];
    return self;
}

#pragma mark - Display settings and keyboard capture

- (void)saveDisplaySettings {
    NSError *error = nil;
    if (![VmDir saveDisplaySettings:@{@"transmitKeyboardHotkeys": @(_transmitHotkeys ? 1 : 0),
                                      @"matchWindowSize": @(_matchWindowPreferred ? 1 : 0)} forVm:self.name error:&error])
        NSLog(@"IDD [%@]: Could not save display settings: %@", self.name, error);
}

- (void)loadDisplaySettings {
    NSDictionary *settings = [VmDir displaySettingsForVm:self.name];
    NSNumber *background = settings[@"microphoneInBackground"];
    ((AsbViewerWindow *)self.window).microphoneInBackground = [background isKindOfClass:NSNumber.class] && background.intValue == 1;
    NSNumber *match = settings[@"matchWindowSize"];
    _matchWindowPreferred = ![match isKindOfClass:NSNumber.class] || match.boolValue;
    if (!settings.count) { [self saveDisplaySettings]; return; }
    id value = settings[@"transmitKeyboardHotkeys"];
    if ([value isKindOfClass:NSNumber.class]) _transmitHotkeys = [value boolValue];
    value = settings[@"shareClipboard"];
    if ([value isKindOfClass:NSNumber.class]) atomic_store(&_shareClipboard, [value boolValue]);
}

- (BOOL)clipboardSharingEnabled { return atomic_load(&_shareClipboard); }

- (void)setClipboardSharingEnabled:(BOOL)enabled {
    if (atomic_exchange(&_shareClipboard, enabled) != enabled) atomic_fetch_add(&_clipGeneration, 1);
}

- (void)setClipboardSyncEnabled:(BOOL)enabled { atomic_store(&_clipSyncEnabled, enabled); }

- (void)toggleAudioMute:(id)sender {
    (void)sender;
    pthread_mutex_lock(&_pcmLock);
    _audioMuted = !_audioMuted;
    _pcmHead = _pcmTail = 0;
    pthread_mutex_unlock(&_pcmLock);
    self.window.title = [NSString stringWithFormat:@"%@%@ — Display", _audioMuted ? @"🔇 " : @"", self.name];
}

- (void)toggleTransmitHotkeys:(id)sender {
    (void)sender;
    _transmitHotkeys = !_transmitHotkeys;
    [self updateKeyboardCapture];
    [self saveDisplaySettings];
}

- (BOOL)canMatchWindowSize:(BOOL *)smallModes {
    pthread_mutex_lock(&_inputLock);
    BOOL ready = !_stop && _displayFd >= 0 && _resizeSupported && _hasDisplayFrame;
    if (smallModes) *smallModes = ready && _smallModes;
    pthread_mutex_unlock(&_inputLock);
    return ready;
}

- (void)toggleMatchWindowSize:(id)sender {
    (void)sender;
    if (![self canMatchWindowSize:NULL]) return;
    _matchWindowPreferred = !_matchWindowPreferred;
    [self updateDisplaySize:YES];
    [self saveDisplaySettings];
}

- (void)updateDisplaySize:(BOOL)follow {
    if (_stop) return;
    if (follow) _followDisplaySize = YES;
    BOOL smallModes;
    BOOL ready = [self canMatchWindowSize:&smallModes];
    DisplayWindowSize minimum = display_window_minimum(_windowsGuest, smallModes);
    BOOL grid = ((AsbViewerWindow *)self.window).inGrid;
    _matchWindow = (_matchWindowPreferred || grid) && ready;
    _adjustingDisplaySize = YES;
    self.window.contentMinSize = _matchWindow && !grid
        ? [self.view convertSizeFromBacking:NSMakeSize(minimum.width, minimum.height)] : _normalMinSize;
    self.window.contentMaxSize = _matchWindow && !grid
        ? [self.view convertSizeFromBacking:NSMakeSize(DISPLAY_MAX_WIDTH, DISPLAY_MAX_HEIGHT)] : _normalMaxSize;
    _adjustingDisplaySize = NO;
    if (self.view.inLiveResize || self.window.isMiniaturized || _fullscreenSizing) return;
    uint32_t width = [self frameWidth], height = [self frameHeight];
    if (!width || !height) {
        pthread_mutex_lock(&_fbLock);
        width = _fbW; height = _fbH;
        pthread_mutex_unlock(&_fbLock);
    }
    if (!width || !height) return;
    uint32_t frameWidth = width, frameHeight = height;
    BOOL resizeWindow = NO;
    if (_matchWindow) {
        NSSize pixels = [self.view convertSizeToBacking:self.view.bounds.size];
        DisplayWindowSize size = display_window_size((uint32_t)round(pixels.width), (uint32_t)round(pixels.height),
                                                     minimum, grid && _windowsGuest && smallModes);
        width = size.width;
        height = size.height;
        resizeWindow = fabs(pixels.width - width) > 0.5 || fabs(pixels.height - height) > 0.5;
        _followDisplaySize = NO;
    } else if (_followDisplaySize && !(self.window.styleMask & NSWindowStyleMaskFullScreen)) {
        resizeWindow = YES;
        _followDisplaySize = NO;
    }
    if (resizeWindow && !grid && !(self.window.styleMask & NSWindowStyleMaskFullScreen)) {
        _adjustingDisplaySize = YES;
        [self.window setContentSize:[self.view convertSizeFromBacking:NSMakeSize(width, height)]];
        _adjustingDisplaySize = NO;
    }
    uint32_t mode = _matchWindow ? DISPLAY_SIZE_WINDOW : DISPLAY_SIZE_GUEST;
    NSInteger maximumRefresh = self.window.screen.maximumFramesPerSecond;
    uint32_t refresh = _matchWindow && maximumRefresh >= DISPLAY_MIN_REFRESH
        ? (uint32_t)MIN(maximumRefresh, DISPLAY_MAX_REFRESH) : 60;
    pthread_mutex_lock(&_inputLock);
    if (_resizeSupported && _hasDisplayFrame && _displayFd >= 0) {
        if (mode != _guestSizeMode || (_matchWindow && (width != frameWidth || height != frameHeight ||
            (_refreshSupported && refresh != _guestRefresh)))) {
            DisplayGpuPacket request = {0};
            request.magic = DISPLAY_GPU_MAGIC;
            request.type = DISPLAY_GPU_RESIZE;
            request.version = DISPLAY_GPU_VERSION;
            request.session = _displaySession;
            request.width = width;
            request.height = height;
            request.slot = mode;
            request.handle = _refreshSupported ? refresh : 0;
            if (memcmp(&_lastSizeRequest, &request, sizeof(request)) != 0) {
                _sizeRequest = request;
                _lastSizeRequest = request;
            }
        } else {
            memset(&_sizeRequest, 0, sizeof(_sizeRequest));
            memset(&_lastSizeRequest, 0, sizeof(_lastSizeRequest));
        }
    }
    pthread_mutex_unlock(&_inputLock);
}

- (void)flushDisplaySize {
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(flushDisplaySize) object:nil];
    if (_matchWindow || _followDisplaySize) [self updateDisplaySize:NO];
}

- (void)scheduleDisplaySize {
    if (_stop || _adjustingDisplaySize || _fullscreenSizing || self.view.inLiveResize || !_matchWindow) return;
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(flushDisplaySize) object:nil];
    [self performSelector:@selector(flushDisplaySize) withObject:nil afterDelay:0.15];
}

- (BOOL)canToggleDisplayHdrWithState:(BOOL *)checked {
    *checked = NO;
    if (!_gpuFrame) return NO;
    pthread_mutex_lock(&_inputLock);
    BOOL current = !_stop && _displayFd >= 0 && _displaySession == _gpuDisplaySession && _hasDisplayFrame;
    pthread_mutex_unlock(&_inputLock);
    if (!current) return NO;
    int state = asb_mac_vm_display_hdr_state(self.vmId);
    MTLPixelFormat format = _gpuFrame.texture.pixelFormat;
    state = display_hdr_frame_state(state, format == MTLPixelFormatRGBA16Float,
                                    format == MTLPixelFormatRGB10A2Unorm && _gpuColorPQ, _gpuOutputRange);
    *checked = state > 0;
    return (_gpuColorPQ ? _mtlPqPS : _mtlHdrPS) && state >= 0;
}

- (void)populateViewerOptions:(NSMenu *)menu {
    NSMenuItem *mute = [menu addItemWithTitle:@"Mute audio" action:@selector(toggleAudioMute:) keyEquivalent:@""];
    mute.target = self;
    mute.tag = ASB_VIEWER_MUTE;
    mute.state = _audioMuted ? NSControlStateValueOn : NSControlStateValueOff;
    NSMenuItem *hotkeys = [menu addItemWithTitle:@"Transmit Keyboard Hotkeys"
                                       action:@selector(toggleTransmitHotkeys:) keyEquivalent:@""];
    hotkeys.target = self;
    hotkeys.state = _transmitHotkeys ? NSControlStateValueOn : NSControlStateValueOff;
    int displayMonitor = asb_mac_vm_display_monitor_state(self.vmId);
    NSMenuItem *displays = [menu addItemWithTitle:@"Automatically disable non AppSandbox displays"
        action:@selector(toggleDisplayMonitor:) keyEquivalent:@""];
    displays.target = self;
    displays.enabled = displayMonitor >= 0;
    displays.state = displayMonitor > 0 ? NSControlStateValueOn : NSControlStateValueOff;
    NSMenuItem *match = [menu addItemWithTitle:@"Match window size"
                                      action:@selector(toggleMatchWindowSize:) keyEquivalent:@""];
    match.target = self;
    BOOL grid = ((AsbViewerWindow *)self.window).inGrid;
    BOOL ready = [self canMatchWindowSize:NULL];
    match.enabled = !grid && ready;
    match.state = ready && (grid || _matchWindowPreferred) ? NSControlStateValueOn : NSControlStateValueOff;
    if (_gpuSocketPath.length) {
        BOOL checked;
        NSMenuItem *hdr = [menu addItemWithTitle:@"Use HDR" action:@selector(toggleDisplayHdr:) keyEquivalent:@""];
        hdr.target = self;
        hdr.enabled = [self canToggleDisplayHdrWithState:&checked];
        hdr.state = checked ? NSControlStateValueOn : NSControlStateValueOff;
    }
    NSMenuItem *sas = [menu addItemWithTitle:@"Send Ctrl+Alt+Del" action:@selector(sendSas:) keyEquivalent:@""];
    sas.target = self;
    sas.enabled = asb_mac_vm_sas_supported(self.vmId);
}

- (void)sendSas:(id)sender {
    (void)sender;
    if (asb_mac_vm_send_sas(self.vmId) != ASB_OK)
        NSLog(@"IDD [%@]: Could not queue Ctrl+Alt+Del.", self.name);
}

- (void)toggleDisplayHdr:(NSMenuItem *)sender {
    BOOL checked;
    if (![self canToggleDisplayHdrWithState:&checked] || checked != (sender.state == NSControlStateValueOn)) return;
    if (asb_mac_vm_set_display_hdr_enabled(self.vmId, !checked) != ASB_OK)
        NSLog(@"IDD [%@]: Could not queue the HDR setting.", self.name);
}

- (void)toggleDisplayMonitor:(id)sender {
    (void)sender;
    int state = asb_mac_vm_display_monitor_state(self.vmId);
    if (state >= 0 && asb_mac_vm_set_display_monitor_enabled(self.vmId, !state) != ASB_OK)
        NSLog(@"IDD [%@]: Could not queue the display watcher setting.", self.name);
}

- (NSEvent *)handleViewerEvent:(NSEvent *)event {
    BOOL key=event.type==NSEventTypeKeyDown || event.type==NSEventTypeKeyUp || event.type==NSEventTypeFlagsChanged;
    if (!key && [_agentOverlay handleViewerMouseEvent:event]) return nil;
    if (_stop) return event;
    BOOL contextClick = event.type == NSEventTypeRightMouseDown ||
        (event.type == NSEventTypeLeftMouseDown && (event.modifierFlags & NSEventModifierFlagControl));
    if (contextClick && !_trackingMenus) {
        NSPoint screenPoint = event.window ? [event.window convertPointToScreen:event.locationInWindow] : [NSEvent mouseLocation];
        BOOL targetsWindow = event.window == self.window;
        if (!event.window)
            targetsWindow = [NSWindow windowNumberAtPoint:screenPoint belowWindowWithWindowNumber:0] == self.window.windowNumber;
        NSPoint point = [self.window convertPointFromScreen:screenPoint];
        if (targetsWindow && !(self.window.styleMask & NSWindowStyleMaskFullScreen) &&
            point.x >= 0 && point.x < self.window.frame.size.width &&
            point.y >= NSMaxY(self.window.contentLayoutRect) && point.y < self.window.frame.size.height) {
            [NSApp activateIgnoringOtherApps:YES];
            [self.window makeKeyAndOrderFront:nil];
            [self.window makeFirstResponder:self.view];
            [AsbVmMenuPanel showInWindow:self.window atPoint:screenPoint alignRight:NO
                                 viewer:(AsbViewerWindow *)self.window toolbar:0 actions:nil select:nil];
            return nil;
        }
    }
    if (_hotkeysCaptured && !_trackingMenus && NSApp.isActive && self.window.isKeyWindow &&
        event.window == self.window && self.window.firstResponder == self.view && !self.window.attachedSheet &&
        (event.type == NSEventTypeKeyDown || event.type == NSEventTypeKeyUp || event.type == NSEventTypeFlagsChanged)) {
        [self forwardKeyEvent:event];
        return nil;
    }
    return event;
}

- (void)installEventMonitor {
    if (_eventMonitor) return;
    __weak IddDisplayWindow *weakSelf = self;
    _eventMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:
        NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskFlagsChanged |
        NSEventMaskMouseMoved | NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp |
        NSEventMaskRightMouseDown | NSEventMaskRightMouseUp | NSEventMaskOtherMouseDown | NSEventMaskOtherMouseUp |
        NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged | NSEventMaskOtherMouseDragged | NSEventMaskScrollWheel
        handler:^NSEvent *(NSEvent *event) {
            IddDisplayWindow *owner = weakSelf;
            return owner ? [owner handleViewerEvent:event] : event;
        }];
    NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
    [nc addObserver:self selector:@selector(applicationDidBecomeActive:) name:NSApplicationDidBecomeActiveNotification object:NSApp];
    [nc addObserver:self selector:@selector(applicationDidResignActive:) name:NSApplicationDidResignActiveNotification object:NSApp];
    [nc addObserver:self selector:@selector(menuDidBeginTracking:) name:NSMenuDidBeginTrackingNotification object:nil];
    [nc addObserver:self selector:@selector(menuDidEndTracking:) name:NSMenuDidEndTrackingNotification object:nil];
}

- (void)releaseKeyboardCapture {
    [self releaseHeldKeys];
    if (!_hotkeysCaptured) return;
    if (g_hotkeyOwner == self) {
        CGError error = idd_cgs_set_hotkeys(_hotkeyConnection, _savedHotkeyMode);
        if (error != kCGErrorSuccess)
            NSLog(@"IDD [%@]: Could not restore host keyboard shortcuts (%d).", self.name, error);
        g_hotkeyOwner = nil;
    }
    _hotkeysCaptured = NO;
}

- (void)updateKeyboardCapture {
    BOOL capture = !_agentOverlay.blocksInput && _transmitHotkeys && !_stop && !_trackingMenus && _eventMonitor && NSApp.isActive &&
        self.window.isKeyWindow && self.window.firstResponder == self.view && !self.window.attachedSheet;
    if (!capture) { [self releaseKeyboardCapture]; return; }
    if (_hotkeysCaptured) return;
    [g_hotkeyOwner releaseKeyboardCapture];
    idd_load_hotkey_api();
    CGError error = kCGErrorFailure;
    if (idd_cgs_connection && idd_cgs_get_hotkeys && idd_cgs_set_hotkeys) {
        _hotkeyConnection = idd_cgs_connection();
        error = idd_cgs_get_hotkeys(_hotkeyConnection, &_savedHotkeyMode);
        if (error == kCGErrorSuccess) {
            const int disabled = 1;
            error = idd_cgs_set_hotkeys(_hotkeyConnection, disabled);
            int mode = -1;
            if (error == kCGErrorSuccess) error = idd_cgs_get_hotkeys(_hotkeyConnection, &mode);
            if (error == kCGErrorSuccess && mode != disabled) error = kCGErrorFailure;
            if (error != kCGErrorSuccess) idd_cgs_set_hotkeys(_hotkeyConnection, _savedHotkeyMode);
        }
    }
    if (error == kCGErrorSuccess) {
        g_hotkeyOwner = self;
        _hotkeysCaptured = YES;
    } else {
        _transmitHotkeys = NO;
        [self saveDisplaySettings];
        NSLog(@"IDD [%@]: Keyboard capture failed (%d).", self.name, error);
        NSAlert *alert = [[NSAlert alloc] init];
        alert.messageText = @"Keyboard capture could not be enabled";
        alert.informativeText = @"macOS did not allow the viewer to capture system keyboard shortcuts. Transmit Keyboard Hotkeys has been turned off.";
        [alert beginSheetModalForWindow:self.window completionHandler:nil];
    }
}

- (BOOL)handlePostedUnicode:(NSEvent *)event {
    if (event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl |
                               NSEventModifierFlagOption | NSEventModifierFlagFunction)) return NO;
    CGEventRef cg = event.CGEvent;
    if (!cg || CGEventGetIntegerValueField(cg, kCGEventSourceUnixProcessID) <= 0) return NO;
    UniChar units[IDD_INQ_CAP];
    UniCharCount length = 0;
    CGEventKeyboardGetUnicodeString(cg, IDD_INQ_CAP, &length, units);
    if (!length) return NO;
    if (length > IDD_INQ_CAP) { NSBeep(); return YES; }
    if (event.keyCode < 128) {
        CFDataRef data = asb_mac_copy_keyboard_layout();
        if (!data) return NO;
        UInt32 flags = (event.modifierFlags & NSEventModifierFlagShift) ? shiftKey : 0;
        if (event.modifierFlags & NSEventModifierFlagCapsLock) flags |= alphaLock;
        UInt32 keyboard = (UInt32)CGEventGetIntegerValueField(cg, kCGKeyboardEventKeyboardType);
        UInt32 dead = 0;
        UniChar normal[IDD_INQ_CAP];
        UniCharCount count = 0;
        OSStatus error = UCKeyTranslate((const UCKeyboardLayout *)CFDataGetBytePtr(data),
            event.keyCode, kUCKeyActionDown, flags >> 8, keyboard ? keyboard : LMGetKbdType(),
            kUCKeyTranslateNoDeadKeysMask, &dead, IDD_INQ_CAP, &count, normal);
        CFRelease(data);
        if (error || (count == length && !memcmp(normal, units, length * sizeof(*units)))) return NO;
    }
    if (![self handleUnicode:[NSString stringWithCharacters:units length:length]]) NSBeep();
    return YES;
}

- (BOOL)handleUnicode:(NSString *)text {
    if (_agentOverlay.blocksInput || _trackingMenus || !self.window.isKeyWindow ||
        self.window.firstResponder != self.view || self.window.attachedSheet) return YES;
    NSData *data = [text dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
    const uint32_t *scalars = data.bytes;
    NSUInteger count = data.length / sizeof(*scalars);
    [self flushMove];
    pthread_mutex_lock(&_inqLock);
    BOOL supported = _inputReady && !_stop && _keyboardVersion >= INPUT_KEYBOARD_UNICODE_VERSION;
    uint32_t available = (_inqHead + IDD_INQ_CAP - _inqTail - 1) % IDD_INQ_CAP;
    if (supported && count && count <= available) {
        for (NSUInteger i = 0; i < count; ++i)
            [self enqueueInputLocked:(InputPacket){ INPUT_MAGIC, INPUT_UNICODE, scalars[i], 0, 0 }];
    }
    pthread_mutex_unlock(&_inqLock);
    if (supported && (!count || count > available)) NSBeep();
    return supported;
}

- (void)forwardKeyEvent:(NSEvent *)event {
    if (_agentOverlay.blocksInput) return;
    unsigned short kc = event.keyCode;
    if (event.type == NSEventTypeKeyDown) {
        BOOL posted = [self handlePostedUnicode:event];
        if (kc < 128 && !event.isARepeat)
            _postedKeys[kc] = posted ? (pid_t)CGEventGetIntegerValueField(event.CGEvent, kCGEventSourceUnixProcessID) : 0;
        if (posted) return;
    } else if (event.type == NSEventTypeKeyUp && kc < 128 && _postedKeys[kc] && event.CGEvent &&
               _postedKeys[kc] == CGEventGetIntegerValueField(event.CGEvent, kCGEventSourceUnixProcessID)) {
        _postedKeys[kc] = 0;
        return;
    }
    [self flushMove];
    if (kc >= 128) return;
    pthread_mutex_lock(&_inqLock);
    if (!_inputReady || _stop) { pthread_mutex_unlock(&_inqLock); return; }
    uint32_t vk = 0;
    uint32_t scan = 0;
    BOOL up = event.type == NSEventTypeKeyUp;
    BOOL extended = is_extended(kc);
    BOOL physical = _keyboardVersion >= INPUT_KEYBOARD_VERSION;
    if (physical) {
        unsigned short position = kc;
        if (kc == kVK_ISO_Section || kc == kVK_ANSI_Grave) {
            /* macOS swaps these two physical positions on ISO hardware. */
            CGEventRef cg = event.CGEvent;
            SInt16 keyboardType = cg ? (SInt16)CGEventGetIntegerValueField(cg, kCGKeyboardEventKeyboardType) : LMGetKbdType();
            if (KBGetLayoutType(keyboardType) == kKeyboardISO)
                position = kVK_ISO_Section + kVK_ANSI_Grave - kc;
        }
        scan = asb_mac_scan_codes[position] & 0xff;
        extended = (asb_mac_scan_codes[position] & 0xff00) == 0xe000;
        vk = g_vk[kc];
        if (event.type == NSEventTypeFlagsChanged) {
            if (kc == kVK_CapsLock) {
                InputPacket caps = { INPUT_MAGIC, INPUT_KEY_PHYSICAL, 0, 0x3a, 0 };
                [self enqueueInputLocked:caps];
                caps.param3 = INPUT_KEY_UP;
                [self enqueueInputLocked:caps];
                pthread_mutex_unlock(&_inqLock);
                return;
            }
            up = !idd_modifier_down(event.modifierFlags, kc);
        }
        if (!scan) {
            switch (kc) {
            case kVK_VolumeUp: vk = 0xaf; break;
            case kVK_VolumeDown: vk = 0xae; break;
            case kVK_Mute: vk = 0xad; break;
            default: vk = 0; break;
            }
        }
    } else if (event.type == NSEventTypeFlagsChanged) {
        NSEventModifierFlags mask = 0;
        extended = NO;
        switch (kc) {
        case 0x38: case 0x3C: vk = 0x10; mask = NSEventModifierFlagShift; break;
        case 0x3B: case 0x3E: vk = 0x11; mask = NSEventModifierFlagControl; break;
        case 0x3A: case 0x3D: vk = 0x12; mask = NSEventModifierFlagOption; break;
        case 0x37: vk = 0x5B; mask = NSEventModifierFlagCommand; break;
        case 0x36: vk = 0x5C; mask = NSEventModifierFlagCommand; break;
        case 0x39: vk = 0x14; mask = NSEventModifierFlagCapsLock; break;
        default: pthread_mutex_unlock(&_inqLock); return;
        }
        up = (event.modifierFlags & mask) == 0;
    } else {
        vk = g_vk[kc];
    }
    if ((!vk && !scan) || (up && !_heldKeys[kc]) ||
        (event.type == NSEventTypeKeyDown && event.isARepeat && !_heldKeys[kc])) {
        pthread_mutex_unlock(&_inqLock);
        return;
    }
    InputPacket packet = { INPUT_MAGIC, physical ? INPUT_KEY_PHYSICAL : INPUT_KEY,
                           vk, scan, (extended ? INPUT_KEY_EXTENDED : 0) | (up ? INPUT_KEY_UP : 0) };
    if (up) {
        packet = _heldPackets[kc];
        packet.param3 |= INPUT_KEY_UP;
    }
    [self enqueueInputLocked:packet];
    _heldKeys[kc] = !up;
    _heldPackets[kc] = packet;
    pthread_mutex_unlock(&_inqLock);
}

- (void)discardMouseMovesLocked {
    _mouseMoveGeneration++;
    uint32_t tail = _inqHead;
    for (uint32_t i = _inqHead; i != _inqTail; i = (i + 1) % IDD_INQ_CAP) {
        if (_inq[i].type == INPUT_MOUSE_MOVE || _inq[i].type == INPUT_MOUSE_RELATIVE ||
            _inq[i].type == INPUT_MOUSE_POSITION_QUERY) continue;
        _inq[tail] = _inq[i];
        tail = (tail + 1) % IDD_INQ_CAP;
    }
    _inqTail = tail;
}

- (void)releaseMouseCapture {
    pthread_mutex_lock(&_inqLock);
    if (!_relativeMouse && !_mousePositionRequest) { pthread_mutex_unlock(&_inqLock); return; }
    _relativeMouse = NO;
    _mousePositionRequest = 0;
    [self discardMouseMovesLocked];
    pthread_mutex_unlock(&_inqLock);
    _hasMove = 0;
    _relativeX = _relativeY = 0;
    if (g_mouseOwner == self) {
        CGAssociateMouseAndMouseCursorPosition(true);
        g_mouseOwner = nil;
    }
    [NSCursor unhide];
    [self.window invalidateCursorRectsForView:self.view];
}

- (void)beginMousePosition {
    pthread_mutex_lock(&_inqLock);
    if (!_inputReady || _mouseVersion < INPUT_MOUSE_VERSION || !_relativeMouse ||
        _mouseCaptureConnection != _inputConnection) {
        pthread_mutex_unlock(&_inqLock);
        [self releaseMouseCapture];
        return;
    }
    _relativeMouse = NO;
    [self discardMouseMovesLocked];
    if (++_mousePositionSerial == 0) ++_mousePositionSerial;
    _mousePositionRequest = _mousePositionSerial;
    InputPacket packet = { INPUT_MAGIC, INPUT_MOUSE_POSITION_QUERY, _mousePositionRequest, 0, 0 };
    [self enqueueInputLocked:packet];
    pthread_mutex_unlock(&_inqLock);
    _hasMove = 0;
    _relativeX = _relativeY = 0;
    _mousePositionDeadline = NSProcessInfo.processInfo.systemUptime + 0.25;
}

- (void)fallbackMousePosition {
    if (!_mousePositionRequest) return;
    [self releaseMouseCapture];
    NSPoint point = [self.view convertPoint:
        [self.window convertPointFromScreen:[NSEvent mouseLocation]] fromView:nil];
    [self.view recordAbsoluteMove:point];
    [self flushMove];
}

- (void)finishMousePosition:(InputPacket)reply connection:(uint64_t)connection {
    pthread_mutex_lock(&_inqLock);
    BOOL matches = _inputReady && _inputConnection == connection &&
        _mousePositionRequest && _mousePositionRequest == reply.param3;
    pthread_mutex_unlock(&_inqLock);
    if (!matches) return;
    [self updateMouseCapture];
    if (!_mousePositionRequest || _mousePositionRequest != reply.param3) return;

    uint32_t gw = [self frameWidth], gh = [self frameHeight];
    int32_t x = (int32_t)reply.param1, y = (int32_t)reply.param2;
    NSScreen *primary = NSScreen.screens.firstObject;
    NSRect bounds = self.view.bounds;
    CGRect frame = idd_letterbox(bounds.size.width, bounds.size.height, gw, gh, NULL);
    if (!primary || gw <= 1 || gh <= 1 || x < 0 || y < 0 ||
        (uint32_t)x >= gw || (uint32_t)y >= gh || frame.size.width < 1 || frame.size.height < 1) {
        [self fallbackMousePosition];
        return;
    }
    NSPoint point = NSMakePoint(frame.origin.x + (x + 0.5) * frame.size.width / gw,
        CGRectGetMaxY(frame) - (y + 0.5) * frame.size.height / gh);
    NSPoint screen = [self.window convertPointToScreen:[self.view convertPoint:point toView:nil]];
    pthread_mutex_lock(&_inqLock);
    matches = _inputReady && _inputConnection == connection &&
        _mousePositionRequest && _mousePositionRequest == reply.param3;
    CGError error = matches ?
        CGWarpMouseCursorPosition(CGPointMake(screen.x, NSMaxY(primary.frame) - screen.y)) : kCGErrorFailure;
    pthread_mutex_unlock(&_inqLock);
    if (!matches) { [self releaseMouseCapture]; return; }
    if (error != kCGErrorSuccess) {
        [self fallbackMousePosition];
        return;
    }
    _mousePositionResumeTime = NSProcessInfo.processInfo.systemUptime;
    [self releaseMouseCapture];
}

- (void)updateMouseCapture {
    if (_agentOverlay.blocksInput) { [self releaseMouseCapture];return; }
    pthread_mutex_lock(&_inqLock);
    BOOL ready = _inputReady && _mouseVersion >= INPUT_MOUSE_VERSION &&
        ((!_relativeMouse && !_mousePositionRequest) || _mouseCaptureConnection == _inputConnection);
    pthread_mutex_unlock(&_inqLock);
    pthread_mutex_lock(&_curLock);
    BOOL hidden = _displayReady && _cursorKnown && !_guestCursorVisible;
    BOOL visible = _displayReady && _cursorKnown && _guestCursorVisible;
    pthread_mutex_unlock(&_curLock);
    BOOL active = ready && (hidden || ((_relativeMouse || _mousePositionRequest) && visible)) &&
        !_stop && !_trackingMenus && NSApp.isActive &&
        self.window.isKeyWindow && !self.window.isMiniaturized && self.window.isVisible &&
        self.window.firstResponder == self.view && !self.window.attachedSheet;
    NSPoint point = NSZeroPoint;
    if (active) {
        NSPoint screenPoint = [NSEvent mouseLocation];
        point = [self.view convertPoint:[self.window convertPointFromScreen:screenPoint] fromView:nil];
        CGRect frame = idd_letterbox(self.view.bounds.size.width, self.view.bounds.size.height,
                                    [self frameWidth], [self frameHeight], NULL);
        active = NSPointInRect(point, self.view.visibleRect) && CGRectContainsPoint(frame, point) &&
            [NSWindow windowNumberAtPoint:screenPoint belowWindowWithWindowNumber:0] == self.window.windowNumber;
    }
    if (_mousePositionRequest) {
        if (!active || !visible) {
            [self releaseMouseCapture];
        } else {
            if (NSProcessInfo.processInfo.systemUptime >= _mousePositionDeadline)
                [self fallbackMousePosition];
            return;
        }
    }
    BOOL capture = active && hidden;
    if (!capture) {
        if (_relativeMouse) {
            if (active && visible && g_mouseOwner == self) {
                [self beginMousePosition];
                return;
            }
            [self releaseMouseCapture];
        }
        return;
    }
    if (_relativeMouse) return;
    [g_mouseOwner releaseMouseCapture];
    if (CGAssociateMouseAndMouseCursorPosition(false) != kCGErrorSuccess) return;
    _hasMove = 0;
    _relativeX = _relativeY = 0;
    pthread_mutex_lock(&_inqLock);
    [self discardMouseMovesLocked];
    _relativeMouse = YES;
    _mouseCaptureConnection = _inputConnection;
    pthread_mutex_unlock(&_inqLock);
    g_mouseOwner = self;
    [NSCursor hide];
}

- (BOOL)recordRelativeMove:(NSEvent *)event {
    BOOL movement = event.type == NSEventTypeMouseMoved || event.type == NSEventTypeLeftMouseDragged ||
        event.type == NSEventTypeRightMouseDragged || event.type == NSEventTypeOtherMouseDragged;
    if (event.timestamp <= _mousePositionResumeTime) return YES;
    BOOL captured = _relativeMouse || _mousePositionRequest;
    [self updateMouseCapture];
    if (_mousePositionRequest) return YES;
    if (!_relativeMouse) return captured;
    if (captured && movement) {
        _relativeX += event.deltaX;
        _relativeY += event.deltaY;
        if (_gpuDisplay) [self flushMove];
    }
    return YES;
}

- (void)releaseHeldKeys {
    memset(_postedKeys, 0, sizeof(_postedKeys));
    pthread_mutex_lock(&_inqLock);
    for (unsigned int kc = 0; kc < 128; kc++) {
        if (!_heldKeys[kc]) continue;
        InputPacket packet = _heldPackets[kc];
        packet.param3 |= INPUT_KEY_UP;
        if (_inputReady) [self enqueueInputLocked:packet];
        _heldKeys[kc] = NO;
    }
    pthread_mutex_unlock(&_inqLock);
}

/* Build the Metal device/pipeline/sampler and point the view's CAMetalLayer at them. The shaders are the
   direct MSL port of g_vs_hlsl/g_ps_hlsl in vm_display_idd.c: a fullscreen triangle (no vertex buffer)
   whose UVs sample the frame texture; the letterbox is done by the viewport+scissor at draw time, the
   bars by the clear color. Linear sampler + clamp == D3D11_FILTER_MIN_MAG_MIP_LINEAR + ADDRESS_CLAMP. */
- (void)setupMetal {
    _mtlDev = MTLCreateSystemDefaultDevice();
    if (!_mtlDev) return;   /* never nil on the Apple-Silicon hardware this app requires */
    _mtlQ = [_mtlDev newCommandQueue];

    NSString *src =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
        @"vertex VOut idd_vmain(uint vid [[vertex_id]]) {\n"
        @"    float2 uv = float2((vid << 1) & 2, vid & 2);\n"
        @"    VOut o; o.uv = uv;\n"
        @"    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
        @"    return o;\n"
        @"}\n"
        @"fragment float4 idd_fmain(VOut in [[stage_in]],\n"
        @"        texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {\n"
        @"    return tex.sample(smp, in.uv);\n"
        @"}\n"
        @"fragment float4 idd_pq(VOut in [[stage_in]],\n"
        @"        texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]]) {\n"
        @"    float4 c = tex.sample(smp, in.uv);\n"
        @"    float3 code = pow(clamp(c.rgb, 0.0, 1.0), 1.0/78.84375);\n"
        @"    float3 linear = 125.0 * pow(max(code - 0.8359375, 0.0)/(18.8515625 - 18.6875*code), 1.0/0.1593017578125);\n"
        @"    return float4(dot(linear,float3(1.660491,-0.587641,-0.072850)),\n"
        @"                  dot(linear,float3(-0.124550,1.132900,-0.008349)),\n"
        @"                  dot(linear,float3(-0.018151,-0.100579,1.118730)), c.a);\n"
        @"}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [_mtlDev newLibraryWithSource:src options:nil error:&err];
    if (!lib) { NSLog(@"IDD Metal: library compile failed: %@", err); return; }
    MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
    pd.vertexFunction   = [lib newFunctionWithName:@"idd_vmain"];
    pd.fragmentFunction = [lib newFunctionWithName:@"idd_fmain"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    _mtlPS = [_mtlDev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!_mtlPS) { NSLog(@"IDD Metal: pipeline failed: %@", err); return; }

    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    _mtlHdrPS = [_mtlDev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!_mtlHdrPS) NSLog(@"IDD Metal: HDR pipeline unavailable: %@", err);
    pd.fragmentFunction = [lib newFunctionWithName:@"idd_pq"];
    _mtlPqPS = [_mtlDev newRenderPipelineStateWithDescriptor:pd error:&err];

    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter    = MTLSamplerMinMagFilterLinear;   /* bilinear, like the D3D11 sampler */
    sd.magFilter    = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    _mtlSamp = [_mtlDev newSamplerStateWithDescriptor:sd];
    _metalLayer = (CAMetalLayer *)_view.layer;
    _metalLayer.device          = _mtlDev;
    _metalLayer.pixelFormat     = MTLPixelFormatBGRA8Unorm;
    _metalLayer.framebufferOnly = YES;
    _metalLayer.displaySyncEnabled = NO;
    _metalLayer.contentsScale   = self.window.backingScaleFactor ?: 1.0;
}

/* (Re)allocate the IOSurface pool + matching textures when the guest geometry changes. Each MTLTexture is
   created OVER its IOSurface, so the GPU samples the surface bytes directly (zero-copy upload). */
- (void)recreateSurfacesW:(uint32_t)w h:(uint32_t)h {
    for (int i = 0; i < IDD_SURF_COUNT; i++) {
        _surfTex[i] = nil;
        if (_surf[i]) { CFRelease(_surf[i]); _surf[i] = NULL; }
    }
    NSDictionary *props = @{ (id)kIOSurfaceWidth:           @(w),
                             (id)kIOSurfaceHeight:          @(h),
                             (id)kIOSurfaceBytesPerElement: @4,
                             (id)kIOSurfacePixelFormat:     @((uint32_t)(('B'<<24)|('G'<<16)|('R'<<8)|'A')) };
    for (int i = 0; i < IDD_SURF_COUNT; i++) {
        _surf[i] = IOSurfaceCreate((CFDictionaryRef)props);
        if (!_surf[i]) { _surfW = _surfH = 0; return; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:w height:h mipmapped:NO];
        td.usage       = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;   /* IOSurface is CPU+GPU shared memory (unified on Apple Silicon) */
        _surfTex[i] = [_mtlDev newTextureWithDescriptor:td iosurface:_surf[i] plane:0];
    }
    _surfW = w; _surfH = h; _frontValid = NO; _frontIdx = 0;
}

- (void)showDisplay {
    if (!_asbInput) {
        AsbMacHeadlessTarget target={0};
        if (asb_mac_target(self.vmId,&target)) {
            _asbInput=asb_mac_input_session(&target);asb_mac_channel_release(target.channel);
        }
    }
    if (!_agentOverlay) _agentOverlay=[[AsbAgentOverlay alloc] initWithView:self.view vmId:self.vmId];
    self.userClosed = NO;
    [self setClipboardSyncEnabled:NSApp.isActive && self.window.isKeyWindow && !self.window.isMiniaturized];
    asb_events_changed();
    if (!((AsbViewerWindow *)self.window).inGrid) {
        [self showWindow:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [self.window makeKeyAndOrderFront:nil];
    }
    [self.window makeFirstResponder:self.view];

    /* Start the ch2 (frame) + ch3 (input) reader threads + the 60 Hz render timer. On a REOPEN (the
       window was closed -> teardown set _stop=1, joined the threads, _threadsStarted=NO), clear the
       stop flag first or the recreated threads would see _stop and exit immediately -> a live window
       with dead display+input. Reconnecting re-arms ch2/ch3 and the guest re-accepts. */
    _stop = 0;
    self.userClosed = NO;
    [self installEventMonitor];
    if (!_threadsStarted) {
        _threadsStarted = YES;
        __block CFTimeInterval optionsDue = 0;
        self.timer = [NSTimer timerWithTimeInterval:(1.0 / 60.0) repeats:YES block:^(NSTimer *t) {
            (void)t;
            if (!((AsbViewerWindow *)self.window).inGrid && CACurrentMediaTime() >= optionsDue) {
                optionsDue = CACurrentMediaTime() + 0.25;
                AsbMicrophoneStatus mic = asb_mic_status(self.vmId);
                NSString *subtitle = mic.active ? @"Microphone shared" : mic.enabled ? @"Microphone paused" :
                    mic.authorized ? @"Microphone muted" : @"";
                if (![self.window.subtitle isEqualToString:subtitle]) self.window.subtitle = subtitle;
            }
            [self renderTick];
        }];
        /* Common modes so renderTick keeps firing DURING a live window resize (event-tracking run-loop
           mode), not just the default mode — otherwise the frame freezes and CA stretches the last
           drawable to the new bounds while you drag the edge, snapping back only when the drag ends. */
        [[NSRunLoop currentRunLoop] addTimer:self.timer forMode:NSRunLoopCommonModes];
        pthread_create(&_displayThread, NULL, idd_display_thread, (__bridge void *)self);
        pthread_create(&_inputThread,   NULL, idd_input_thread,   (__bridge void *)self);
        /* ch4 audio + ch5/ch6 clipboard reader threads — same lifecycle as display/input: connect in
           a loop honoring _stop, publish their fds so teardown can shutdown() the blocking recv. */
        pthread_create(&_audioThread,      NULL, idd_audio_thread,       (__bridge void *)self);
        pthread_create(&_clipWriterThread, NULL, idd_clip_writer_thread, (__bridge void *)self);
        pthread_create(&_clipReaderThread, NULL, idd_clip_reader_thread, (__bridge void *)self);
    }
    [self updateKeyboardCapture];
}

- (BOOL)gpuFrameIsHDR {
    int state = _gpuOutputFP16 && !_gpuColorPQ && !_gpuOutputRange ? asb_mac_vm_display_hdr_state(self.vmId) : -1;
    return display_frame_is_hdr(state, _gpuOutputFP16, _gpuColorPQ, _gpuOutputRange);
}

/* Render-timer body (main thread): flush a coalesced move, mirror the guest HW cursor onto the
   macOS cursor, and copy a freshly reconstructed frame into the render buffer + redraw. */
- (void)renderTick {
    asb_mac_input_dimensions(self.vmId,[self frameWidth],[self frameHeight]);
    if (_agentOverlay.blocksInput) { [self releaseMouseCapture];[self releaseKeyboardCapture]; }
    [self updateMouseCapture];
    [self flushMove];
    [self.view updateGuestCursor];
    if (!_gpuDisplay) [self renderMetal];
    else if (_gpuFrame && _metalLayer.wantsExtendedDynamicRangeContent != [self gpuFrameIsHDR]) {
        _needsRedraw = YES;
        [self renderMetal];
    }
}

#pragma mark - GPU render (Metal, main thread)

- (void)scheduleRender {
    pthread_mutex_lock(&_fbLock);
    BOOL schedule = !_renderScheduled;
    _renderScheduled = YES;
    pthread_mutex_unlock(&_fbLock);
    if (!schedule) return;
    __weak IddDisplayWindow *weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        IddDisplayWindow *owner = weakSelf;
        if (!owner) return;
        pthread_mutex_lock(&owner->_fbLock);
        owner->_renderScheduled = NO;
        pthread_mutex_unlock(&owner->_fbLock);
        if (!owner->_stop) [owner renderMetal];
    });
}

- (void)stopGpuDisplay {
    if (_gpuFrame) {
        _metalLayer.displaySyncEnabled = NO;
        _clearGpuFrame = YES;
        if (!_stop) [self scheduleRender];
    }
    [_gpuDisplay invalidate];
    _gpuDisplay = nil;
    _gpuFrame = nil;
    _gpuDisplaySession = 0;
    _gpuColorPQ = NO;
    _confirmGpuPresentation = NO;
    _needsRedraw = YES;
}

- (void)startGpuDisplay:(DisplayGpuPacket)packet fd:(int)fd {
    pthread_mutex_lock(&_inputLock);
    BOOL current = !_stop && _displayFd == fd && _displaySession == packet.session;
    pthread_mutex_unlock(&_inputLock);
    if (!current || !_gpuSocketPath.length || packet.type != DISPLAY_GPU_CAPS || packet.status || !packet.process_id ||
        !(packet.reserved & DISPLAY_GPU_CAP_IVSHMEM)) return;
    [self stopGpuDisplay];
    __weak IddDisplayWindow *weakSelf = self;
    uint64_t session = packet.session;
    _gpuDisplaySession = session;
    _gpuColorPQ = packet.format == 24 && (packet.reserved & DISPLAY_GPU_COLOR_PQ) != 0;
    _gpuOutputFP16 = _gpuColorPQ || packet.format == 10;
    _gpuOutputRange = packet.reserved & (DISPLAY_GPU_OUTPUT_HDR | DISPLAY_GPU_OUTPUT_SDR);
    _confirmGpuPresentation = (packet.reserved & DISPLAY_GPU_CAP_PRESENTED) != 0;
    _gpuDisplay = [[AsbGpuDisplay alloc] initWithSocketPath:_gpuSocketPath device:_mtlDev
        source:packet ownerUID:[VmDir ownerUID]
        frameAvailable:^{ [weakSelf scheduleRender]; }
        disconnected:^{
            dispatch_async(dispatch_get_main_queue(), ^{
                IddDisplayWindow *owner = weakSelf;
                if (!owner || owner->_gpuDisplaySession != session || owner->_stop) return;
                pthread_mutex_lock(&owner->_inputLock);
                if (owner->_displayFd == fd && owner->_displaySession == session)
                    shutdown(fd, SHUT_RDWR);
                pthread_mutex_unlock(&owner->_inputLock);
            });
        }];
    [_gpuDisplay start];
}

/* Both video planes use this renderer. A GPU frame is a lease on producer storage;
   a stream frame uses an IOSurface that is writable only after its last GPU read. */
- (void)renderMetal {
    if (!_mtlPS || !_metalLayer || _framesInFlight >= IDD_SURF_COUNT) return;
    BOOL liveResize = self.view.inLiveResize && !_gpuDisplay;
    _metalLayer.presentsWithTransaction = liveResize;
    CGFloat scale = _metalLayer.contentsScale ?: 1.0;
    CGSize want = CGSizeMake(self.view.bounds.size.width * scale, self.view.bounds.size.height * scale);
    if (want.width < 1 || want.height < 1) return;
    BOOL resized = !CGSizeEqualToSize(_drawableSize, want);
    if (resized) { _metalLayer.drawableSize = want; _drawableSize = want; }

    uint64_t drawTicks = _viewerMetrics.enabled ? mach_absolute_time() : 0;
    AsbGpuDisplayFrame *incoming = [_gpuDisplay takeFrame];
    BOOL newGpuFrame = incoming != nil;
    if (incoming) {
        if (!_gpuFrame) {
            _frontValid = NO;
            _metalLayer.displaySyncEnabled = YES;
        }
        BOOL geometryChanged = !_gpuFrame || incoming.texture.width != _gpuFrame.texture.width ||
            incoming.texture.height != _gpuFrame.texture.height;
        _gpuFrame = incoming;
        _needsRedraw = YES;
        pthread_mutex_lock(&_inputLock);
        BOOL firstFrame = !_hasDisplayFrame;
        _hasDisplayFrame = YES;
        pthread_mutex_unlock(&_inputLock);
        pthread_mutex_lock(&_curLock);
        _displayReady = YES;
        pthread_mutex_unlock(&_curLock);
        if (firstFrame || geometryChanged) [self updateDisplaySize:geometryChanged];
    }
    AsbGpuDisplayFrame *gpuFrame = _gpuFrame;
    uint64_t receivedTicks = gpuFrame.receivedTicks;
    if (newGpuFrame && _viewerMetrics.enabled) {
        if (_viewerMetrics.lastDrawnReceivedTicks)
            direct_timing(&_viewerMetrics, DirectArrivalInterval,
                direct_milliseconds(_viewerMetrics.lastDrawnReceivedTicks, receivedTicks));
        _viewerMetrics.lastDrawnReceivedTicks = receivedTicks;
    }
    pthread_mutex_lock(&_fbLock);
    uint32_t width = _fbW, height = _fbH;
    BOOL newStreamFrame = !gpuFrame && !(_gpuDisplay && _gpuOutputFP16) &&
        _fbValid && _fbSeq != _renderSeq && _fb && width && height;
    pthread_mutex_unlock(&_fbLock);
    if (!newGpuFrame && !newStreamFrame && !resized && !_needsRedraw) return;

    int surface = -1;
    id<MTLTexture> texture = gpuFrame.texture;
    BOOL clear = _clearGpuFrame && !gpuFrame && !newStreamFrame;
    if (!gpuFrame && !clear) {
        if (newStreamFrame) {
            if (_surfW != width || _surfH != height) {
                for (unsigned i = 0; i < IDD_SURF_COUNT; ++i) if (_surfaceReads[i]) return;
                [self recreateSurfacesW:width h:height];
            }
            if (!_surf[0] || !_surfW || !_surfH) return;
            for (unsigned n = 1; n <= IDD_SURF_COUNT; ++n) {
                unsigned candidate = (_frontIdx + n) % IDD_SURF_COUNT;
                if (!_surfaceReads[candidate]) { surface = (int)candidate; break; }
            }
            if (surface < 0) return;
            IOSurfaceLock(_surf[surface], 0, NULL);
            uint8_t *destination = IOSurfaceGetBaseAddress(_surf[surface]);
            size_t stride = IOSurfaceGetBytesPerRow(_surf[surface]);
            pthread_mutex_lock(&_fbLock);
            if (!_fbValid || _fbW != _surfW || _fbH != _surfH) {
                pthread_mutex_unlock(&_fbLock);
                IOSurfaceUnlock(_surf[surface], 0, NULL);
                return;
            }
            size_t bytes = _fbStride < stride ? _fbStride : stride;
            for (uint32_t row = 0; row < _fbH; ++row)
                memcpy(destination + row * stride, _fb + (size_t)row * _fbStride, bytes);
            _renderSeq = _fbSeq;
            pthread_mutex_unlock(&_fbLock);
            IOSurfaceUnlock(_surf[surface], 0, NULL);
            _frontIdx = surface;
            _frontValid = YES;
            _needsRedraw = YES;
        } else {
            if (!_frontValid) return;
            surface = _frontIdx;
        }
        texture = _surfTex[surface];
    }
    if (!texture && !clear) return;
    BOOL fp16 = clear ? _metalLayer.pixelFormat == MTLPixelFormatRGBA16Float : _gpuDisplay && _gpuOutputFP16;
    BOOL hdr = gpuFrame && [self gpuFrameIsHDR];
    MTLPixelFormat outputFormat = fp16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipeline = _gpuColorPQ ? _mtlPqPS : fp16 ? _mtlHdrPS : _mtlPS;
    if (!pipeline) return;
    CGColorSpaceRef current = _metalLayer.colorspace;
    CFStringRef name = current ? CGColorSpaceGetName(current) : NULL;
    BOOL colorMismatch = fp16 ? !name || !CFEqual(name, kCGColorSpaceExtendedLinearSRGB) : current != NULL;
    BOOL configure = !clear && (_metalLayer.pixelFormat != outputFormat || colorMismatch ||
        _metalLayer.wantsExtendedDynamicRangeContent != hdr);
    if (configure) {
        _needsRedraw = YES;
        if (_framesInFlight) return;
        CGColorSpaceRef colorSpace = fp16 ? CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB) : NULL;
        if (fp16 && !colorSpace) return;
        _metalLayer.pixelFormat = outputFormat;
        _metalLayer.colorspace = colorSpace;
        _metalLayer.wantsExtendedDynamicRangeContent = hdr;
        if (colorSpace) CGColorSpaceRelease(colorSpace);
    }
    uint64_t drawableTicks = _viewerMetrics.enabled ? mach_absolute_time() : 0;
    id<CAMetalDrawable> drawable = [_metalLayer nextDrawable];
    if (newGpuFrame && _viewerMetrics.enabled) {
        direct_timing(&_viewerMetrics, DirectReceiveToDraw, direct_milliseconds(receivedTicks, drawTicks));
        direct_timing(&_viewerMetrics, DirectDrawableWait, direct_milliseconds(drawableTicks, mach_absolute_time()));
    }
    if (!drawable) return;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = clear ? MTLClearColorMake(0, 0, 0, 1) : MTLClearColorMake(0.05, 0.05, 0.07, 1.0);
    id<MTLCommandBuffer> command = [_mtlQ commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return;
    if (!clear) {
        CGRect fit = idd_letterbox(drawable.texture.width, drawable.texture.height,
            texture.width, texture.height, NULL);
        [encoder setViewport:(MTLViewport){fit.origin.x, fit.origin.y, fit.size.width, fit.size.height, 0, 1}];
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:texture atIndex:0];
        [encoder setFragmentSamplerState:_mtlSamp atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [encoder endEncoding];
    _clearGpuFrame = NO;
    ++_framesInFlight;
    if (surface >= 0) ++_surfaceReads[surface];
    _needsRedraw = NO;
    __weak IddDisplayWindow *weakSelf = self;
    [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        /* Retain the frame's producer lease through the GPU completion. */
        if (completed.status == MTLCommandBufferStatusError)
            NSLog(@"IDD Metal: frame %llu presentation failed: %@",
                (unsigned long long)(gpuFrame ? gpuFrame.packet.sequence : 0), completed.error);
        uint64_t completedTicks = mach_absolute_time();
        double gpuMs = completed.GPUStartTime > 0 && completed.GPUEndTime >= completed.GPUStartTime
            ? (completed.GPUEndTime - completed.GPUStartTime) * 1000 : -1;
        dispatch_async(dispatch_get_main_queue(), ^{
            IddDisplayWindow *owner = weakSelf;
            if (!owner) return;
            if (newGpuFrame && owner->_viewerMetrics.enabled) {
                if (gpuMs >= 0) direct_timing(&owner->_viewerMetrics, DirectViewerGpu, gpuMs);
                direct_timing(&owner->_viewerMetrics, DirectReceiveToGpuComplete,
                    direct_milliseconds(receivedTicks, completedTicks));
            }
            --owner->_framesInFlight;
            if (surface >= 0) --owner->_surfaceReads[surface];
            if (!owner->_stop) [owner scheduleRender];
        });
    }];
    if (newGpuFrame) {
        uint64_t session = _gpuDisplaySession;
        uint32_t sourcePid = gpuFrame.packet.sourcePid;
        uint32_t frameWidth = (uint32_t)texture.width, frameHeight = (uint32_t)texture.height;
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            CFTimeInterval when = shown.presentedTime;
            if (when <= 0) return;
            uint64_t callbackTicks = mach_absolute_time();
            dispatch_async(dispatch_get_main_queue(), ^{
                IddDisplayWindow *owner = weakSelf;
                if (!owner || owner->_stop) return;
                if (owner->_confirmGpuPresentation && owner->_gpuDisplaySession == session) {
                    owner->_confirmGpuPresentation = NO;
                    pthread_mutex_lock(&owner->_inputLock);
                    if (owner->_displaySession == session && owner->_displayFd >= 0)
                        owner->_gpuPresentationPending = YES;
                    pthread_mutex_unlock(&owner->_inputLock);
                }
                AsbViewerMetrics *state = &owner->_viewerMetrics;
                if (state->enabled) {
                    direct_timing(state, DirectReceiveToPresentedCallback, direct_milliseconds(receivedTicks, callbackTicks));
                    double receivedTime = direct_milliseconds(0, receivedTicks) / 1000;
                    double callbackTime = direct_milliseconds(0, callbackTicks) / 1000;
                    direct_timing(state, DirectReceiveToPresented, (when - receivedTime) * 1000);
                    direct_timing(state, DirectPresentedToCallback, (callbackTime - when) * 1000);
                }
                ++state->actuallyPresented;
                if (state->actuallyPresented == 1)
                    NSLog(@"IDD [%@]: shared GPU frame presented (%ux%u, source PID %u)",
                        owner.name, frameWidth, frameHeight, sourcePid);
                if (!state->presentationReportTime) {
                    state->presentationReportTime = when;
                    state->reportedPresented = state->actuallyPresented;
                    return;
                }
                CFTimeInterval seconds = when - state->presentationReportTime;
                if (seconds >= 1) {
                    if (state->report) {
                        fprintf(stdout, "{\"actualPresented\":%llu,\"displayedFps\":%.3f,\"seconds\":%.3f}\n",
                            (unsigned long long)state->actuallyPresented,
                            (state->actuallyPresented - state->reportedPresented) / seconds, seconds);
                        if (state->enabled) direct_report_timing(state);
                    }
                    state->reportedPresented = state->actuallyPresented;
                    state->presentationReportTime = when;
                }
            });
        }];
    }
    if (liveResize) {
        [command commit];
        [command waitUntilScheduled];
        [drawable present];
    } else {
        [command presentDrawable:drawable];
        [command commit];
    }
    if (newGpuFrame && _viewerMetrics.enabled)
        direct_timing(&_viewerMetrics, DirectEncodeCpu, direct_milliseconds(drawTicks, mach_absolute_time()));
    if (newGpuFrame && _viewerMetrics.report) {
        ++_viewerMetrics.displayed;
        if (_viewerMetrics.displayed == 1 || _viewerMetrics.displayed % 120 == 0) {
            AsbDirectFrame packet = gpuFrame.packet;
            fprintf(stdout, "{\"directPresented\":%llu,\"cpuPixelCopies\":0,\"sourcePid\":%u,\"sequence\":%llu,\"generation\":%llu,\"slot\":%u,\"width\":%u,\"height\":%u,\"rowPitch\":%u}\n",
                (unsigned long long)_viewerMetrics.displayed, packet.sourcePid,
                (unsigned long long)packet.sequence, (unsigned long long)packet.generation,
                packet.slot, packet.width, packet.height, packet.rowPitch);
        }
    }
}

- (uint32_t)frameWidth { return _gpuFrame ? (uint32_t)_gpuFrame.texture.width : (_frontValid ? _surfW : 0); }
- (uint32_t)frameHeight { return _gpuFrame ? (uint32_t)_gpuFrame.texture.height : (_frontValid ? _surfH : 0); }

- (AsbGpuDisplayFrame *)screenshotFrameWaitingForSource:(BOOL *)waiting {
    dispatch_assert_queue(dispatch_get_main_queue());
    *waiting = NO;
    if (!_stop && _gpuSocketPath.length && !_gpuDisplay) {
        pthread_mutex_lock(&_inputLock);
        *waiting = _displayGeneration && !_hasDisplayFrame;
        pthread_mutex_unlock(&_inputLock);
    }
    return _stop ? nil : ([_gpuDisplay pendingFrame] ?: _gpuFrame);
}

#pragma mark - Cursor access (main thread, render timer)

/* Apply the cursor stashed by the ch2 reader (built from the VDD wire cursor header). Rebuild
   when the shape/visibility changes or the window scale changes (retina-aware). Returns the
   NSCursor to install, or nil if nothing changed. */
- (NSCursor *)currentCursorForScale:(double)scale {
    pthread_mutex_lock(&_curLock);
    if (!_displayReady || !_cursorKnown) {
        pthread_mutex_unlock(&_curLock);
        NSCursor *arrow = [NSCursor arrowCursor];
        if (_nsCursor == arrow) return nil;
        _nsCursor = arrow;
        _curBlobApplied = 0;
        return arrow;
    }
    uint32_t seq = _curBlobSeq;
    if ((seq == _curBlobApplied && fabs(scale - _curScale) < 0.01) || !_curBlob) {
        pthread_mutex_unlock(&_curLock);
        return nil;
    }
    NSCursor *nc = buildGuestCursor((AsbCursor *)_curBlob, scale);
    pthread_mutex_unlock(&_curLock);
    if (nc) { _curBlobApplied = seq; _curScale = scale; _nsCursor = nc; }
    return nc;
}
- (NSCursor *)appliedCursor { return _nsCursor; }

#pragma mark - Input (main thread -> ch3 fd)

- (void)sendInput:(uint32_t)type p1:(uint32_t)p1 p2:(uint32_t)p2 p3:(uint32_t)p3 {
    if (_viewerMetrics.inputEnabled && type == INPUT_MOUSE_BUTTON && p2)
        fprintf(stdout, "{\"directInputDown\":true,\"utcMs\":%.3f,\"button\":%u}\n",
            (CFAbsoluteTimeGetCurrent() + kCFAbsoluteTimeIntervalSince1970) * 1000, p1);
    if (_mousePositionRequest && ((type == INPUT_MOUSE_BUTTON && p2) || type == INPUT_MOUSE_WHEEL))
        [self fallbackMousePosition];
    InputPacket pkt = { INPUT_MAGIC, type, p1, p2, p3 };
    /* ENQUEUE ONLY — the AppKit main thread does ZERO ch3 socket I/O. The input worker thread
       (inputLoop) drains this ring and does the actual blocking send + owns reconnect. Any guest
       input-helper/agent/VDD restart (or desktop/session switch) can stall ch3, but that backpressure
       only ever stalls the worker thread — never the UI or the HTTP API served on the main run loop.
       (A non-blocking main-thread send would not suffice: the main thread stays coupled to ch3's live
       state and can pin in __sendto.) Bounded ring, drop-OLDEST when full (latest position wins). */
    pthread_mutex_lock(&_inqLock);
    if (_inputReady && !_stop) [self enqueueInputLocked:pkt];
    pthread_mutex_unlock(&_inqLock);
}

- (void)enqueueInputLocked:(InputPacket)pkt {
    if (pkt.type == INPUT_MOUSE_MOVE && _gpuDisplay && _inqHead != _inqTail) {
        uint32_t last = (_inqTail + IDD_INQ_CAP - 1) % IDD_INQ_CAP;
        if (_inq[last].type == INPUT_MOUSE_MOVE) {
            _inq[last] = pkt;
            return;
        }
    }
    uint32_t next = (_inqTail + 1) % IDD_INQ_CAP;
    if (next == _inqHead) _inqHead = (_inqHead + 1) % IDD_INQ_CAP;   /* full -> drop oldest */
    _inq[_inqTail] = pkt;
    _inqTail = next;
    pthread_cond_signal(&_inqCond);
}

- (void)recordMoveX:(double)x y:(double)y width:(uint32_t)width height:(uint32_t)height {
    if (_mousePositionRequest) return;
    _moveX = x; _moveY = y; _hasMove = 1;
    _moveWidth = width; _moveHeight = height;
    if (_gpuDisplay && !_relativeMouse) [self flushMove];
}
- (void)flushMove {
    if (_mousePositionRequest) return;
    if (_relativeMouse) {
        int32_t dx = (int32_t)fmax(INT32_MIN, fmin(INT32_MAX, _relativeX));
        int32_t dy = (int32_t)fmax(INT32_MIN, fmin(INT32_MAX, _relativeY));
        _relativeX -= dx;
        _relativeY -= dy;
        if (dx || dy) [self sendInput:INPUT_MOUSE_RELATIVE p1:(uint32_t)dx p2:(uint32_t)dy p3:0];
        return;
    }
    if (_hasMove) {
        _hasMove = 0;
        pthread_mutex_lock(&_inqLock);
        if (_inputReady && !_stop)
            [self enqueueInputLocked:asb_mouse_move(_moveX, _moveY, _moveWidth, _moveHeight, _mouseVersion)];
        pthread_mutex_unlock(&_inqLock);
    }
}

#pragma mark - Reader threads (frame + input)

- (BOOL)readDisplay:(int)fd bytes:(void *)bytes length:(int)length
            session:(uint64_t)session idle:(BOOL)idle {
    uint8_t *out = bytes;
    int remaining = length;
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (remaining > 0) {
        if (_stop) return NO;
        BOOL betweenPackets = idle && remaining == length;
        if (betweenPackets) {
            DisplayGpuPacket request = {0};
            pthread_mutex_lock(&_inputLock);
            if (_displayFd == fd && _displaySession == session) {
                if (_gpuPresentationPending) {
                    request.magic = DISPLAY_GPU_MAGIC;
                    request.type = DISPLAY_GPU_PRESENTED;
                    request.version = DISPLAY_GPU_VERSION;
                    request.session = session;
                    _gpuPresentationPending = NO;
                } else if (_resizeSupported && _hasDisplayFrame && !_displaySizing && _sizeRequest.session == session) {
                    request = _sizeRequest;
                    memset(&_sizeRequest, 0, sizeof(_sizeRequest));
                }
            }
            pthread_mutex_unlock(&_inputLock);
            if (request.type && !idd_wr_full(fd, &request, sizeof(request))) return NO;
        } else {
            clock_gettime(CLOCK_MONOTONIC, &now);
            if ((now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec >= 5000000000LL)
                return NO;
        }
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(fd, &readable);
        struct timeval timeout = {0, 100000};
        int ready = select(fd + 1, &readable, NULL, NULL, &timeout);
        if (ready < 0) { if (errno == EINTR) continue; return NO; }
        if (!ready) continue;
        if (betweenPackets) clock_gettime(CLOCK_MONOTONIC, &start);
        ssize_t n = recv(fd, out, (size_t)remaining, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return NO;
        out += n;
        remaining -= (int)n;
    }
    return YES;
}

/* Reconstruct the VDD wire stream from the ch2 fd into _fb. We connect via the transport (host is
   the connector; the VDD's asb_accept claims the slot and, on each fresh accept, sends a full frame
   first then dirty-rect frames + cursor updates). On EOF/error we close the fd and reconnect — a new
   accept => a fresh full frame, exactly like reopening the IDD window. Mirrors display_recv_thread. */
- (void)displayLoop {
    __weak IddDisplayWindow *weakSelf = self;
    uint8_t *scratch = NULL;
    size_t   scratchSz = 0;
    while (!_stop) {
        int fd = [_transport connectChannel:ASB_CH_DISPLAY timeoutMs:2000];
        if (fd < 0) { if (_stop) break; usleep(200000); continue; }
        /* Publish the fd BEFORE the blocking read loop so teardown can shutdown() it to unblock us. */
        pthread_mutex_lock(&_inputLock);
        _displayFd = fd;
        _displaySession = ((uint64_t)(uint32_t)getpid() << 32) | ++_displayGeneration;
        uint64_t session = _displaySession;
        _gpuPresentationPending = NO;
        _resizeSupported = NO;
        _refreshSupported = NO;
        _hasDisplayFrame = NO;
        memset(&_sizeRequest, 0, sizeof(_sizeRequest));
        memset(&_lastSizeRequest, 0, sizeof(_lastSizeRequest));
        pthread_mutex_unlock(&_inputLock);
        struct timeval sendTimeout = {1, 0};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
        DisplayGpuPacket query = {0};
        query.magic = DISPLAY_GPU_MAGIC;
        query.type = DISPLAY_GPU_QUERY;
        query.version = DISPLAY_GPU_VERSION;
        query.session = session;
        query.reserved = DISPLAY_GPU_CAP_RESIZE | DISPLAY_GPU_CAP_IVSHMEM;
        if (_mtlPS && _gpuSocketPath.length) {
            NSString *poolPath = [_gpuSocketPath.stringByDeletingLastPathComponent
                stringByAppendingPathComponent:@"gpupv-primary-surfaces.bin"];
            AsbSurfacePoolHeader header = {0};
            if (asb_gpu_read_pool_header(poolPath.fileSystemRepresentation, &header) &&
                header.version == ASB_STANDARD_SURFACE_VERSION && header.epoch &&
                (header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_LEASES) &&
                asb_gpu_primary_ready_epoch(poolPath.fileSystemRepresentation, header.bytes, 0) == header.epoch &&
                asb_gpu_control_socket_ready(_gpuSocketPath.fileSystemRepresentation, [VmDir ownerUID])) {
                query.reserved |= DISPLAY_GPU_CAP_REFRESH | DISPLAY_GPU_CAP_TEXTURE;
                if (_mtlHdrPS && (header.features & ASB_SURFACE_POOL_FEATURE_FP16))
                    query.reserved |= DISPLAY_GPU_CAP_SCRGB;
                if (_mtlPqPS && (header.features & ASB_SURFACE_POOL_FEATURE_RGB10A2))
                    query.reserved |= DISPLAY_GPU_COLOR_PQ;
            }
        }
        if (!idd_wr_full(fd, &query, sizeof(query))) shutdown(fd, SHUT_RDWR);

        for (;;) {
            if (_stop) break;
            uint32_t magic;
            if (![self readDisplay:fd bytes:&magic length:4 session:session idle:YES]) break;

            if (magic == DISPLAY_GPU_MAGIC) {
                DisplayGpuPacket packet = {0};
                packet.magic = magic;
                if (![self readDisplay:fd bytes:(uint8_t *)&packet + 4 length:sizeof(packet) - 4 session:session idle:NO]) break;
                if (packet.version != DISPLAY_GPU_VERSION || packet.session != session) break;
                pthread_mutex_lock(&_inputLock);
                if (packet.type == DISPLAY_GPU_CAPS) {
                    uint64_t required = DISPLAY_GPU_CAP_RESIZE | DISPLAY_GPU_CAP_IVSHMEM;
                    _resizeSupported = packet.status == 0 && (packet.reserved & required) == required &&
                        packet.slot <= DISPLAY_SIZE_WINDOW && packet.width && packet.height &&
                        packet.width <= DISPLAY_MAX_WIDTH && packet.height <= DISPLAY_MAX_HEIGHT;
                    _smallModes = (packet.reserved & DISPLAY_GPU_CAP_SMALL_MODES) != 0;
                    _guestSizeMode = packet.slot;
                    _refreshSupported = _resizeSupported && (packet.reserved & DISPLAY_GPU_CAP_REFRESH) &&
                        packet.handle >= DISPLAY_MIN_REFRESH && packet.handle <= DISPLAY_MAX_REFRESH;
                    _guestRefresh = _refreshSupported ? (uint32_t)packet.handle : 60;
                } else if (packet.type == DISPLAY_GPU_RESIZED && packet.status != 0) {
                    _resizeSupported = NO;
                    _refreshSupported = NO;
                    memset(&_sizeRequest, 0, sizeof(_sizeRequest));
                    memset(&_lastSizeRequest, 0, sizeof(_lastSizeRequest));
                    NSLog(@"IDD [%@]: display resize rejected (0x%08x)", self.name, packet.status);
                }
                pthread_mutex_unlock(&_inputLock);
                dispatch_async(dispatch_get_main_queue(), ^{
                    IddDisplayWindow *owner = weakSelf;
                    if (!owner) return;
                    pthread_mutex_lock(&owner->_inputLock);
                    BOOL current = owner->_displaySession == session && owner->_displayFd == fd;
                    pthread_mutex_unlock(&owner->_inputLock);
                    if (current) {
                        [owner startGpuDisplay:packet fd:fd];
                        [owner updateDisplaySize:NO];
                    }
                });
                continue;
            }

            if (magic == VDD_CURSOR_MAGIC) {
                WireCursorHeader ch;
                ch.magic = magic;
                if (![self readDisplay:fd bytes:(uint8_t *)&ch + 4 length:sizeof(ch) - 4 session:session idle:NO]) break;
                uint8_t *shape = NULL;
                if (ch.shape_updated) {
                    if (!idd_cursor_geometry_valid(ch.width, ch.height, ch.pitch, ch.xhot, ch.yhot,
                                                   ch.cursor_type, ch.shape_data_size)) break;
                    shape = malloc(ch.shape_data_size);
                    if (!shape) break;
                    if (![self readDisplay:fd bytes:shape length:(int)ch.shape_data_size session:session idle:NO]) { free(shape); break; }
                } else if (ch.shape_data_size != 0) break;
                /* Build an AsbCursor blob (header + image) so the render timer reuses buildGuestCursor
                   unchanged. shape_updated=0 => keep last image, update visibility only. */
                pthread_mutex_lock(&_curLock);
                _cursorKnown = YES;
                _guestCursorVisible = ch.visible != 0;
                if (shape) {
                    uint8_t *blob = malloc(sizeof(AsbCursor) + ch.shape_data_size);
                    if (blob) {
                        AsbCursor *c = (AsbCursor *)blob;
                        memset(c, 0, sizeof(*c));
                        c->magic = ASB_CURSOR_MAGIC;
                        c->visible = ch.visible; c->width = ch.width; c->height = ch.height;
                        c->pitch = ch.pitch; c->xhot = ch.xhot; c->yhot = ch.yhot;
                        c->cursor_type = ch.cursor_type; c->image_size = ch.shape_data_size;
                        memcpy(blob + sizeof(AsbCursor), shape, ch.shape_data_size);
                        free(_curBlob); _curBlob = blob; _curBlobSeq++;
                    }
                } else {
                    if (!_curBlob) {
                        AsbCursor *emptyCursor = calloc(1, sizeof(*emptyCursor));
                        _curBlob = (uint8_t *)emptyCursor;
                        _curBlobSeq++;
                    }
                    AsbCursor *c = (AsbCursor *)_curBlob;
                    if (c && c->visible != ch.visible) { c->visible = ch.visible; _curBlobSeq++; }
                }
                pthread_mutex_unlock(&_curLock);
                free(shape);
                continue;
            }

            if (magic != VDD_FRAME_MAGIC) break;   /* desync -> reconnect */

            WireFrameHeader fh;
            fh.magic = magic;
            if (![self readDisplay:fd bytes:(uint8_t *)&fh + 4 length:sizeof(fh) - 4 session:session idle:NO]) break;
            if (fh.width == 0 || fh.height == 0 || fh.stride < fh.width * 4 ||
                fh.width > 8192 || fh.height > 8192) break;

            /* (Re)allocate the working framebuffer if geometry changed. */
            BOOL geometryChanged = _fbW != fh.width || _fbH != fh.height;
            if (geometryChanged || _fbStride != fh.stride || !_fb) {
                uint8_t *nb = malloc((size_t)fh.stride * fh.height);
                if (!nb) break;
                pthread_mutex_lock(&_fbLock);
                free(_fb); _fb = nb;
                _fbValid = NO;
                _fbW = fh.width; _fbH = fh.height; _fbStride = fh.stride;
                memset(_fb, 0, (size_t)_fbStride * _fbH);
                pthread_mutex_unlock(&_fbLock);
            }

            if (fh.dirty_rect_count == 0) {
                /* Full frame: data_size then height*stride bytes. Read into scratch FIRST (unlocked)
                   so a multi-MB blocking recv never holds _fbLock: renderTick (main thread) also takes
                   _fbLock, so holding it across the recv would stall the whole UI for the transfer.
                   _fbLock is taken only for the memcpy into _fb (as in the dirty-rect path below). */
                uint32_t data_size = 0;
                if (![self readDisplay:fd bytes:&data_size length:4 session:session idle:NO]) break;
                uint32_t want = _fbStride * _fbH;
                if (data_size != want) break;
                if (data_size > scratchSz) { free(scratch); scratch = malloc(data_size); scratchSz = data_size; if (!scratch) break; }
                if (![self readDisplay:fd bytes:scratch length:(int)data_size session:session idle:NO]) break;
                pthread_mutex_lock(&_fbLock);
                memcpy(_fb, scratch, data_size);
                _fbValid = YES;
                _fbSeq++;
                pthread_mutex_unlock(&_fbLock);
            } else {
                /* Dirty rects: rects[], data_size, then per-rect packed rows. */
                if (!_fbValid || fh.dirty_rect_count > VDD_MAX_DIRTY) break;
                WireRect rects[VDD_MAX_DIRTY];
                if (![self readDisplay:fd bytes:rects length:(int)(fh.dirty_rect_count * sizeof(WireRect)) session:session idle:NO]) break;
                uint32_t data_size = 0;
                if (![self readDisplay:fd bytes:&data_size length:4 session:session idle:NO]) break;
                if (data_size > scratchSz) { free(scratch); scratch = malloc(data_size); scratchSz = data_size; if (!scratch) break; }
                if (![self readDisplay:fd bytes:scratch length:(int)data_size session:session idle:NO]) break;
                pthread_mutex_lock(&_fbLock);
                size_t off = 0;
                for (uint32_t i = 0; i < fh.dirty_rect_count; i++) {
                    int left = rects[i].left, top = rects[i].top, right = rects[i].right, bot = rects[i].bottom;
                    if (left < 0) left = 0; if (top < 0) top = 0;
                    if (right > (int)_fbW) right = (int)_fbW;
                    if (bot > (int)_fbH) bot = (int)_fbH;
                    if (left >= right || top >= bot) continue;
                    uint32_t rw = (uint32_t)(right - left), rh = (uint32_t)(bot - top);
                    for (uint32_t row = 0; row < rh; row++) {
                        if (off + rw * 4 > data_size) { i = fh.dirty_rect_count; break; }
                        memcpy(_fb + (size_t)(top + row) * _fbStride + (size_t)left * 4,
                               scratch + off, rw * 4);
                        off += rw * 4;
                    }
                }
                _fbSeq++;
                pthread_mutex_unlock(&_fbLock);
            }
            pthread_mutex_lock(&_curLock);
            _displayReady = YES;
            pthread_mutex_unlock(&_curLock);
            pthread_mutex_lock(&_inputLock);
            BOOL firstFrame = !_hasDisplayFrame;
            _hasDisplayFrame = YES;
            pthread_mutex_unlock(&_inputLock);
            [self scheduleRender];
            if (firstFrame || geometryChanged) dispatch_async(dispatch_get_main_queue(), ^{
                IddDisplayWindow *owner = weakSelf;
                if (!owner) return;
                pthread_mutex_lock(&owner->_inputLock);
                BOOL current = owner->_displaySession == session && owner->_displayFd == fd;
                pthread_mutex_unlock(&owner->_inputLock);
                if (current) [owner updateDisplaySize:geometryChanged];
            });
        }

        pthread_mutex_lock(&_fbLock);
        _fbValid = NO;
        pthread_mutex_unlock(&_fbLock);
        pthread_mutex_lock(&_curLock);
        _displayReady = NO;
        _cursorKnown = NO;
        pthread_mutex_unlock(&_curLock);
        dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf releaseMouseCapture]; });
        pthread_mutex_lock(&_inputLock);
        if (_displayFd == fd) _displayFd = -1;   /* unpublish before close so teardown won't shutdown a reused fd */
        _resizeSupported = NO;
        _refreshSupported = NO;
        _hasDisplayFrame = NO;
        memset(&_sizeRequest, 0, sizeof(_sizeRequest));
        pthread_mutex_unlock(&_inputLock);
        dispatch_async(dispatch_get_main_queue(), ^{
            IddDisplayWindow *owner = weakSelf;
            if (!owner) return;
            owner->_frontValid = NO;
            if (owner->_gpuDisplaySession == session) [owner stopGpuDisplay];
            [owner updateDisplaySize:NO];
        });
        close(fd);   /* tears the pump down + releases the slot; reconnect = a fresh VDD full frame */
        if (!_stop) usleep(100000);
    }
    free(scratch);
}

/* Own ch3 on the worker: drain the main thread's input queue, reconnect on failure,
   and flush queued key releases before closing. Socket writes are nonblocking. */
- (void)inputLoop {
    __weak IddDisplayWindow *weakSelf = self;
    while (!_stop) {
        int keyboardVersion, mouseVersion;
        int fd = asb_mac_input_viewer(_asbInput, &_stop, &keyboardVersion, &mouseVersion);
        if (fd < 0) { if (_stop) break; usleep(200000); continue; }
        /* EPIPE not SIGPIPE: when the transport pump tears this slot down on guest-acceptor death it
           closes our socketpair peer, so a send here must fail with EPIPE (-> reconnect), never signal. */
        { int one = 1; setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); }
        /* Genuinely non-blocking, mirroring Windows' ioctlsocket(FIONBIO) on the input socket
           (vm_display_idd.c:1560): macOS does not reliably honor MSG_DONTWAIT on AF_UNIX SOCK_STREAM, so
           without O_NONBLOCK the worker can still briefly block in __sendto on a full ring. With it, send
           returns EAGAIN instantly (-> drop) and only a real error/EOF triggers reconnect. */
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        pthread_mutex_lock(&_inqLock);
        _inqHead = _inqTail = 0;
        memset(_heldKeys, 0, sizeof(_heldKeys));
        _keyboardVersion = keyboardVersion;
        _mouseVersion = mouseVersion;
        uint64_t connection = ++_inputConnection;
        _inputReady = YES;
        pthread_mutex_unlock(&_inqLock);
        BOOL dead = NO;
        uint8_t received[sizeof(InputPacket)];
        size_t receivedCount = 0;
        while (!_stop && !dead) {
            /* 1) Wait briefly for queued input, then drain it into a local batch. The cond wait wakes
               immediately when -sendInput: enqueues, or after 50 ms so we still periodically poll the
               fd for EOF (a guest input-helper respawn while input is idle). */
            InputPacket batch[IDD_INQ_CAP];
            int nbatch = 0;
            pthread_mutex_lock(&_inqLock);
            if (_inqHead == _inqTail && !_stop) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_nsec += 50 * 1000 * 1000;
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&_inqCond, &_inqLock, &ts);
            }
            while (_inqHead != _inqTail && nbatch < IDD_INQ_CAP) {
                batch[nbatch++] = _inq[_inqHead];
                _inqHead = (_inqHead + 1) % IDD_INQ_CAP;
            }
            uint64_t moveGeneration = _mouseMoveGeneration;
            pthread_mutex_unlock(&_inqLock);

            /* 2) Send the batch NON-BLOCKING — mirrors the proven Windows send_input
               (vm_display_idd.c:504). EAGAIN/EWOULDBLOCK = ch3 send buffer momentarily full -> DROP the
               packet, keep the connection (input is droppable; never block this worker waiting on the
               guest). Any OTHER error, or a partial write (which would misalign the guest's fixed 20-byte
               reads), means the channel is dead -> reconnect + resync on a fresh accept. The dead signal
               arrives because the transport pump tears the slot down + closes our fd when the guest
               acceptor stops draining (force-killed helper) — the ivshmem analog of an hvsocket RST — so
               this send then fails (EPIPE) exactly like Windows. A guest that is merely slow keeps
               draining, so EAGAIN-drop just sheds a few stale input events without dropping the link. */
            for (int i = 0; i < nbatch; i++) {
                pthread_mutex_lock(&_inqLock);
                BOOL move = batch[i].type == INPUT_MOUSE_MOVE || batch[i].type == INPUT_MOUSE_RELATIVE;
                if ((move && (moveGeneration != _mouseMoveGeneration || _mousePositionRequest)) ||
                    (batch[i].type == INPUT_MOUSE_MOVE && _relativeMouse) ||
                    (batch[i].type == INPUT_MOUSE_RELATIVE &&
                        (!_relativeMouse || _mouseVersion < INPUT_MOUSE_VERSION)) ||
                    (batch[i].type == INPUT_MOUSE_POSITION_QUERY &&
                        (!_mousePositionRequest || batch[i].param1 != _mousePositionRequest))) {
                    pthread_mutex_unlock(&_inqLock);
                    continue;
                }
                ssize_t wn = send(fd, &batch[i], sizeof(InputPacket), MSG_DONTWAIT);
                pthread_mutex_unlock(&_inqLock);
                if (wn == (ssize_t)sizeof(InputPacket)) continue;            /* delivered */
                if (wn < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;  /* full -> drop */
                dead = YES; break;                                          /* error/partial -> reconnect */
            }
            if (dead || _stop) break;

            fd_set rfds; FD_ZERO(&rfds); FD_SET(fd, &rfds);
            struct timeval tv = { .tv_sec = 0, .tv_usec = 0 };
            int s = select(fd + 1, &rfds, NULL, NULL, &tv);
            if (s < 0) { if (errno == EINTR) continue; dead = YES; break; }
            if (s > 0 && FD_ISSET(fd, &rfds)) {
                if (mouseVersion == 0) {
                    char drain[64];
                    ssize_t rd = recv(fd, drain, sizeof(drain), 0);
                    if (rd == 0 || (rd < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                        dead = YES;
                } else for (;;) {
                    ssize_t rd = recv(fd, received + receivedCount, sizeof(received) - receivedCount, 0);
                    if (rd <= 0) {
                        if (rd == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                            dead = YES;
                        break;
                    }
                    receivedCount += (size_t)rd;
                    if (receivedCount == sizeof(InputPacket)) {
                        InputPacket reply;
                        memcpy(&reply, received, sizeof(reply));
                        receivedCount = 0;
                        if (reply.magic != INPUT_MAGIC) { dead = YES; break; }
                        if (reply.type == INPUT_UNICODE_ERROR)
                            NSLog(@"IDD [%@]: Guest could not accept Unicode input in the current focus.", self.name);
                        if (reply.type == INPUT_MOUSE_POSITION_REPLY) {
                            dispatch_async(dispatch_get_main_queue(), ^{
                                [weakSelf finishMousePosition:reply connection:connection];
                            });
                        }
                    }
                }
            }
        }

        if (_stop && !dead) {
            pthread_mutex_lock(&_inqLock);
            while (_inqHead != _inqTail) {
                InputPacket pkt = _inq[_inqHead];
                _inqHead = (_inqHead + 1) % IDD_INQ_CAP;
                if (send(fd, &pkt, sizeof(pkt), MSG_DONTWAIT) != (ssize_t)sizeof(pkt)) break;
            }
            pthread_mutex_unlock(&_inqLock);
        }
        pthread_mutex_lock(&_inqLock);
        _inputReady = NO;
        _keyboardVersion = 1;
        _mouseVersion = 0;
        _inqHead = _inqTail = 0;
        memset(_heldKeys, 0, sizeof(_heldKeys));
        pthread_mutex_unlock(&_inqLock);
        dispatch_async(dispatch_get_main_queue(), ^{
            IddDisplayWindow *owner = weakSelf;
            if (owner && owner->_mouseCaptureConnection == connection) [owner releaseMouseCapture];
        });
        close(fd);
        if (!_stop) usleep(100000);
    }
}

#pragma mark - Audio (ch4 -> CoreAudio AudioQueue)

/* PCM jitter buffer (byte ring). The reader thread pushes; the AudioQueue callback pulls.
   Full => drop oldest so latency stays bounded. */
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
        got = MIN(n - n % _pcmFrameBytes, used);
        uint32_t first = MIN(got, _pcmCapacity - _pcmHead);
        memcpy(out, _pcm + _pcmHead, first);
        memcpy(out + first, _pcm, got - first);
        _pcmHead = (_pcmHead + got) % _pcmCapacity;
    }
    if (got < n) memset(out + got, _pcmSilence, n - got);
    pthread_mutex_unlock(&_pcmLock);
}

/* Drain the guest's PCM stream off the ch4 fd into the jitter buffer and play it via an AudioQueue.
   Connect in a loop (like displayLoop): a fresh accept re-sends the AudioHeader. On EOF/error we
   stop the queue and reconnect. The fd is published so teardown can shutdown() the blocking recv. */
- (void)audioLoop {
    while (!_stop) {
        int fd = [_transport connectChannel:ASB_CH_AUDIO timeoutMs:2000];
        if (fd < 0) { if (_stop) break; usleep(200000); continue; }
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
            mic = asb_mic_open(self.vmId, (uintptr_t)fd);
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

/* Build + start the AudioQueue for the guest's PCM format. */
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
    if (AudioQueueNewOutput(&asbd, idd_aq_cb, (__bridge void *)self, NULL, NULL, 0, &_aq) != noErr) { _aq = NULL; return NO; }
    pthread_mutex_lock(&_pcmLock);
    _pcmHead = _pcmTail = 0;
    _pcmFrameBytes = frameBytes;
    _pcmSilence = h->format_tag == 1 && h->bits_per_sample == 8 ? 0x80 : 0;
    uint32_t frames = (uint32_t)MIN((uint64_t)PCM_RING_SZ / frameBytes,
                                   MAX(2ull, (uint64_t)h->sample_rate * 40 / 1000));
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

#pragma mark - Clipboard fd publication (guarded by _inputLock)

- (void)setClipWriterFd:(int)fd {
    pthread_mutex_lock(&_inputLock);
    _clipWriterFd = fd;
    pthread_mutex_unlock(&_inputLock);
}
- (void)setClipReaderFd:(int)fd {
    pthread_mutex_lock(&_inputLock);
    _clipReaderFd = fd;
    pthread_mutex_unlock(&_inputLock);
}

#pragma mark - Clipboard (ch5 Mac->Win writer, ch6 Win->Mac reader)

/* ===== ch5: Mac -> Windows (copy-on-Mac). Watch the local pasteboard changeCount; on change push a
   FORMAT_LIST, then serve DATA_REQ -> DATA_RESP. Mirrors the writer path in src/backend_win/vm_clipboard.c.
   We never echo a change we made ourselves (Win->Mac paste sets _clipSuppress). ===== */
- (void)clipWriterLoop {
    while (!_stop) {
        int fd = [_transport connectChannel:ASB_CH_CLIPBOARD timeoutMs:2000];
        if (fd < 0) { if (_stop) break; usleep(200000); continue; }
        [self setClipWriterFd:fd];

        uint32_t ready = 0;
        if (idd_rd_full(fd, &ready, 4) && ready == CLIP_READY_MAGIC) {
            long last = -1;
            long observed = -1;
            int sync = -1;
            uint64_t generation = atomic_load(&_clipGeneration);
            while (!_stop) {
                BOOL enabled = atomic_load(&_shareClipboard) && atomic_load(&_clipSyncEnabled);
                uint64_t current = atomic_load(&_clipGeneration);
                if (generation != current) { generation = current; last = -1; }
                if (sync != (int)enabled) {
                    ClipHeader se = { CLIP_MAGIC, CLIP_MSG_SYNC_ENABLE, 0, 1 };
                    uint8_t flag = enabled ? 1 : 0;
                    if (!idd_wr_full(fd, &se, sizeof(se)) || !idd_wr_full(fd, &flag, 1)) break;
                    sync = (int)enabled;
                }
                long cc = [[NSPasteboard generalPasteboard] changeCount];
                if (cc != observed) {
                    observed = cc;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        asb_clipboard_temp_changed((uint64_t)NSPasteboard.generalPasteboard.changeCount);
                    });
                }
                if (enabled) {
                    if (cc != last) { last = cc; if (cc != atomic_load(&_clipSuppress)) { if (![self clipSendFormatList:fd]) break; } }
                }
                /* Non-blocking peek for an inbound DATA_REQ: the pump fd has no MSG_PEEK length API,
                   so we poll with a short select and read a header when readable. */
                fd_set rf; FD_ZERO(&rf); FD_SET(fd, &rf);
                struct timeval tv = { 0, 30000 };
                int rs = select(fd + 1, &rf, NULL, NULL, &tv);
                if (rs < 0) break;
                if (rs > 0 && FD_ISSET(fd, &rf)) {
                    ClipHeader h;
                    if (!idd_rd_full(fd, &h, sizeof(h))) break;
                    if (h.magic != CLIP_MAGIC) break;
                    if (h.msg_type == CLIP_MSG_FORMAT_DATA_REQ) {
                        if (!enabled) last = -1;
                        if (![self clipServe:fd format:h.format]) break;
                    }
                }
            }
        }
        [self setClipWriterFd:-1];
        close(fd);
        if (!_stop) usleep(100000);
    }
}

/* Build + send the FORMAT_LIST describing the Mac pasteboard's current contents. */
- (BOOL)clipSendFormatList:(int)fd {
    if (!atomic_load(&_shareClipboard) || !atomic_load(&_clipSyncEnabled)) return YES;
    uint64_t generation = atomic_load(&_clipGeneration);
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    uint8_t buf[256]; uint32_t o = 4, cnt = 0;
    NSArray *types = pb.types;
    BOOL hasFiles = [pb readObjectsForClasses:@[[NSURL class]]
                      options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }].count > 0;
    #define ADD_FMT(fid, nm) do { const char *_n = (nm); uint32_t _nl = _n ? (uint32_t)strlen(_n) : 0; \
        if (o + 8 + _nl <= sizeof(buf)) { *(uint32_t *)(buf + o) = (fid); o += 4; \
            *(uint32_t *)(buf + o) = _nl; o += 4; if (_nl) { memcpy(buf + o, _n, _nl); o += _nl; } cnt++; } } while (0)
    if (hasFiles)                                      ADD_FMT(WF_HDROP, NULL);
    if ([types containsObject:NSPasteboardTypeString]) ADD_FMT(WF_TEXT, NULL);
    if ([types containsObject:NSPasteboardTypeRTF])    ADD_FMT(WF_RTF, "Rich Text Format");
    if ([types containsObject:NSPasteboardTypeHTML])   ADD_FMT(WF_HTML, "HTML Format");
    if ([types containsObject:NSPasteboardTypePNG] || [types containsObject:NSPasteboardTypeTIFF]) ADD_FMT(WF_DIB, NULL);
    #undef ADD_FMT
    if (!atomic_load(&_shareClipboard) || generation != atomic_load(&_clipGeneration)) return YES;
    if (cnt == 0) return YES;
    *(uint32_t *)buf = cnt;
    ClipHeader h = { CLIP_MAGIC, CLIP_MSG_FORMAT_LIST, 0, o };
    if (!idd_wr_full(fd, &h, sizeof(h))) return NO;
    return idd_wr_full(fd, buf, (int)o);
}

/* Serve a single DATA_REQ for `fmt` from the Mac pasteboard, converting to the Windows wire form. */
- (BOOL)clipServe:(int)fd format:(uint32_t)fmt {
    if (!atomic_load(&_shareClipboard) || !atomic_load(&_clipSyncEnabled)) {
        ClipHeader empty = { CLIP_MAGIC, CLIP_MSG_FORMAT_DATA_RESP, fmt, 0 };
        return idd_wr_full(fd, &empty, sizeof(empty));
    }
    uint64_t generation = atomic_load(&_clipGeneration);
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSData *out = nil;
    if (fmt == WF_TEXT) {
        NSString *s = [pb stringForType:NSPasteboardTypeString];
        if (s) { NSMutableData *m = [[s dataUsingEncoding:NSUTF16LittleEndianStringEncoding] mutableCopy];
                 uint16_t z = 0; [m appendBytes:&z length:2]; out = m; }
    } else if (fmt == WF_RTF)  out = [pb dataForType:NSPasteboardTypeRTF];
    else if (fmt == WF_HTML) { NSData *hd = [pb dataForType:NSPasteboardTypeHTML]; if (hd) out = idd_html_to_cfhtml(hd); }
    else if (fmt == WF_DIB)  { NSData *img = [pb dataForType:NSPasteboardTypePNG] ?: [pb dataForType:NSPasteboardTypeTIFF];
                               if (img) out = idd_image_to_dib(img); }
    else if (fmt == WF_HDROP) {
        NSArray<NSURL *> *urls = [pb readObjectsForClasses:@[[NSURL class]]
                                   options:@{ NSPasteboardURLReadingFileURLsOnlyKey: @YES }];
        for (NSURL *u in urls)
            if (![self clipSendFileEntry:fd full:u.path rel:u.path.lastPathComponent generation:generation]) return NO;
        ClipHeader term = { CLIP_MAGIC, CLIP_MSG_FORMAT_DATA_RESP, WF_HDROP, 0 };
        return idd_wr_full(fd, &term, sizeof(term));
    }
    if (!atomic_load(&_shareClipboard) || generation != atomic_load(&_clipGeneration)) return NO;
    if (out.length > 64u * 1024u * 1024u) out = nil;
    ClipHeader h = { CLIP_MAGIC, CLIP_MSG_FORMAT_DATA_RESP, fmt, (uint32_t)out.length };
    if (!idd_wr_full(fd, &h, sizeof(h))) return NO;
    if (out.length) return idd_wr_full(fd, out.bytes, (int)out.length);
    return YES;
}

/* Stream one Mac file/dir entry (and recurse for directories) as CLIP_MSG_FILE_DATA records. */
- (BOOL)clipSendFileEntry:(int)fd full:(NSString *)full rel:(NSString *)rel generation:(uint64_t)generation {
    if (!atomic_load(&_shareClipboard) || generation != atomic_load(&_clipGeneration)) return NO;
    NSFileManager *fm = [NSFileManager defaultManager];
    BOOL isDir = NO;
    if (![fm fileExistsAtPath:full isDirectory:&isDir]) return YES;
    NSData *relU16 = [[rel stringByReplacingOccurrencesOfString:@"/" withString:@"\\"]
                       dataUsingEncoding:NSUTF16LittleEndianStringEncoding];
    ClipFileInfo fi = { (uint32_t)relU16.length, 0, isDir ? 1 : 0 };
    if (isDir) {
        ClipHeader h = { CLIP_MAGIC, CLIP_MSG_FILE_DATA, 0, (uint32_t)(sizeof(fi) + relU16.length) };
        if (!idd_wr_full(fd, &h, sizeof(h)) || !idd_wr_full(fd, &fi, sizeof(fi)) ||
            !idd_wr_full(fd, relU16.bytes, (int)relU16.length)) return NO;
        for (NSString *child in [fm contentsOfDirectoryAtPath:full error:nil])
            if (![self clipSendFileEntry:fd full:[full stringByAppendingPathComponent:child]
                                     rel:[rel stringByAppendingPathComponent:child] generation:generation]) return NO;
    } else {
        int file = open(full.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
        if (file < 0) return NO;
        struct stat st;
        if (fstat(file, &st) || st.st_size < 0) { close(file); return NO; }
        fi.file_size = (uint64_t)st.st_size;
        ClipHeader h = { CLIP_MAGIC, CLIP_MSG_FILE_DATA, 0, (uint32_t)(sizeof(fi) + relU16.length) };
        if (!idd_wr_full(fd, &h, sizeof(h)) || !idd_wr_full(fd, &fi, sizeof(fi)) ||
            !idd_wr_full(fd, relU16.bytes, (int)relU16.length)) { close(file); return NO; }
        uint64_t remaining = fi.file_size;
        uint8_t buffer[65536];
        while (remaining) {
            if (!atomic_load(&_shareClipboard) || generation != atomic_load(&_clipGeneration)) { close(file); return NO; }
            size_t wanted = remaining > sizeof(buffer) ? sizeof(buffer) : (size_t)remaining;
            ssize_t count = read(file, buffer, wanted);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0 || !idd_wr_full(fd, buffer, (int)count)) { close(file); return NO; }
            remaining -= (uint64_t)count;
        }
        close(file);
    }
    return YES;
}

/* ===== ch6: Windows -> Mac (paste-from-Windows). The guest pushes a FORMAT_LIST on each Windows
   copy; we DATA_REQ each format we want and apply it to the Mac pasteboard (on the main thread).
   Mirrors the reader path in src/backend_win/vm_clipboard.c (fetch-and-apply + file receive). ===== */
- (void)clipReaderLoop {
    NSString *parent = geteuid() == 0 ? @"/tmp" : NSTemporaryDirectory();
    asb_clipboard_temp_collect(parent.fileSystemRepresentation);
    while (!_stop) {
        int fd = [_transport connectChannel:ASB_CH_CLIPBOARD_READER timeoutMs:2000];
        if (fd < 0) { if (_stop) break; usleep(200000); continue; }
        [self setClipReaderFd:fd];

        uint32_t ready = 0;
        if (idd_rd_full(fd, &ready, 4) && ready == CLIP_READY_MAGIC) {
            for (;;) {
                if (_stop) break;
                ClipHeader h;
                if (!idd_rd_full(fd, &h, sizeof(h))) break;
                if (h.magic != CLIP_MAGIC) break;
                uint64_t generation = atomic_load(&_clipGeneration);
                if (h.msg_type != CLIP_MSG_FORMAT_LIST) {                  /* drain stray payloads */
                    if (!idd_clip_discard(fd, h.data_size)) break;
                    continue;
                }
                if (h.data_size < 4 || h.data_size > 16384) break;
                uint8_t *buf = malloc(h.data_size ? h.data_size : 1);
                if (!buf || !idd_rd_full(fd, buf, (int)h.data_size)) { free(buf); break; }
                if (!atomic_load(&_shareClipboard) || !atomic_load(&_clipSyncEnabled)) { free(buf); continue; }
                uint32_t textFormat=0, htmlFormat=0, rtfFormat=0, imageFormat=0, fileFormat=0;
                uint32_t cnt = h.data_size >= 4 ? *(uint32_t *)buf : 0, o = 4;
                for (uint32_t i = 0; i < cnt && o + 8 <= h.data_size; i++) {
                    uint32_t fmt = *(uint32_t *)(buf + o); o += 4;
                    uint32_t nl = *(uint32_t *)(buf + o); o += 4;
                    if (nl > h.data_size - o) break;            /* name length must stay within the payload */
                    NSString *name = nl ? [[NSString alloc] initWithBytes:buf + o length:nl encoding:NSASCIIStringEncoding] : nil;
                    o += nl;
                    if (fmt == WF_TEXT) textFormat = fmt;
                    else if (fmt == WF_HDROP) fileFormat = fmt;
                    else if (fmt == WF_DIB || fmt == 17u) imageFormat = fmt;
                    else if ([name isEqualToString:@"HTML Format"]) htmlFormat = fmt;
                    else if ([name isEqualToString:@"Rich Text Format"]) rtfFormat = fmt;
                    else if ([name isEqualToString:@"PNG"] && !imageFormat) imageFormat = fmt;
                }
                free(buf);
                NSMutableDictionary *items = [NSMutableDictionary dictionary];
                NSMutableArray *urls = [NSMutableArray array];
                IddClipboardFiles *files = [IddClipboardFiles new];
                BOOL ok = YES;
                if (fileFormat) ok = ok && [self clipFetch:fd format:fileFormat pbType:nil items:items urls:urls files:files];
                if (textFormat) ok = ok && [self clipFetch:fd format:textFormat pbType:NSPasteboardTypeString items:items urls:urls files:files];
                if (rtfFormat) ok = ok && [self clipFetch:fd format:rtfFormat pbType:NSPasteboardTypeRTF items:items urls:urls files:files];
                if (htmlFormat) ok = ok && [self clipFetch:fd format:htmlFormat pbType:NSPasteboardTypeHTML items:items urls:urls files:files];
                if (imageFormat) ok = ok && [self clipFetch:fd format:imageFormat pbType:NSPasteboardTypePNG items:items urls:urls files:files];
                if (!ok) break;
                if (items.count || urls.count) {
                    NSDictionary *itemsCopy = [items copy];
                    NSArray *urlsCopy = [urls copy];
                    /* async, NOT sync: -teardown runs on the main thread and joins this thread, so a
                       sync hop to main would deadlock if the window closes mid-paste. The block keeps
                       self alive and sets _clipSuppress after the write, which the ch5 writer's
                       changeCount check tolerates (worst case one redundant echo). */
                    dispatch_async(dispatch_get_main_queue(), ^{     /* NSPasteboard writes belong on the main thread */
                        if (self->_stop || !atomic_load(&self->_shareClipboard) || generation != atomic_load(&self->_clipGeneration)) return;
                        NSPasteboard *pb = [NSPasteboard generalPasteboard];
                        asb_clipboard_temp_retire_owner((__bridge const void *)self);
                        [pb clearContents];
                        BOOL filesWritten = urlsCopy.count && [pb writeObjects:urlsCopy];
                        for (NSString *t in itemsCopy) [pb setData:itemsCopy[t] forType:t];
                        self->_clipSuppress = [pb changeCount];      /* don't echo this back over ch5 */
                        asb_clipboard_temp_changed((uint64_t)pb.changeCount);
                        if (filesWritten) {
                            asb_clipboard_temp_publish(files.temp, (__bridge const void *)self, (uint64_t)pb.changeCount);
                            files.temp = NULL;
                        }
                    });
                }
            }
        }
        [self setClipReaderFd:-1];
        close(fd);
        dispatch_async(dispatch_get_main_queue(), ^{
            asb_clipboard_temp_retire_owner((__bridge const void *)self);
        });
        if (!_stop) usleep(100000);
    }
}

/* DATA_REQ one Windows format off ch6 and stash the converted bytes in `items` (or files in `urls`). */
- (BOOL)clipFetch:(int)fd format:(uint32_t)fmt pbType:(NSString *)pbType
            items:(NSMutableDictionary *)items urls:(NSMutableArray *)urls files:(IddClipboardFiles *)files {
    ClipHeader req = { CLIP_MAGIC, CLIP_MSG_FORMAT_DATA_REQ, fmt, 0 };
    if (!idd_wr_full(fd, &req, sizeof(req))) return NO;
    if (fmt == WF_HDROP) return [self clipRecvFiles:fd urls:urls files:files];
    ClipHeader h;
    if (!idd_rd_full(fd, &h, sizeof(h)) || h.magic != CLIP_MAGIC || h.msg_type != CLIP_MSG_FORMAT_DATA_RESP ||
        h.format != fmt || h.data_size > 64u * 1024u * 1024u) return NO;
    uint8_t *data = h.data_size ? malloc(h.data_size) : NULL;
    if (h.data_size && !data) return NO;
    if (h.data_size && !idd_rd_full(fd, data, (int)h.data_size)) { free(data); return NO; }
    NSData *raw = data ? [NSData dataWithBytes:data length:h.data_size] : nil;
    free(data);
    if (!raw.length) return YES;
    if (fmt == WF_TEXT) {
        NSString *s = [[NSString alloc] initWithData:raw encoding:NSUTF16LittleEndianStringEncoding];
        if (!s) return YES;
        NSRange z = [s rangeOfString:@"\0"];
        if (z.location != NSNotFound) s = [s substringToIndex:z.location];
        NSData *u8 = [s dataUsingEncoding:NSUTF8StringEncoding];
        if (u8) items[pbType] = u8;
        return YES;
    }
    NSData *conv = nil;
    if ([pbType isEqualToString:NSPasteboardTypeHTML]) conv = idd_cfhtml_to_html(raw.bytes, (uint32_t)raw.length);
    else if (fmt == WF_DIB || fmt == 17u) conv = idd_dib_to_png(raw.bytes, (uint32_t)raw.length);
    else                    conv = raw;   /* RTF passthrough */
    if (conv.length) items[pbType] = conv;
    return YES;
}

/* Receive a CF_HDROP file set off ch6 into a temp dir and append the top-level NSURLs to `urls`. */
- (BOOL)clipRecvFiles:(int)fd urls:(NSMutableArray *)urls files:(IddClipboardFiles *)files {
    uint64_t generation = atomic_load(&_clipGeneration);
    /* Stage the received files where the PASTING user can read them. When the daemon runs as root (for
       vmnet networking), NSTemporaryDirectory() is root's PRIVATE /var/folders/.../T (mode 700): the file
       transfers fine but the file URL we put on the pasteboard is then unreadable by the logged-in user,
       so paste yields nothing (text works only because it's inline pasteboard bytes, not a file ref). So
       when root, stage under world-traversable /tmp and hand the tree to the console user; otherwise keep
       the per-user temp (already user-owned). */
    uid_t cuid = [VmDir ownerUID]; gid_t cgid = [VmDir ownerGID];
    if (geteuid() == 0 && !cuid && !idd_console_user(&cuid, &cgid)) return NO;
    NSString *base = geteuid() == 0 ? @"/tmp" : NSTemporaryDirectory();
    files.temp = asb_clipboard_temp_create(base.fileSystemRepresentation);
    if (!files.temp) return NO;
    NSString *root = @(asb_clipboard_temp_path(files.temp));
    NSMutableArray *tops = [NSMutableArray array];
    for (;;) {
        if (!atomic_load(&_shareClipboard) || generation != atomic_load(&_clipGeneration)) return NO;
        ClipHeader h;
        if (!idd_rd_full(fd, &h, sizeof(h))) return NO;
        if (h.magic != CLIP_MAGIC) return NO;
        if (h.msg_type == CLIP_MSG_FORMAT_DATA_RESP) {
            if (h.format != WF_HDROP || h.data_size) return NO;
            break;
        }
        if (h.msg_type != CLIP_MSG_FILE_DATA) {
            if (!idd_clip_discard(fd, h.data_size)) return NO;
            continue;
        }
        ClipFileInfo fi;
        if (h.data_size < sizeof(fi)) return NO;
        if (!idd_rd_full(fd, &fi, sizeof(fi))) return NO;
        if (!fi.path_len || fi.path_len != h.data_size - sizeof(fi) || fi.path_len > 65536 ||
            (fi.path_len & 1) || fi.is_directory > 1 || (fi.is_directory && fi.file_size)) return NO;
        uint8_t *pb = malloc(fi.path_len ? fi.path_len : 1);
        if (!pb) return NO;
        if (fi.path_len && !idd_rd_full(fd, pb, (int)fi.path_len)) { free(pb); return NO; }
        NSString *rel = [[NSString alloc] initWithBytes:pb length:fi.path_len encoding:NSUTF16LittleEndianStringEncoding];
        free(pb);
        rel = [rel stringByReplacingOccurrencesOfString:@"\\" withString:@"/"];
        if (!rel || [rel rangeOfString:@"\0"].location != NSNotFound) return NO;
        NSString *full = [root stringByAppendingPathComponent:rel];
        /* Path-traversal guard (the daemon runs as root): reject absolute paths / ".." components
           and require the standardized path to stay under `root`, so a malicious guest cannot
           escape the staging dir and write arbitrary host files. Unsafe entries are skipped, but
           their payload is still drained below so the stream stays aligned. */
        BOOL safe = (rel.length > 0) && ![rel hasPrefix:@"/"];
        if (safe) for (NSString *c in [rel pathComponents]) if ([c isEqualToString:@".."]) { safe = NO; break; }
        if (safe) {
            NSString *rootStd = [root stringByStandardizingPath];
            NSString *fullStd = [full stringByStandardizingPath];
            safe = [fullStd isEqualToString:rootStd] || [fullStd hasPrefix:[rootStd stringByAppendingString:@"/"]];
        }
        NSString *top = [[rel pathComponents] firstObject];
        if (safe && top && ![tops containsObject:top]) [tops addObject:top];
        if (fi.is_directory) {
            if (safe && !asb_clipboard_temp_directory(files.temp, rel.fileSystemRepresentation)) return NO;
        } else {
            FILE *f = NULL;
            if (safe) {
                int file = asb_clipboard_temp_file(files.temp, rel.fileSystemRepresentation);
                if (file < 0) return NO;
                f = fdopen(file, "wb");
                if (!f) { close(file); return NO; }
            }
            uint64_t rem = fi.file_size; uint8_t buf[65536];
            while (rem > 0) {
                if (!atomic_load(&_shareClipboard) || generation != atomic_load(&_clipGeneration)) {
                    if (f) fclose(f);
                    return NO;
                }
                uint32_t chunk = rem > sizeof(buf) ? (uint32_t)sizeof(buf) : (uint32_t)rem;
                if (!idd_rd_full(fd, buf, (int)chunk)) { if (f) fclose(f); return NO; }
                if (f && fwrite(buf, 1, chunk, f) != chunk) { fclose(f); return NO; }
                rem -= chunk;
            }
            if (f && fclose(f)) return NO;
        }
    }
    /* Hand the received tree to the console user so the pasteboard file URL is readable on paste, and
       lock it to that user (0700) so other local users can't read clipboard contents from /tmp. */
    if (!asb_clipboard_temp_set_owner(files.temp, cuid, cgid)) return NO;
    for (NSString *t in tops) [urls addObject:[NSURL fileURLWithPath:[root stringByAppendingPathComponent:t]]];
    return YES;
}

#pragma mark - NSWindowDelegate

- (void)windowWillStartLiveResize:(NSNotification *)notification {
    (void)notification;
    pthread_mutex_lock(&_inputLock);
    _displaySizing = YES;
    memset(&_sizeRequest, 0, sizeof(_sizeRequest));
    memset(&_lastSizeRequest, 0, sizeof(_lastSizeRequest));
    pthread_mutex_unlock(&_inputLock);
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(flushDisplaySize) object:nil];
}

- (void)windowDidEndLiveResize:(NSNotification *)notification {
    (void)notification;
    pthread_mutex_lock(&_inputLock);
    _displaySizing = NO;
    pthread_mutex_unlock(&_inputLock);
    [self flushDisplaySize];
}

- (void)windowDidResize:(NSNotification *)notification {
    (void)notification;
    [self scheduleDisplaySize];
}

- (void)windowDidChangeBackingProperties:(NSNotification *)notification {
    (void)notification;
    [self scheduleDisplaySize];
}

- (void)windowDidChangeScreen:(NSNotification *)notification {
    (void)notification;
    [self scheduleDisplaySize];
}

- (void)windowDidDeminiaturize:(NSNotification *)notification {
    (void)notification;
    [self setClipboardSyncEnabled:NSApp.isActive && self.window.isKeyWindow];
    [self flushDisplaySize];
}

- (void)windowWillEnterFullScreen:(NSNotification *)notification {
    (void)notification;
    _fullscreenSizing = YES;
}

- (void)windowWillExitFullScreen:(NSNotification *)notification {
    (void)notification;
    _fullscreenSizing = YES;
}

- (void)windowDidEnterFullScreen:(NSNotification *)notification {
    (void)notification;
    _fullscreenSizing = NO;
    [self flushDisplaySize];
}

- (void)windowDidExitFullScreen:(NSNotification *)notification {
    (void)notification;
    _fullscreenSizing = NO;
    [self flushDisplaySize];
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    [(AsbViewerWindow *)window fullscreenTransitionFinished];
    _fullscreenSizing = NO;
    [self flushDisplaySize];
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)window {
    [(AsbViewerWindow *)window fullscreenTransitionFinished];
    _fullscreenSizing = NO;
    [self flushDisplaySize];
}

- (void)windowDidBecomeKey:(NSNotification *)notification {
    if (_asbInput && !_gamepads) _gamepads = [[AsbGamepads alloc] initWithInput:_asbInput];
    (void)notification;
    [self setClipboardSyncEnabled:NSApp.isActive && !self.window.isMiniaturized];
    [self updateKeyboardCapture];
    [self updateMouseCapture];
}

- (void)windowDidResignKey:(NSNotification *)notification {
    _gamepads = nil;
    (void)notification;
    [self setClipboardSyncEnabled:NO];
    [self releaseKeyboardCapture];
    [self releaseMouseCapture];
}

- (void)applicationDidBecomeActive:(NSNotification *)notification {
    (void)notification;
    [self setClipboardSyncEnabled:self.window.isKeyWindow && !self.window.isMiniaturized];
    [self updateKeyboardCapture];
    [self updateMouseCapture];
}

- (void)applicationDidResignActive:(NSNotification *)notification {
    (void)notification;
    [self setClipboardSyncEnabled:NO];
    [self releaseKeyboardCapture];
    [self releaseMouseCapture];
}

- (void)menuDidBeginTracking:(NSNotification *)notification {
    (void)notification;
    _trackingMenus++;
    [self releaseKeyboardCapture];
    [self releaseMouseCapture];
}

- (void)menuDidEndTracking:(NSNotification *)notification {
    (void)notification;
    if (_trackingMenus) _trackingMenus--;
    [self updateKeyboardCapture];
    [self updateMouseCapture];
}

- (void)windowWillMiniaturize:(NSNotification *)notification {
    (void)notification;
    [self setClipboardSyncEnabled:NO];
    [self releaseMouseCapture];
}

- (void)windowWillClose:(NSNotification *)notification {
    self.userClosed = YES;   /* mark closed (X button or programmatic) before teardown */
    asb_mac_display_did_close(self.vmId, self);
    asb_events_changed();
    [self teardown];
}

#pragma mark - Teardown

- (void)teardown {
    _gamepads = nil;
    [_agentOverlay invalidate];_agentOverlay=nil;
    if (_stop) return;
    asb_mic_viewer_focus(self.vmId, NO, NO);
    atomic_fetch_add(&_clipGeneration, 1);
    [self setClipboardSyncEnabled:NO];
    [self releaseMouseCapture];
    [self releaseKeyboardCapture];
    if (_eventMonitor) {
        [NSEvent removeMonitor:_eventMonitor];
        _eventMonitor = nil;
    }
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    _trackingMenus = 0;
    _stop = 1;
    [self stopGpuDisplay];
    _fullscreenSizing = NO;
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(flushDisplaySize) object:nil];
    [self.timer invalidate];
    self.timer = nil;
    pthread_mutex_lock(&_inqLock);
    pthread_cond_broadcast(&_inqCond);
    pthread_mutex_unlock(&_inqLock);
    pthread_mutex_lock(&_inputLock);
    int dfd = _displayFd; _displayFd = -1;
    _resizeSupported = NO;
    _refreshSupported = NO;
    _hasDisplayFrame = NO;
    _displaySizing = NO;
    memset(&_sizeRequest, 0, sizeof(_sizeRequest));
    int cwfd = _clipWriterFd; _clipWriterFd = -1;
    int crfd = _clipReaderFd; _clipReaderFd = -1;
    pthread_mutex_unlock(&_inputLock);
    if (dfd >= 0) shutdown(dfd, SHUT_RDWR);
    /* Audio + clipboard threads block in recv on their published fd; shutdown() forces EOF so the
       join below can't hang (same close-hang fix as display). */
    pthread_mutex_lock(&_pcmLock);
    if (_audioFd >= 0) shutdown(_audioFd, SHUT_RDWR);
    pthread_mutex_unlock(&_pcmLock);
    if (cwfd >= 0) shutdown(cwfd, SHUT_RDWR);
    if (crfd >= 0) shutdown(crfd, SHUT_RDWR);
    if (_threadsStarted) {
        pthread_join(_displayThread, NULL);
        pthread_join(_inputThread, NULL);
        pthread_join(_audioThread, NULL);
        pthread_join(_clipWriterThread, NULL);
        pthread_join(_clipReaderThread, NULL);
        _threadsStarted = NO;
    }
    asb_clipboard_temp_retire_owner((__bridge const void *)self);
    pthread_mutex_lock(&_inqLock);
    _inqHead = _inqTail = 0;
    pthread_mutex_unlock(&_inqLock);
    /* The audio thread stops its own AudioQueue on exit, but make sure nothing lingers. */
    if (_aq) { AudioQueueStop(_aq, true); AudioQueueDispose(_aq, true); _aq = NULL; }
}

- (void)dealloc {
    [self teardown];
    asb_mac_input_release(_asbInput);
    for (int i = 0; i < IDD_SURF_COUNT; i++) {
        _surfTex[i] = nil;
        if (_surf[i]) { CFRelease(_surf[i]); _surf[i] = NULL; }
    }
    free(_fb);
    free(_curBlob);
    free(_pcm);
    pthread_mutex_destroy(&_fbLock);
    pthread_mutex_destroy(&_curLock);
    pthread_mutex_destroy(&_inputLock);
    pthread_mutex_destroy(&_pcmLock);
    pthread_mutex_destroy(&_inqLock);
    pthread_cond_destroy(&_inqCond);
}

@end

/* ---- C trampolines for pthread_create (call back into the controller). ---- */
void *idd_display_thread(void *arg)
{
    @autoreleasepool { [(__bridge IddDisplayWindow *)arg displayLoop]; }
    return NULL;
}
void *idd_input_thread(void *arg)
{
    @autoreleasepool { [(__bridge IddDisplayWindow *)arg inputLoop]; }
    return NULL;
}
void *idd_audio_thread(void *arg)
{
    @autoreleasepool { [(__bridge IddDisplayWindow *)arg audioLoop]; }
    return NULL;
}
void *idd_clip_writer_thread(void *arg)
{
    @autoreleasepool { [(__bridge IddDisplayWindow *)arg clipWriterLoop]; }
    return NULL;
}
void *idd_clip_reader_thread(void *arg)
{
    @autoreleasepool { [(__bridge IddDisplayWindow *)arg clipReaderLoop]; }
    return NULL;
}

/* AudioQueue callback: fill the buffer from the owning window's PCM ring, padding silence on underrun. */
static void idd_aq_cb(void *u, AudioQueueRef aq, AudioQueueBufferRef buf)
{
    IddDisplayWindow *o = (__bridge IddDisplayWindow *)u;
    uint32_t cap = buf->mAudioDataByteSize;
    [o pcmPull:(uint8_t *)buf->mAudioData len:cap];
    buf->mAudioDataByteSize = cap;
    AudioQueueEnqueueBuffer(aq, buf, 0, NULL);
}

/* ---- Clipboard format converters (CF_DIB <-> PNG, CF_HTML wrapper, etc.). ---- */
/* Windows CF_HTML <-> bare HTML fragment (NSPasteboardTypeHTML). */
static NSData *idd_cfhtml_to_html(const uint8_t *d, uint32_t n)
{
    NSString *s = [[NSString alloc] initWithBytes:d length:n encoding:NSUTF8StringEncoding];
    if (!s) return nil;
    NSRange sf = [s rangeOfString:@"StartFragment:"], ef = [s rangeOfString:@"EndFragment:"];
    if (sf.location != NSNotFound && ef.location != NSNotFound &&
        sf.location + 24 <= s.length && ef.location + 22 <= s.length) {   /* keep substringWithRange in bounds */
        int so = [[s substringWithRange:NSMakeRange(sf.location + 14, 10)] intValue];
        int eo = [[s substringWithRange:NSMakeRange(ef.location + 12, 10)] intValue];
        if (so >= 0 && eo > so && eo <= (int)n) return [NSData dataWithBytes:d + so length:eo - so];
    }
    return [s dataUsingEncoding:NSUTF8StringEncoding];
}
static NSData *idd_html_to_cfhtml(NSData *frag)
{
    NSString *pre = @"<html><body><!--StartFragment-->", *post = @"<!--EndFragment--></body></html>";
    NSString *hf = @"Version:0.9\r\nStartHTML:%010d\r\nEndHTML:%010d\r\nStartFragment:%010d\r\nEndFragment:%010d\r\n";
    NSUInteger hl = [[NSString stringWithFormat:hf, 0, 0, 0, 0] lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSUInteger pl = [pre lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSUInteger fl = frag.length, ptl = [post lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    NSString *hdr = [NSString stringWithFormat:hf, (int)hl, (int)(hl + pl + fl + ptl), (int)(hl + pl), (int)(hl + pl + fl)];
    NSMutableData *out = [NSMutableData data];
    [out appendData:[hdr dataUsingEncoding:NSUTF8StringEncoding]];
    [out appendData:[pre dataUsingEncoding:NSUTF8StringEncoding]];
    [out appendData:frag];
    [out appendData:[post dataUsingEncoding:NSUTF8StringEncoding]];
    return out;
}
/* CF_DIB (BITMAPINFOHEADER + bits, no file header) <-> PNG. */
static NSData *idd_dib_to_png(const uint8_t *d, uint32_t n)
{
    if (n < 40) return nil;
    uint32_t biSize = *(const uint32_t *)d, bpp = (n >= 16) ? *(const uint16_t *)(d + 14) : 32;
    uint32_t clrUsed = (n >= 36) ? *(const uint32_t *)(d + 32) : 0;
    uint32_t palette = (bpp <= 8) ? (clrUsed ? clrUsed : (1u << bpp)) * 4 : 0;
    uint32_t off = 14 + biSize + palette;
    NSMutableData *bmp = [NSMutableData dataWithCapacity:14 + n];
    uint8_t fh[14] = { 'B', 'M' }; uint32_t fsz = 14 + n;
    memcpy(fh + 2, &fsz, 4); memcpy(fh + 10, &off, 4);
    [bmp appendBytes:fh length:14]; [bmp appendBytes:d length:n];
    NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:bmp];
    return rep ? [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] : nil;
}
static NSData *idd_image_to_dib(NSData *img)
{
    NSBitmapImageRep *rep = [NSBitmapImageRep imageRepWithData:img];
    if (!rep) return nil;
    NSData *bmp = [rep representationUsingType:NSBitmapImageFileTypeBMP properties:@{}];
    return (bmp.length > 14) ? [bmp subdataWithRange:NSMakeRange(14, bmp.length - 14)] : nil;
}

/* Blocking read of exactly len bytes from the transport fd. Returns NO on EOF/error. The fd is the
   blocking AF_UNIX end the pump bridges to the ch2 g2h ring. */
int idd_rd_full(int fd, void *buf, int len)
{
    uint8_t *p = (uint8_t *)buf;
    int got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, (size_t)(len - got), 0);
        if (n <= 0) return 0;   /* EOF or error -> caller reconnects */
        got += (int)n;
    }
    return 1;
}

/* Aspect-preserving fit (letterbox/pillarbox) of a frameW x frameH frame inside a viewW x viewH view:
   scale = min(viewW/frameW, viewH/frameH), centered. Direct port of compute_letterbox in
   src/backend_win/vm_display_idd.c so the Mac SCALES (never stretches) exactly like Windows. Returns the
   destination rect in the view's (y-up) coordinate space; *outScale (optional) receives the uniform
   scale. -drawRect: and -recordMove: BOTH call this, so render and input can never disagree — the same
   coupling Windows gets by sharing compute_letterbox between d3d_render_frame and window_to_vm_coords. */
static CGRect idd_letterbox(double viewW, double viewH, double frameW, double frameH, double *outScale)
{
    if (viewW <= 0 || viewH <= 0 || frameW <= 0 || frameH <= 0) {
        if (outScale) *outScale = 1.0;
        return CGRectZero;
    }
    double sx = viewW / frameW, sy = viewH / frameH;
    double s = sx < sy ? sx : sy;            /* smaller axis wins -> fit inside, not fill */
    double w = frameW * s, h = frameH * s;
    if (outScale) *outScale = s;
    return CGRectMake((viewW - w) * 0.5, (viewH - h) * 0.5, w, h);   /* centered */
}

/* ================================================================================
 * IddDisplayView -- the frame + input NSView.
 * ================================================================================ */
@implementation IddDisplayView

- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { (void)e; return YES; }

/* The frame is rendered by Metal into this view's CAMetalLayer backing layer (see IddDisplayWindow's
   renderMetal); there is no CPU drawRect for the frame. */
- (instancetype)initWithFrame:(NSRect)f
{
    self = [super initWithFrame:f];
    if (self) {
        self.wantsLayer = YES;
        self.layerContentsRedrawPolicy = NSViewLayerContentsRedrawNever;   /* we drive the layer ourselves */
    }
    return self;
}
- (CALayer *)makeBackingLayer
{
    CAMetalLayer *l = [CAMetalLayer layer];
    l.opaque = YES;
    return l;
}
/* Keep the Metal layer's contentsScale in step with the display (retina) so drawableSize == physical px. */
- (void)viewDidChangeBackingProperties
{
    [super viewDidChangeBackingProperties];
    CGFloat s = self.window.backingScaleFactor;
    if (s > 0) self.layer.contentsScale = s;
}
/* Redraw synchronously on every resize step (incl. live resize) so the frame tracks the window size
   instead of CA stretching the last drawable until the drag ends — matching how Windows repaints inside
   its resize loop. renderMetal sees the new bounds, resizes the drawable, and (during live resize)
   presents in-transaction. */
- (void)setFrameSize:(NSSize)newSize
{
    [super setFrameSize:newSize];
    [self.owner renderMetal];
}
- (void)viewDidEndLiveResize
{
    [super viewDidEndLiveResize];
    __weak IddDisplayWindow *owner = self.owner;
    dispatch_async(dispatch_get_main_queue(), ^{ [owner flushDisplaySize]; });
    [self.owner renderMetal];   /* final crisp frame at the settled size */
}

- (void)updateTrackingAreas
{
    if (self.track) [self removeTrackingArea:self.track];
    self.track = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect)
               owner:self userInfo:nil];
    [self addTrackingArea:self.track];
    [super updateTrackingAreas];
}

/* Apply the guest HW cursor as this view's NSCursor when its shape/visibility changes. */
- (void)updateGuestCursor
{
    IddDisplayWindow *o = self.owner;
    if (!o) return;
    uint32_t fbW = [o frameWidth], fbH = [o frameHeight];
    double scale = 1.0;
    if (fbW && fbH) idd_letterbox(self.bounds.size.width, self.bounds.size.height, fbW, fbH, &scale);
    NSCursor *nc = [o currentCursorForScale:scale];
    if (nc) [self.window invalidateCursorRectsForView:self];
}
- (void)resetCursorRects
{
    NSCursor *c = [self.owner appliedCursor];
    if (c) [self addCursorRect:self.bounds cursor:c];
}

/* No -drawRect: the frame is drawn by Metal into the CAMetalLayer (renderMetal). The HW cursor is applied
   as the macOS NSCursor via updateGuestCursor, so the OS renders it at the real pointer position. */

/* ---- mouse ---- */
- (void)recordMove:(NSEvent *)e
{
    IddDisplayWindow *o = self.owner;
    if (!o) return;
    if ([o recordRelativeMove:e]) return;
    [self recordAbsoluteMove:[self convertPoint:e.locationInWindow fromView:nil]];
}
- (void)recordAbsoluteMove:(NSPoint)p {
    IddDisplayWindow *o = self.owner;
    if (!o) return;
    NSRect b = self.bounds;
    if (b.size.width < 1 || b.size.height < 1) return;
    uint32_t gw = [o frameWidth], gh = [o frameHeight];
    if (!gw || !gh) return;
    /* Invert the SAME letterbox the renderer uses (mirrors window_to_vm_coords): map the click into the
       letterboxed rect, not the whole view, so the cursor lands on the correct VM pixel and a click in a
       bar clamps to the frame edge (Windows behavior). */
    CGRect lb = idd_letterbox(b.size.width, b.size.height, gw, gh, NULL);
    if (lb.size.width < 1 || lb.size.height < 1) return;
    double nx = (p.x - lb.origin.x) / lb.size.width;
    double ny = (lb.origin.y + lb.size.height - p.y) / lb.size.height;   /* y-up view -> top-down guest */
    [o recordMoveX:nx y:ny width:gw height:gh];
}
- (void)mouseMoved:(NSEvent *)e        { [self recordMove:e]; }
- (void)mouseDragged:(NSEvent *)e      { [self recordMove:e]; }
- (void)rightMouseDragged:(NSEvent *)e { [self recordMove:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self recordMove:e]; }
- (void)sendMouseButton:(NSEvent *)e down:(BOOL)down
{
    if (e.buttonNumber < 0 || e.buttonNumber > INPUT_BTN_MIDDLE) return;
    [self recordMove:e];
    [self.owner flushMove];
    [self.owner sendInput:INPUT_MOUSE_BUTTON p1:(uint32_t)e.buttonNumber p2:down p3:0];
}
- (void)mouseDown:(NSEvent *)e      { [self sendMouseButton:e down:YES]; }
- (void)mouseUp:(NSEvent *)e        { [self sendMouseButton:e down:NO]; }
- (void)rightMouseDown:(NSEvent *)e { [self sendMouseButton:e down:YES]; }
- (void)rightMouseUp:(NSEvent *)e   { [self sendMouseButton:e down:NO]; }
- (void)otherMouseDown:(NSEvent *)e { [self sendMouseButton:e down:YES]; }
- (void)otherMouseUp:(NSEvent *)e   { [self sendMouseButton:e down:NO]; }
- (void)scrollWheel:(NSEvent *)e
{
    [self recordMove:e];
    [self.owner flushMove];
    double dy = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY : e.scrollingDeltaY * 10.0;
    int32_t delta = (int32_t)(dy * 12.0);
    if (delta != 0) [self.owner sendInput:INPUT_MOUSE_WHEEL p1:(uint32_t)delta p2:0 p3:0];
}

/* ---- keyboard ---- */
- (void)insertText:(id)value
{
    NSString *text = [value isKindOfClass:NSAttributedString.class] ? [value string] : value;
    if (text.length && ![self.owner handleUnicode:text]) NSBeep();
}
- (void)insertText:(id)value replacementRange:(NSRange)range
{
    if (range.location == NSNotFound || !range.length) [self insertText:value];
    else NSBeep();
}
- (void)keyDown:(NSEvent *)e
{
    [self.owner forwardKeyEvent:e];
    /* swallow (no super) to avoid the system beep */
}
- (void)keyUp:(NSEvent *)e
{
    [self.owner forwardKeyEvent:e];
}
- (void)flagsChanged:(NSEvent *)e
{
    [self.owner forwardKeyEvent:e];
}
@end
