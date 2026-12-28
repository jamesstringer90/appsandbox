#import "vm_agent_mac.h"
#import "usb_device.h"
#include "agent_version.h"
#include "../core/protocol.h"
#include "../../tools/transport/asb_files.h"
#include "../../tools/agent_mac/audio.h"
#import "asb_ivshmem_transport.h"
#import "vm_plan9_mac.h"

#include <CommonCrypto/CommonDigest.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>
#include <errno.h>

#define RECONNECT_BACKOFF_SEC   3
#define RECV_TIMEOUT_SEC        5

@interface VmAgentMac () {
    int                         _sock;
    unsigned int                _cmdSeq;
    dispatch_queue_t            _queue;
    NSCondition                *_cmdCond;
    NSString                   *_cmdPending;
    NSString                   *_cmdResponse;
    BOOL                        _cmdReady;
    VmPlan9Mac                 *_gpuServer;
}
@property (nonatomic, strong) VZVirtioSocketDevice *socketDevice;
@property (nonatomic, strong) AsbIvshmemTransport *ivshmemTransport;   /* set => Windows/ivshmem path */
@property (nonatomic, copy)   NSString *vmName;
@property (nonatomic, assign) BOOL online;
@property (atomic, assign) NSInteger displayMonitorState;
@property (atomic, assign) NSInteger displayHdrState;
@property (atomic, assign) BOOL sasSupported;
@property (nonatomic, assign) uint64_t lastHeartbeatMs;
@property (nonatomic, assign) BOOL stopRequested;
@property (nonatomic, assign) BOOL running;
@property (nonatomic, assign) BOOL keyDeploySent;   /* once-per-connection guard */
@end

@implementation VmAgentMac

- (instancetype)initWithName:(NSString *)vmName
                socketDevice:(VZVirtioSocketDevice *)device {
    if ((self = [super init])) {
        _vmName = [vmName copy];
        _socketDevice = device;
        _sock = -1;
        _cmdSeq = 0;
        _queue = dispatch_queue_create("com.appsandbox.agent", DISPATCH_QUEUE_SERIAL);
        _cmdCond = [[NSCondition alloc] init];
        _displayMonitorState = -1;
        _displayHdrState = -1;
    }
    return self;
}

- (instancetype)initWithName:(NSString *)vmName
             ivshmemTransport:(AsbIvshmemTransport *)transport {
    if ((self = [super init])) {
        _vmName = [vmName copy];
        _ivshmemTransport = transport;
        _sock = -1;
        _cmdSeq = 0;
        _queue = dispatch_queue_create("com.appsandbox.agent", DISPATCH_QUEUE_SERIAL);
        _cmdCond = [[NSCondition alloc] init];
        _displayMonitorState = -1;
        _displayHdrState = -1;
    }
    return self;
}

- (void)dealloc {
    [self stop];
}

#pragma mark - Lifecycle

- (void)start {
    if (self.running) return;
    self.running = YES;
    self.stopRequested = NO;
    dispatch_async(_queue, ^{ [self runLoop]; });
}

- (void)stop {
    self.stopRequested = YES;
    [self closeSocket];
    [self stopGpuServer];
    [_cmdCond lock];
    _cmdReady = YES;
    [_cmdCond broadcast];
    [_cmdCond unlock];
    if (self.online) {
        [self setOnlineOnMain:NO];
    }
    self.running = NO;
}

- (void)closeSocket {
    int s;
    @synchronized (self) {
        s = _sock;
        _sock = -1;
    }
    if (s >= 0) {
        shutdown(s, SHUT_RDWR);
        close(s);
    }
}

#pragma mark - Main connect/read loop

- (void)runLoop {
    while (!self.stopRequested) {
        int fd = [self connectOnce];
        if (fd < 0) {
            for (int i = 0; i < RECONNECT_BACKOFF_SEC * 10 && !self.stopRequested; i++) {
                usleep(100000);
            }
            continue;
        }

        @synchronized (self) { _sock = fd; }

        struct timeval tv = { .tv_sec = RECV_TIMEOUT_SEC, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        char buf[512], watch[USB_WATCH_SIZE] = {0};
        int n = [self recvLine:fd into:buf size:sizeof(buf)];
        if (n <= 0 || strcmp(buf, "hello") != 0) {
            [self closeSocket];
            continue;
        }

        [self logFmt:@"Agent online for \"%@\".", self.vmName];
        self.lastHeartbeatMs = [self nowMs];
        self.keyDeploySent = NO;   /* re-attempt deploy on each (re)connection until it lands */
        [self setOnlineOnMain:YES];

        /* Request SSH bring-up if configured. Matches Windows vm_agent.c. */
        if (self.sshEnabled) {
            NSString *prefix = [NSString stringWithFormat:@"%u:", ++_cmdSeq];
            NSString *tagged = [NSString stringWithFormat:@"%@ssh_enable", prefix];
            if ([self sendLine:fd string:tagged] > 0) {
                NSString *resp = [self readTaggedResponse:fd prefix:prefix];
                if (resp) {
                    [self processSshStateReply:resp];
                } else {
                    /* Connection dropped while waiting. Let the outer read loop
                     * handle reconnect. */
                    [self closeSocket];
                    [self setOnlineOnMain:NO];
                    continue;
                }
            }
        }

        while (!self.stopRequested) {
            /* Dispatch pending command if any. */
            NSString *cmd = nil;
            [_cmdCond lock];
            if (_cmdPending) {
                cmd = _cmdPending;
                _cmdPending = nil;
            }
            [_cmdCond unlock];

            if (cmd) {
                _cmdSeq++;
                NSString *tagged = [NSString stringWithFormat:@"%u:%@", _cmdSeq, cmd];
                if ([self sendLine:fd string:tagged] <= 0) {
                    [self deliverResponse:nil];
                    break;
                }
                NSString *prefix = [NSString stringWithFormat:@"%u:", _cmdSeq];
                NSString *resp = [self readTaggedResponse:fd prefix:prefix];
                if (!resp) {
                    /* Timed out waiting for THIS command's reply. The guest may
                     * just be briefly busy (its accept loop is single-threaded);
                     * that must NOT tear the whole agent connection down. Hand
                     * the timeout to the waiter but KEEP the connection -- a
                     * genuinely dead socket is caught by the read loop below
                     * (recvLine <= 0 -> break). A late reply arrives harmlessly
                     * as an (ignored) async line. */
                    [self deliverResponse:nil];
                    continue;
                }
                [self deliverResponse:resp];
                continue;
            }

            AsbUsbPort *usb = self.usb;
            if (usb) {
                NSString *storage = [usb storageCommand:watch now:[self nowMs]];
                if (storage && [self sendLine:fd string:storage] <= 0) break;
            }

            /* Wait for next line with short timeout to allow cmd pickup. */
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(fd, &rfds);
            struct timeval to = { .tv_sec = 0, .tv_usec = 200000 };
            int ret = select(fd + 1, &rfds, NULL, NULL, &to);
            if (ret < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ret == 0) continue;

            n = [self recvLine:fd into:buf size:sizeof(buf)];
            if (n <= 0) break;
            [self processAsyncMessage:buf];
        }

        [self logFmt:@"Agent offline for \"%@\".", self.vmName];
        [self closeSocket];
        [self stopGpuServer];
        [self setOnlineOnMain:NO];
        [self deliverResponse:nil];
    }
}

- (int)connectOnce {
    /* Windows/ivshmem guest: claim+arm the ch1 agent slot and get a bridged fd. The connection
     * loop + protocol above the fd are identical to the VZ path. */
    if (self.ivshmemTransport) {
        return [self.ivshmemTransport connectChannel:VM_AGENT_MAC_PORT timeoutMs:10000];
    }
    if (!self.socketDevice) return -1;

    __block int fd = -1;
    __block BOOL claimed = NO;   /* set once the waiter gives up; late handler then owns its dup */
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    /* VZVirtioSocketDevice.connectToPort: must be called on the VM's
     * queue (main queue for us). The completion handler also fires on
     * main. Agent loop runs on a serial queue, so hop to main for the
     * call and block on the semaphore. */
    dispatch_async(dispatch_get_main_queue(), ^{
        [self.socketDevice connectToPort:VM_AGENT_MAC_PORT
                        completionHandler:^(VZVirtioSocketConnection * _Nullable c,
                                            NSError * _Nullable err) {
            /* Dup so the connection object's dealloc doesn't close our fd. */
            int newfd = (c && !err) ? dup(c.fileDescriptor) : -1;
            @synchronized (self) {
                if (claimed) {
                    /* Waiter already timed out and returned; close our dup. */
                    if (newfd >= 0) close(newfd);
                } else {
                    fd = newfd;
                }
            }
            dispatch_semaphore_signal(sem);
        }];
    });

    /* dispatch_semaphore_wait returns 0 when signaled, non-zero on timeout. */
    long timed_out = dispatch_semaphore_wait(sem,
        dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    @synchronized (self) {
        claimed = YES;
        if (timed_out != 0 && fd >= 0) {
            /* Handler raced in just after the timeout; drop the fd it duped. */
            close(fd);
            fd = -1;
        }
    }
    return fd;
}

#pragma mark - Protocol

- (void)stopGpuServer {
    VmPlan9Mac *server;
    @synchronized (self) {
        server = _gpuServer;
        _gpuServer = nil;
    }
    [server stop];
}

- (void)sendGpuShares {
    int fd, original;
    @synchronized (self) {
        original = _sock;
        fd = original >= 0 ? dup(original) : -1;
    }
    if (fd < 0) return;
    @try {
        NSString *directory = self.gpuPayloadDirectory;
        if (!directory.length || !self.ivshmemTransport) {
            [self sendLine:fd string:@"gpu_none"];
            return;
        }

        NSDictionary *shares;
        NSDictionary *expected;
        NSCharacterSet *invalidHash = [[NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"] invertedSet];
        NSMutableArray<NSString *> *descriptors = [NSMutableArray array];
        if (self.linuxGuest) {
            NSString *driver = [directory stringByAppendingPathComponent:@"driver"];
            NSData *manifestData = [NSData dataWithContentsOfFile:[driver stringByAppendingPathComponent:@"source-version.json"]];
            id manifest = manifestData ? [NSJSONSerialization JSONObjectWithData:manifestData options:0 error:nil] : nil;
            NSDictionary *binaries = [manifest isKindOfClass:NSDictionary.class] ? manifest[@"binaries"] : nil;
            NSArray<NSString *> *files = @[@"asb_umd12.so", @"libdxcompiler.so", @"libdxcore.so"];
            NSMutableDictionary *hashes = [NSMutableDictionary dictionary];
            for (NSString *name in files) {
                id hash = [binaries isKindOfClass:NSDictionary.class] ? binaries[name] : nil;
                if (![hash isKindOfClass:NSString.class] || [hash length] != 64 ||
                    [hash rangeOfCharacterFromSet:invalidHash].location != NSNotFound) {
                    [self logFmt:@"[%@] Current Ubuntu GPU payload manifest is missing or invalid.", self.vmName];
                    shutdown(fd, SHUT_RDWR);
                    return;
                }
                hashes[name] = hash;
            }
            unsigned char digest[CC_SHA256_DIGEST_LENGTH];
            CC_SHA256(manifestData.bytes, (CC_LONG)manifestData.length, digest);
            NSMutableString *manifestHash = [NSMutableString string];
            for (unsigned i = 0; i < sizeof(digest); ++i)
                [manifestHash appendFormat:@"%02x", digest[i]];
            hashes[@"source-version.json"] = manifestHash;
            shares = @{@"AppSandbox.Drv.Metal": driver};
            expected = @{@"AppSandbox.Drv.Metal": hashes};
            [descriptors addObject:[NSString stringWithFormat:
                @"AppSandbox.Drv.Metal|/usr/lib/wsl/drivers/asbmetal.inf_arm64_development|%@",
                [[files arrayByAddingObject:@"source-version.json"] componentsJoinedByString:@";"]]];
        } else {
            NSString *driver = [directory stringByAppendingPathComponent:@"gpu"];
            NSString *layers = [directory stringByAppendingPathComponent:@"win-mesa-gl"];
            NSData *manifestData = [NSData dataWithContentsOfFile:[driver stringByAppendingPathComponent:@"sha256.json"]];
            id manifest = manifestData ? [NSJSONSerialization JSONObjectWithData:manifestData options:0 error:nil] : nil;
            NSMutableDictionary *driverHashes = [NSMutableDictionary dictionary];
            NSMutableDictionary *layerHashes = [NSMutableDictionary dictionary];
            NSDictionary *groups = @{@"gpu": driverHashes, @"win-mesa-gl": layerHashes};
            BOOL valid = [manifest isKindOfClass:NSDictionary.class];
            for (id entry in valid ? manifest : @{}) {
                NSArray<NSString *> *parts = [entry isKindOfClass:NSString.class]
                    ? [entry componentsSeparatedByString:@"/"] : nil;
                id hash = manifest[entry];
                NSMutableDictionary *hashes = parts.count == 2 ? groups[parts.firstObject] : nil;
                if (!hashes || !parts.lastObject.length || ![hash isKindOfClass:NSString.class] ||
                    [hash length] != 64 || [hash rangeOfCharacterFromSet:invalidHash].location != NSNotFound) {
                    valid = NO;
                    break;
                }
                hashes[parts.lastObject] = hash;
            }
            NSString *codecHash = driverHashes[@"asb_video_decoder.dll"];
            [driverHashes removeObjectForKey:@"asb_video_decoder.dll"];
            if (!valid || !codecHash || !driverHashes.count || !layerHashes.count) {
                [self logFmt:@"[%@] Current GPU payload manifest is missing or invalid.", self.vmName];
                shutdown(fd, SHUT_RDWR);
                return;
            }
            shares = @{@"AppSandbox.Drv.Metal": driver, @"AppSandbox.GlLayers": layers,
                       @"AppSandbox.VideoCodecs": driver};
            expected = @{@"AppSandbox.Drv.Metal": driverHashes, @"AppSandbox.GlLayers": layerHashes,
                         @"AppSandbox.VideoCodecs": @{@"asb_video_decoder.dll": codecHash}};
            NSArray *driverFiles = [driverHashes.allKeys sortedArrayUsingSelector:@selector(compare:)];
            NSArray *runtimeFiles = [layerHashes.allKeys sortedArrayUsingSelector:@selector(compare:)];

            [descriptors addObject:[NSString stringWithFormat:
                @"AppSandbox.Drv.Metal|C:\\Windows\\System32\\HostDriverStore\\FileRepository\\asbmetal.inf_arm64_development|%@",
                [driverFiles componentsJoinedByString:@";"]]];
            [descriptors addObject:[NSString stringWithFormat:
                @"AppSandbox.GlLayers|C:\\Windows\\AppSandbox\\d3dlayers|%@",
                [runtimeFiles componentsJoinedByString:@";"]]];
            [descriptors addObject:@"AppSandbox.VideoCodecs|C:\\Windows\\AppSandbox\\video|asb_video_decoder.dll"];
        }

        [self stopGpuServer];
        VmPlan9Mac *server = [[VmPlan9Mac alloc] initWithTransport:self.ivshmemTransport shares:shares];
        server.expectedHashes = expected;
        NSError *error = nil;
        if (![server start:&error]) {
            [self logFmt:@"[%@] Cannot share current GPU payload: %@", self.vmName, error.localizedDescription];
            shutdown(fd, SHUT_RDWR);
            return;
        }
        BOOL registered = NO;
        @synchronized (self) {
            if (!self.stopRequested && _sock == original) {
                _gpuServer = server;
                registered = YES;
            }
        }
        if (!registered) {
            [server stop];
            return;
        }
        if ([self sendLine:fd string:[NSString stringWithFormat:@"gpu_query_response:%lu", (unsigned long)descriptors.count]] <= 0) {
            shutdown(fd, SHUT_RDWR);
            return;
        }
        for (NSString *descriptor in descriptors) {
            if ([self sendLine:fd string:descriptor] <= 0) {
                shutdown(fd, SHUT_RDWR);
                return;
            }
        }
        [self logFmt:@"[%@] Shared current GPU driver and runtimes over 9P.", self.vmName];
    } @finally {
        close(fd);
    }
}

- (NSString *)readTaggedResponse:(int)fd prefix:(NSString *)prefix {
    const char *pfx = prefix.UTF8String;
    size_t pfxLen = strlen(pfx);
    char buf[512];
    while (!self.stopRequested) {
        int n = [self recvLine:fd into:buf size:sizeof(buf)];
        if (n <= 0) return nil;
        if (strncmp(buf, pfx, pfxLen) == 0) {
            return [NSString stringWithUTF8String:buf + pfxLen];
        }
        [self processAsyncMessage:buf];
    }
    return nil;
}

- (void)processSshStateReply:(NSString *)reply {
    int state = 0;
    if ([reply isEqualToString:@"ssh_ready"])       state = 2;
    else if ([reply isEqualToString:@"ssh_installing"]) state = 1;
    else if ([reply isEqualToString:@"ssh_failed"])     state = 3;
    else return;

    [self logFmt:@"[%@] SSH: %@", self.vmName, reply];
    VmAgentSshStateChange cb = self.onSshStateChange;
    if (cb) {
        dispatch_async(dispatch_get_main_queue(), ^{ cb(state); });
    }
    /* SSH up -> deploy the AppSandbox key now (fire-and-forget; the guest
     * replies async). Same trigger point as Windows vm_agent.c. */
    if (state == 2) [self sendDeployKeyIfNeeded];
}

/* Fire-and-forget `ssh_deploy_key <line>` on the live socket. The guest's
 * untagged ssh_key_deployed / ssh_key_failed reply is picked up by the async
 * read loop (processAsyncMessage). Once per connection. */
- (void)sendDeployKeyIfNeeded {
    NSString *line = self.deployKeyLine;
    if (!line.length || self.keyDeploySent) return;
    int s;
    @synchronized (self) { s = _sock; }
    if (s < 0) return;
    NSString *cmd = [NSString stringWithFormat:@"ssh_deploy_key %@", line];
    if ([self sendLine:s string:cmd] > 0) {
        self.keyDeploySent = YES;
        [self logFmt:@"[%@] Requested SSH key deploy.", self.vmName];
    }
}

- (void)processAsyncMessage:(const char *)line {
    if (!strcmp(line, USB_EJECT_CAPABILITY)) {
        self.usb.storageOnline = YES;
        return;
    }
    if (!strncmp(line, USB_REPORT, sizeof(USB_REPORT) - 1)) {
        [self.usb storageReport:line];
        return;
    }
    if (strncmp(line, "agent_version:", sizeof("agent_version:") - 1) == 0) {
        uint32_t version = asb_agent_version_parse(line + sizeof("agent_version:") - 1);
        VmAgentVersionChange cb = self.onVersionChange;
        if (version && cb) dispatch_async(dispatch_get_main_queue(), ^{ cb(version); });
        return;
    }
    if (strcmp(line, "gpu_query") == 0) {
        [self sendGpuShares];
        return;
    }
    if (strncmp(line, "gpu_copy_", 9) == 0 || strncmp(line, "gpu_device_", 11) == 0) {
        if (self.linuxGuest && (strncmp(line, "gpu_copy_done:", 14) == 0 ||
                                strncmp(line, "gpu_copy_error:", 15) == 0))
            [self stopGpuServer];
        [self logFmt:@"[%@] %s", self.vmName, line];
        return;
    }
    if (strcmp(line, ASB_AUDIO_CAPABILITY) == 0) {
        dispatch_block_t cb = self.onHalAudio;
        if (cb) dispatch_async(dispatch_get_main_queue(), cb);
        return;
    }
    if (strcmp(line, "disk_resize:supported") == 0) {
        dispatch_block_t cb = self.onDiskResizeSupported;
        if (cb) dispatch_async(dispatch_get_main_queue(), cb);
        return;
    }
    if (strcmp(line, ASB_FILES_CAPABILITY) == 0) {
        dispatch_block_t cb = self.onFileTransferSupported;
        if (cb) dispatch_async(dispatch_get_main_queue(), cb);
        return;
    }
    if (!strncmp(line, "sas:", 4)) {
        self.sasSupported = !strcmp(line + 4, "supported");
        return;
    }
    int hdr;
    if (display_hdr_parse(line, &hdr)) {
        self.displayHdrState = hdr;
        return;
    }
    if (strncmp(line, "display_monitor:", 16) == 0) {
        self.displayMonitorState = !strcmp(line + 16, "enabled") ? 1 :
            !strcmp(line + 16, "disabled") ? 0 : -1;
        return;
    }
    if (strcmp(line, "heartbeat") == 0) {
        self.lastHeartbeatMs = [self nowMs];
        return;
    }
    if (strcmp(line, "os_shutdown") == 0) {
        [self logFmt:@"Guest OS shutting down for \"%@\".", self.vmName];
        return;
    }
    if (strcmp(line, "service_stopping") == 0) {
        [self logFmt:@"Agent service stopping in \"%@\".", self.vmName];
        return;
    }
    if (strncmp(line, "log:", 4) == 0) {
        [self logFmt:@"[%@] %s", self.vmName, line + 4];
        return;
    }
    if (strncmp(line, "ip:", 3) == 0) {
        /* Format: "ip:<iface>:<addr>" — reported by the agent on connect
         * so the user can SSH into the VM without guessing. */
        [self logFmt:@"[%@] IP %s", self.vmName, line + 3];
        return;
    }
    if (strncmp(line, "idd_status:", 11) == 0) {
        /* Windows guest: the VDD driver state, sent right after hello (and on change). Gates
         * display_ready (= running && agentOnline && iddReady), mirroring Windows asb_vm_idd_ready. */
        BOOL ready = (strcmp(line + 11, "ok") == 0);
        [self logFmt:@"[%@] IDD driver: %s", self.vmName, line + 11];
        VmAgentIddStatus cb = self.onIddStatusChange;
        if (cb) dispatch_async(dispatch_get_main_queue(), ^{ cb(ready); });
        return;
    }
    if (strcmp(line, "ssh_ready") == 0 ||
        strcmp(line, "ssh_installing") == 0 ||
        strcmp(line, "ssh_failed") == 0) {
        [self processSshStateReply:[NSString stringWithUTF8String:line]];
        return;
    }
    if (strcmp(line, "ssh_key_deployed") == 0 ||
        strcmp(line, "ssh_key_failed") == 0) {
        BOOL ok = (strcmp(line, "ssh_key_deployed") == 0);
        [self logFmt:@"[%@] SSH key %@.", self.vmName,
            ok ? @"deployed" : @"deploy FAILED"];
        VmAgentKeyDeployed cb = self.onKeyDeployed;
        if (cb) dispatch_async(dispatch_get_main_queue(), ^{ cb(ok); });
        return;
    }
    [self logFmt:@"[%@] (async) %s", self.vmName, line];
}

#pragma mark - Command dispatch

- (NSString *)sendCommand:(NSString *)cmd timeout:(NSTimeInterval)timeoutSec {
    if (!self.online) return nil;

    [_cmdCond lock];
    if (timeoutSec == 0 && _cmdPending) {
        [_cmdCond unlock];
        return nil;
    }
    _cmdPending = [cmd copy];
    _cmdResponse = nil;
    _cmdReady = NO;
    [_cmdCond unlock];
    if (timeoutSec == 0) return @"queued";

    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:timeoutSec];
    NSString *resp = nil;
    [_cmdCond lock];
    while (!_cmdReady) {
        if (![_cmdCond waitUntilDate:deadline]) break;
    }
    resp = _cmdResponse;
    _cmdResponse = nil;
    [_cmdCond unlock];
    return resp;
}

- (void)deliverResponse:(nullable NSString *)resp {
    [_cmdCond lock];
    _cmdResponse = resp;
    _cmdReady = YES;
    [_cmdCond broadcast];
    [_cmdCond unlock];
}

#pragma mark - Line I/O

- (int)sendLine:(int)fd string:(NSString *)s {
    const char *c = s.UTF8String;
    if (!c) return -1;
    for (int part = 0; part < 2; part++) {
        const char *bytes = part ? "\n" : c;
        size_t remaining = part ? 1 : strlen(c);
        while (remaining) {
            ssize_t n = send(fd, bytes, remaining, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return -1;
            bytes += n;
            remaining -= (size_t)n;
        }
    }
    return 1;
}

- (int)recvLine:(int)fd into:(char *)buf size:(int)size {
    int pos = 0;
    while (pos < size - 1) {
        char c;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n <= 0) return (int)n;
        if (c == '\n') break;
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    return pos;
}

#pragma mark - Helpers

- (uint64_t)nowMs {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

- (void)setOnlineOnMain:(BOOL)online {
    if (!online) self.usb.storageOnline = NO;
    if (!online) self.displayMonitorState = -1;
    if (!online) self.displayHdrState = -1;
    if (!online) self.sasSupported = NO;
    if (self.online == online) return;
    self.online = online;
    VmAgentOnlineChange block = self.onOnlineChange;
    if (block) {
        dispatch_async(dispatch_get_main_queue(), ^{ block(online); });
    }
}

- (void)logFmt:(NSString *)fmt, ... {
    va_list ap;
    va_start(ap, fmt);
    NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    VmAgentLog block = self.onLog;
    if (block) {
        dispatch_async(dispatch_get_main_queue(), ^{ block(msg); });
    }
}

@end
