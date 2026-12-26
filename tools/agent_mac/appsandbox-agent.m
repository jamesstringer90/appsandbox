/*
 * appsandbox-agent -- Guest-side macOS LaunchDaemon for AppSandbox.
 *
 * Mirrors the Windows agent (tools/agent/agent.c): listens on a
 * virtio-vsock socket for the host to connect, sends "hello" on
 * accept, then periodic "heartbeat" messages every 5s. Processes
 * line-protocol commands with optional sequence tags (SEQ:cmd).
 *
 * Port 1 matches the low 16 bits of the Windows service GUID
 * (a5b0cafe-0001-...) so the "service identity" is symmetric.
 */

#import <Foundation/Foundation.h>
#import <DiskArbitration/DiskArbitration.h>
#import <IOKit/IOKitLib.h>
#import "clipboard_xpc.h"
#include "../../src/core/protocol.h"
#include "asb_agent_build_version.h"
#include "../transport/asb_files.h"
#include "../transport/asb_transport.h"
#include "audio.h"
#include "../transport/asb_files_posix.h"

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pwd.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <signal.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <spawn.h>
#include <crt_externs.h>

#if __has_include(<sys/vsock.h>)
#include <sys/vsock.h>
#else
/* Fallback for older SDKs — shouldn't trigger on macOS 13+. */
#define AF_VSOCK 40
#define VMADDR_CID_ANY ((unsigned int)-1U)
#define VMADDR_CID_HOST 2
struct sockaddr_vm {
    unsigned char   svm_len;
    sa_family_t     svm_family;
    unsigned short  svm_reserved1;
    unsigned int    svm_port;
    unsigned int    svm_cid;
    unsigned char   svm_zero[sizeof(struct sockaddr) -
                             sizeof(unsigned char) -
                             sizeof(sa_family_t) -
                             sizeof(unsigned short) -
                             sizeof(unsigned int) -
                             sizeof(unsigned int)];
};
#endif

#define AGENT_VSOCK_PORT        1
#define SSH_PROXY_VSOCK_PORT    7
#define CLIP_VSOCK_PORT         5
#define HEARTBEAT_INTERVAL_MS   5000
#define RECV_SEND_TIMEOUT_SEC   10
#define SSH_RELAY_BUF           8192
#define LOG_PATH                "/var/log/appsandbox-agent.log"

static int g_listen_sock = -1;
static int g_client_sock = -1;
static volatile sig_atomic_t g_stop = 0;

static int g_ssh_listen_sock = -1;
static pthread_t g_ssh_proxy_thread;
static volatile int g_ssh_proxy_running = 0;

static int g_clip_listen_sock = -1;
static pthread_t g_clip_accept_thread;
static volatile int g_clip_accept_running = 0;

static void agent_log(const char *fmt, ...) {
    FILE *f = fopen(LOG_PATH, "a");
    if (!f) return;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ",
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
            tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* Serializes the two send()s of a line so a background worker's reply (e.g.
 * the async ssh_deploy_key thread) can't interleave its bytes with the accept
 * loop's heartbeats/replies on the shared command socket. g_conn_gen bumps on
 * every command-connection start/end so a worker can tell its connection is
 * gone (and the fd possibly reused by a new client) and skip the stale write. */
static pthread_mutex_t g_send_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        g_conn_gen = 0;

static int send_line(int s, const char *msg) {
    size_t len = strlen(msg);
    pthread_mutex_lock(&g_send_mu);
    ssize_t n = send(s, msg, len, 0);
    if (n > 0) n = send(s, "\n", 1, 0);
    pthread_mutex_unlock(&g_send_mu);
    return (int)n;
}

/* Send a line ONLY if the command connection is still the one identified by
 * `gen` -- a detached worker must not write into a reconnected session that
 * reused the same fd number. */
static int send_line_gen(int s, const char *msg, uint64_t gen) {
    size_t len = strlen(msg);
    ssize_t n = -1;
    pthread_mutex_lock(&g_send_mu);
    if (gen == g_conn_gen) {
        n = send(s, msg, len, 0);
        if (n > 0) n = send(s, "\n", 1, 0);
    }
    pthread_mutex_unlock(&g_send_mu);
    return (int)n;
}

static uint64_t conn_gen_bump(void) {
    uint64_t g;
    pthread_mutex_lock(&g_send_mu);
    g = ++g_conn_gen;
    pthread_mutex_unlock(&g_send_mu);
    return g;
}

static int recv_line(int s, char *buf, int buf_size) {
    int pos = 0;
    while (pos < buf_size - 1) {
        char c;
        ssize_t n = recv(s, &c, 1, 0);
        if (n <= 0) return (int)n;
        if (c == '\n') break;
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    return pos;
}

static void send_reply(int s, const char *tag, const char *msg) {
    if (tag && tag[0]) {
        char buf[512];
        snprintf(buf, sizeof(buf), "%s%s", tag, msg);
        send_line(s, buf);
    } else {
        send_line(s, msg);
    }
}

/* ---- SSH proxy: vsock port 7 → 127.0.0.1:22 ----
 *
 * Mirrors the Windows agent's ssh_proxy_thread (agent.c). A separate
 * vsock listener on port 7 accepts connections from the host-side
 * VmSshProxyMac, then relays bidirectional bytes to the local sshd
 * on 127.0.0.1:22. One relay pthread per connection. */

typedef struct {
    int vsock_fd;
    int tcp_fd;
} SshRelayCtx;

static void *ssh_relay_thread(void *arg) {
    SshRelayCtx *ctx = (SshRelayCtx *)arg;
    char buf[SSH_RELAY_BUF];

    for (;;) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ctx->vsock_fd, &rfds);
        FD_SET(ctx->tcp_fd, &rfds);
        int maxfd = ctx->vsock_fd > ctx->tcp_fd ? ctx->vsock_fd : ctx->tcp_fd;
        struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
        int n = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) continue;

        if (FD_ISSET(ctx->vsock_fd, &rfds)) {
            ssize_t r = recv(ctx->vsock_fd, buf, SSH_RELAY_BUF, 0);
            if (r <= 0) break;
            if (send(ctx->tcp_fd, buf, r, 0) != r) break;
        }
        if (FD_ISSET(ctx->tcp_fd, &rfds)) {
            ssize_t r = recv(ctx->tcp_fd, buf, SSH_RELAY_BUF, 0);
            if (r <= 0) break;
            if (send(ctx->vsock_fd, buf, r, 0) != r) break;
        }
    }

    close(ctx->vsock_fd);
    close(ctx->tcp_fd);
    free(ctx);
    return NULL;
}

static int connect_to_local_sshd(void) {
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port   = htons(22);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        close(s); return -1;
    }
    return s;
}

static void *ssh_proxy_thread_main(void *arg) {
    (void)arg;

    int ls = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (ls < 0) {
        agent_log("SSH proxy: socket(AF_VSOCK) failed: %s", strerror(errno));
        return NULL;
    }
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_len    = sizeof(addr);
    addr.svm_family = AF_VSOCK;
    addr.svm_cid    = VMADDR_CID_ANY;
    addr.svm_port   = SSH_PROXY_VSOCK_PORT;
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        agent_log("SSH proxy: bind failed: %s", strerror(errno));
        close(ls); return NULL;
    }
    if (listen(ls, 4) != 0) {
        agent_log("SSH proxy: listen failed: %s", strerror(errno));
        close(ls); return NULL;
    }
    g_ssh_listen_sock = ls;
    agent_log("SSH proxy: listening on AF_VSOCK port %d", SSH_PROXY_VSOCK_PORT);

    while (g_ssh_proxy_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        int n = select(ls + 1, &rfds, NULL, NULL, &tv);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) continue;

        int vsock_client = accept(ls, NULL, NULL);
        if (vsock_client < 0) continue;

        int tcp_client = connect_to_local_sshd();
        if (tcp_client < 0) {
            agent_log("SSH proxy: connect localhost:22 failed: %s", strerror(errno));
            close(vsock_client);
            continue;
        }

        SshRelayCtx *ctx = malloc(sizeof(SshRelayCtx));
        if (!ctx) {
            close(vsock_client); close(tcp_client); continue;
        }
        ctx->vsock_fd = vsock_client;
        ctx->tcp_fd   = tcp_client;
        pthread_t t;
        if (pthread_create(&t, NULL, ssh_relay_thread, ctx) != 0) {
            agent_log("SSH proxy: pthread_create failed");
            close(vsock_client); close(tcp_client); free(ctx);
            continue;
        }
        pthread_detach(t);  /* relay cleans itself up */
    }

    close(ls);
    g_ssh_listen_sock = -1;
    agent_log("SSH proxy: stopped.");
    return NULL;
}

static void start_ssh_proxy(void) {
    if (g_ssh_proxy_running) return;
    g_ssh_proxy_running = 1;
    if (pthread_create(&g_ssh_proxy_thread, NULL, ssh_proxy_thread_main, NULL) != 0) {
        g_ssh_proxy_running = 0;
        agent_log("SSH proxy: failed to spawn thread");
    }
}

/* ---- Clipboard: vsock :5 → XPC hand-off to the user helper ----
 *
 * We (root) bind vsock :5 because AF_VSOCK bind requires root on Darwin.
 * The helper (appsandbox-clipboard, LaunchAgent in the Aqua session) owns
 * NSPasteboard access. When the helper connects to our Mach service we
 * stash its remote object proxy; each accepted vsock connection is then
 * passed to the helper as an NSFileHandle via -takeHostConnection:. This
 * is the Mac-native equivalent of the Windows SYSTEM-service + user-token
 * split for the :0005 clipboard channel. */

@interface AsbClipboardXPC : NSObject <NSXPCListenerDelegate, AppSandboxClipboardService>
@property (atomic, strong, nullable) id<AppSandboxClipboardCallback> helper;
@end

static NSXPCListener *g_clip_xpc_listener;
static AsbClipboardXPC *g_clip_xpc;

@implementation AsbClipboardXPC

- (BOOL)listener:(NSXPCListener *)listener
        shouldAcceptNewConnection:(NSXPCConnection *)conn {
    conn.exportedInterface = [NSXPCInterface interfaceWithProtocol:
        @protocol(AppSandboxClipboardService)];
    conn.exportedObject = self;
    conn.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:
        @protocol(AppSandboxClipboardCallback)];

    __weak AsbClipboardXPC *ws = self;
    conn.invalidationHandler = ^{
        agent_log("Clipboard XPC: helper disconnected.");
        ws.helper = nil;
    };
    conn.interruptionHandler = ^{
        agent_log("Clipboard XPC: helper interrupted.");
        ws.helper = nil;
    };

    self.helper = [conn remoteObjectProxyWithErrorHandler:^(NSError *err) {
        agent_log("Clipboard XPC: proxy error: %s",
                  err.localizedDescription.UTF8String ?: "(nil)");
    }];
    [conn resume];
    agent_log("Clipboard XPC: helper connected.");
    return YES;
}

- (void)helperReady {
    agent_log("Clipboard XPC: helper reports ready.");
}

@end

static void start_clip_xpc_listener(void) {
    if (g_clip_xpc_listener) return;
    g_clip_xpc = [AsbClipboardXPC new];
    g_clip_xpc_listener = [[NSXPCListener alloc]
        initWithMachServiceName:CLIPBOARD_XPC_MACH_SERVICE];
    g_clip_xpc_listener.delegate = g_clip_xpc;
    [g_clip_xpc_listener resume];
    agent_log("Clipboard XPC: listening on Mach service %s",
              CLIPBOARD_XPC_MACH_SERVICE.UTF8String);
}

static void *clip_accept_thread_main(void *arg) {
    (void)arg;
  @autoreleasepool {
    int ls = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (ls < 0) {
        agent_log("Clipboard: socket(AF_VSOCK) failed: %s", strerror(errno));
        return NULL;
    }
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_len    = sizeof(addr);
    addr.svm_family = AF_VSOCK;
    addr.svm_cid    = VMADDR_CID_ANY;
    addr.svm_port   = CLIP_VSOCK_PORT;
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        agent_log("Clipboard: bind :%u failed: %s",
                  CLIP_VSOCK_PORT, strerror(errno));
        close(ls); return NULL;
    }
    if (listen(ls, 4) != 0) {
        agent_log("Clipboard: listen failed: %s", strerror(errno));
        close(ls); return NULL;
    }
    g_clip_listen_sock = ls;
    agent_log("Clipboard: vsock :%u listening", CLIP_VSOCK_PORT);

    while (g_clip_accept_running) {
      @autoreleasepool {
        fd_set r;
        FD_ZERO(&r); FD_SET(ls, &r);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        int n = select(ls + 1, &r, NULL, NULL, &tv);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) continue;

        int host = accept(ls, NULL, NULL);
        if (host < 0) continue;

        /* Wait briefly for the helper to register over XPC if it hasn't yet. */
        id<AppSandboxClipboardCallback> helper = g_clip_xpc.helper;
        for (int i = 0; i < 50 && !helper && g_clip_accept_running; i++) {
            usleep(100 * 1000);
            helper = g_clip_xpc.helper;
        }
        if (!helper) {
            agent_log("Clipboard: no helper registered, dropping connection");
            close(host);
            continue;
        }

        /* NSFileHandle passes the fd across XPC via xpc_fd_create; the
         * helper ends up with its own kernel-dup. closeOnDealloc closes
         * our copy once the XPC encoding completes. */
        NSFileHandle *fh = [[NSFileHandle alloc]
            initWithFileDescriptor:host closeOnDealloc:YES];
        agent_log("Clipboard: handing fd %d to helper", host);
        [helper takeHostConnection:fh];
      }
    }
    close(ls);
    g_clip_listen_sock = -1;
    agent_log("Clipboard: accept loop stopped.");
  }
    return NULL;
}

static void start_clip_accept(void) {
    if (g_clip_accept_running) return;
    g_clip_accept_running = 1;
    if (pthread_create(&g_clip_accept_thread, NULL,
                       clip_accept_thread_main, NULL) != 0) {
        g_clip_accept_running = 0;
        agent_log("Clipboard: pthread_create failed");
    }
}

/* sshd is flipped on offline by the host-side stage (disabled.plist
 * override), so by the time we handle ssh_enable the daemon is already
 * listening — just start the proxy and answer ready. */
static void handle_ssh_enable(int client, const char *tag) {
    start_ssh_proxy();
    send_reply(client, tag, "ssh_ready");
}

/* Find the primary interactive macOS account (uid >= 501, home under /Users). */
static int find_primary_user(char *home, size_t hsz, uid_t *uid, gid_t *gid) {
    struct passwd *pw;
    int found = 0;
    setpwent();
    while ((pw = getpwent())) {
        if (pw->pw_uid < 501) continue;
        if (!pw->pw_dir || strncmp(pw->pw_dir, "/Users/", 7) != 0) continue;
        snprintf(home, hsz, "%s", pw->pw_dir);
        *uid = pw->pw_uid; *gid = pw->pw_gid; found = 1;
        break;
    }
    endpwent();
    return found;
}

/* ssh_deploy_key: write the AppSandbox public key into the primary user's
 * ~/.ssh/authorized_keys (0700 dir, 0600 file, owned by the user). */
static int deploy_ssh_key(const char *pubkey) {
    char home[256], sshdir[320], authk[400];
    uid_t uid; gid_t gid;
    FILE *f;
    if (!pubkey || !*pubkey) return 0;
    if (!find_primary_user(home, sizeof(home), &uid, &gid)) {
        agent_log("ssh key: no primary /Users user found");
        return 0;
    }
    snprintf(sshdir, sizeof(sshdir), "%s/.ssh", home);
    snprintf(authk, sizeof(authk), "%s/authorized_keys", sshdir);
    mkdir(sshdir, 0700);
    f = fopen(authk, "w");
    if (!f) { agent_log("ssh key: cannot write %s", authk); return 0; }
    fprintf(f, "%s\n", pubkey);
    fclose(f);
    chmod(sshdir, 0700);
    chmod(authk, 0600);
    /* chown is load-bearing: sshd's StrictModes rejects an authorized_keys not
       owned by the user (we run as root, so the files start root-owned). Don't
       short-circuit (both must run) and don't report success on failure. */
    {
        int dir_rc = chown(sshdir, uid, gid);
        int key_rc = chown(authk, uid, gid);
        if (dir_rc != 0 || key_rc != 0) {
            agent_log("ssh key: chown failed (%s) -- key auth would be rejected",
                      strerror(errno));
            return 0;
        }
    }
    agent_log("ssh key: deployed to %s", authk);
    return 1;
}

/* Run deploy_ssh_key OFF the accept loop: on a cold first boot the
 * getpwent/OpenDirectory lookup in find_primary_user can take several seconds,
 * and blocking the single-threaded accept loop that long starves heartbeats
 * and other command replies -- which makes the host's tagged commands time out
 * and tear the connection down. Reply (ssh_key_deployed/ssh_key_failed) is sent
 * from the worker via the send-locked socket. */
typedef struct { int fd; uint64_t gen; char tag[40]; char pubkey[512]; } DeployArgs;

static void *deploy_key_worker(void *arg) {
    DeployArgs *a = (DeployArgs *)arg;
    int ok = deploy_ssh_key(a->pubkey);
    /* Reply via the generation-checked send: if the connection dropped while
       we were working, g_conn_gen has moved on and the write is suppressed
       (so we never inject into a reconnected session that reused the fd). */
    char line[64];
    snprintf(line, sizeof(line), "%s%s", a->tag,
             ok ? "ssh_key_deployed" : "ssh_key_failed");
    send_line_gen(a->fd, line, a->gen);
    free(a);
    return NULL;
}

static void spawn_deploy_key(int client, uint64_t gen, const char *tag, const char *pubkey) {
    DeployArgs *a = calloc(1, sizeof(DeployArgs));
    if (!a) { send_reply(client, tag, "ssh_key_failed"); return; }
    a->fd = client;
    a->gen = gen;
    snprintf(a->tag, sizeof(a->tag), "%s", tag ? tag : "");
    snprintf(a->pubkey, sizeof(a->pubkey), "%s", pubkey);
    pthread_t t;
    if (pthread_create(&t, NULL, deploy_key_worker, a) != 0) {
        /* fall back to inline if the thread won't spawn */
        free(a);
        send_reply(client, tag, deploy_ssh_key(pubkey) ? "ssh_key_deployed" : "ssh_key_failed");
        return;
    }
    pthread_detach(t);
}

typedef struct {
    DASessionRef session;
    DADiskRef drive;
    io_service_t media;
    UsbStorageKey key;
    UsbStorageState result;
    BOOL pending;
} UsbDisk;

#include "../transport/asb_usb_storage.h"

static void usb_disk_close(UsbDisk *disk) {
    if (disk->session) {
        DASessionUnscheduleFromRunLoop(disk->session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        CFRelease(disk->session);
    }
    if (disk->media) IOObjectRelease(disk->media);
    if (disk->drive) CFRelease(disk->drive);
}

static void usb_disk_appeared(DADiskRef drive, void *context) {
    UsbDisk *disk = context;
    io_service_t media = DADiskCopyIOMedia(drive);
    if (!media) return;
    IOOptionBits parents = kIORegistryIterateRecursively | kIORegistryIterateParents;
    NSNumber *vendor = CFBridgingRelease(IORegistryEntrySearchCFProperty(media, kIOServicePlane,
        CFSTR("idVendor"), kCFAllocatorDefault, parents));
    NSNumber *product = CFBridgingRelease(IORegistryEntrySearchCFProperty(media, kIOServicePlane,
        CFSTR("idProduct"), kCFAllocatorDefault, parents));
    if (vendor && product && vendor.unsignedShortValue == disk->key.vendor && product.unsignedShortValue == disk->key.product) {
        NSDictionary *info = CFBridgingRelease(DADiskCopyDescription(drive));
        if (disk->drive || ![info[(__bridge NSString *)kDADiskDescriptionDeviceInternalKey] isEqual:@NO] ||
            ![info[(__bridge NSString *)kDADiskDescriptionMediaEjectableKey] boolValue]) {
            disk->result = USB_STORAGE_MANUAL;
        } else {
            disk->media = media;
            disk->drive = (DADiskRef)CFRetain(drive);
            return;
        }
    }
    IOObjectRelease(media);
}

static void usb_disk_disappeared(DADiskRef drive, void *context) {
    UsbDisk *disk = context;
    if (disk->drive && CFEqual(disk->drive, drive) && disk->result != USB_STORAGE_MANUAL)
        disk->result = USB_STORAGE_EJECTED;
}

static BOOL usb_disk_current(UsbDisk *disk) {
    if (!disk->drive || disk->result || !usb_storage_current(disk->key)) return NO;
    io_service_t media = DADiskCopyIOMedia(disk->drive);
    if (!media) return NO;
    BOOL current = IOObjectIsEqualTo(media, disk->media);
    IOObjectRelease(media);
    return current;
}

static void usb_disk_finished(DADiskRef drive, DADissenterRef error, void *context) {
    UsbDisk *disk = context;
    disk->pending = NO;
    if (!disk->result) disk->result = !error ? USB_STORAGE_EJECTED :
        DADissenterGetStatus(error) == kDAReturnBusy ? USB_STORAGE_BUSY : USB_STORAGE_FAILED;
}

static void usb_disk_unmounted(DADiskRef drive, DADissenterRef error, void *context) {
    UsbDisk *disk = context;
    if (error && DADissenterGetStatus(error) != kDAReturnNotMounted) {
        usb_disk_finished(drive, error, context);
    } else if (usb_disk_current(disk)) {
        DADiskEject(disk->drive, kDADiskEjectOptionDefault, usb_disk_finished, disk);
    } else if (!disk->result) {
        disk->pending = NO;
        disk->result = USB_STORAGE_FAILED;
    }
}

static UsbStorageState usb_disk_check(UsbDisk *disk, UsbStorageKey key, int eject) {
    @autoreleasepool {
        if (!disk->session) {
            disk->key = key;
            disk->session = DASessionCreate(kCFAllocatorDefault);
            if (!disk->session) return USB_STORAGE_MANUAL;
            NSDictionary *match = @{(__bridge NSString *)kDADiskDescriptionMediaWholeKey:@YES,
                                    (__bridge NSString *)kDADiskDescriptionDeviceProtocolKey:@"USB"};
            DARegisterDiskAppearedCallback(disk->session, (__bridge CFDictionaryRef)match, usb_disk_appeared, disk);
            DARegisterDiskDisappearedCallback(disk->session, (__bridge CFDictionaryRef)match, usb_disk_disappeared, disk);
            DASessionScheduleWithRunLoop(disk->session, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        }
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
        if (disk->result) {
            UsbStorageState result = disk->result;
            disk->result = USB_STORAGE_CONNECTED;
            return result;
        }
        if (eject && !disk->pending) {
            if (!usb_disk_current(disk)) return USB_STORAGE_FAILED;
            disk->pending = YES;
            DADiskUnmount(disk->drive, kDADiskUnmountOptionWhole, usb_disk_unmounted, disk);
        }
        return USB_STORAGE_CONNECTED;
    }
}

static void handle_client(int client, BOOL audio) {
    char buf[512];
    uint64_t gen = conn_gen_bump();   /* this connection's identity for deploy workers */

    agent_log("Client connected.");
    g_client_sock = client;

    struct timeval tv = { .tv_sec = RECV_SEND_TIMEOUT_SEC, .tv_usec = 0 };
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (send_line(client, "hello") <= 0 ||
        send_line(client, "agent_version:v" ASB_VERSION_STRING) <= 0 ||
        send_line(client, ASB_FILES_CAPABILITY) <= 0 ||
        send_line(client, USB_EJECT_CAPABILITY) <= 0 ||
        (audio && send_line(client, ASB_AUDIO_CAPABILITY) <= 0) ||
        send_line(client, "disk_resize:supported") <= 0) {
        agent_log("Failed to send handshake.");
        goto done;
    }

    /* Report our non-loopback IPv4 interface addresses so the host knows
     * where to SSH to. The guest gets its IP via DHCP from the host's
     * vmnet daemon; we don't know it until the NIC is up. */
    {
        struct ifaddrs *head = NULL;
        if (getifaddrs(&head) == 0) {
            for (struct ifaddrs *ifa = head; ifa; ifa = ifa->ifa_next) {
                if (!ifa->ifa_addr) continue;
                if (ifa->ifa_addr->sa_family != AF_INET) continue;
                if (ifa->ifa_flags & IFF_LOOPBACK) continue;
                if (!(ifa->ifa_flags & IFF_UP)) continue;
                if (strncmp(ifa->ifa_name, "en", 2) != 0) continue;

                char host[NI_MAXHOST];
                if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in),
                                host, sizeof(host), NULL, 0,
                                NI_NUMERICHOST) == 0) {
                    char line[128];
                    snprintf(line, sizeof(line), "ip:%s:%s",
                             ifa->ifa_name, host);
                    send_line(client, line);
                    agent_log("Reported %s=%s", ifa->ifa_name, host);
                }
            }
            freeifaddrs(head);
        }
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t last_heartbeat_ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    while (!g_stop) {
        char reports[ASB_USB_PORTS][USB_REPORT_SIZE];
        int count;
        int watching = usb_storage_reports(reports, &count);
        for (int i = 0; i < count; ++i)
            if (send_line(client, reports[i]) <= 0) goto done;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(client, &rfds);
        struct timeval to = watching ? (struct timeval){0, 200000} : (struct timeval){1, 0};
        int ret = select(client + 1, &rfds, NULL, NULL, &to);
        if (ret < 0) {
            if (errno == EINTR) continue;
            break;
        }

        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now_ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now_ms - last_heartbeat_ms >= HEARTBEAT_INTERVAL_MS) {
            if (send_line(client, "heartbeat") <= 0) {
                agent_log("Heartbeat send failed, client disconnected.");
                break;
            }
            last_heartbeat_ms = now_ms;
        }

        if (ret == 0) continue;

        int n = recv_line(client, buf, sizeof(buf));
        if (n <= 0) {
            agent_log("Client disconnected.");
            break;
        }

        char tag[32] = {0};
        char *cmd = buf;
        char *colon = strchr(buf, ':');
        if (colon && colon > buf && colon - buf < 16) {
            int is_seq = 1;
            for (char *p = buf; p < colon; p++) {
                if (*p < '0' || *p > '9') { is_seq = 0; break; }
            }
            if (is_seq) {
                int tlen = (int)(colon - buf + 1);
                memcpy(tag, buf, tlen);
                tag[tlen] = '\0';
                cmd = colon + 1;
            }
        }

        if (usb_storage_command(cmd)) continue;
        agent_log("Command: %s", buf);

        if (strcmp(cmd, "ping") == 0) {
            send_reply(client, tag, "ok");
        } else if (strcmp(cmd, "ssh_enable") == 0) {
            handle_ssh_enable(client, tag);
        } else if (strncmp(cmd, "ssh_deploy_key ", 15) == 0) {
            spawn_deploy_key(client, gen, tag, cmd + 15);   /* async; reply when done */
        } else if (strcmp(cmd, "shutdown") == 0) {
            /* Reply first so the host hears "ok" before shutdown kills us.
             * Then fork+exec /sbin/shutdown -h now so it runs independently
             * of this process; we return to the read loop and exit cleanly
             * when SIGTERM arrives from launchd during the shutdown. */
            send_reply(client, tag, "ok");
            agent_log("shutdown requested; spawning /sbin/shutdown -h now");
            pid_t pid = fork();
            if (pid == 0) {
                execl("/sbin/shutdown", "shutdown", "-h", "now", (char *)NULL);
                _exit(127);
            }
        } else if (strcmp(cmd, "mute") == 0 || strcmp(cmd, "unmute") == 0) {
            /* Apple's VZ framework doesn't expose a "viewer attached"
             * signal to the guest, so the host sends us mute/unmute when
             * the VZVirtualMachineView window is shown / hidden. We run
             * the AppleScript volume toggle — reaches the system volume
             * without needing per-app audio control. */
            BOOL muted = (strcmp(cmd, "mute") == 0);
            send_reply(client, tag, "ok");
            agent_log("%s requested; spawning osascript", cmd);
            pid_t pid = fork();
            if (pid == 0) {
                const char *script = muted
                    ? "set volume with output muted"
                    : "set volume without output muted";
                execl("/usr/bin/osascript", "osascript", "-e", script, (char *)NULL);
                _exit(127);
            }
        } else {
            send_reply(client, tag, "error:unknown_command");
        }
    }

done:
    usb_storage_command(USB_WATCH);
    conn_gen_bump();   /* invalidate any in-flight deploy worker before the fd is freed/reused */
    close(client);
    g_client_sock = -1;
}

static int open_listener(unsigned port) {
    int s = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (s < 0) {
        agent_log("socket(AF_VSOCK) failed: %s", strerror(errno));
        return -1;
    }

    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_len = sizeof(addr);
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = VMADDR_CID_ANY;
    addr.svm_port = port;

    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        agent_log("bind failed: %s", strerror(errno));
        close(s);
        return -1;
    }
    if (listen(s, 4) != 0) {
        agent_log("listen failed: %s", strerror(errno));
        close(s);
        return -1;
    }

    agent_log("Listening on AF_VSOCK port %u.", port);
    return s;
}

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
    g_ssh_proxy_running = 0;
    g_clip_accept_running = 0;
    if (g_listen_sock >= 0) {
        shutdown(g_listen_sock, SHUT_RDWR);
        close(g_listen_sock);
        g_listen_sock = -1;
    }
    if (g_ssh_listen_sock >= 0) {
        shutdown(g_ssh_listen_sock, SHUT_RDWR);
        close(g_ssh_listen_sock);
        g_ssh_listen_sock = -1;
    }
    if (g_clip_listen_sock >= 0) {
        shutdown(g_clip_listen_sock, SHUT_RDWR);
        close(g_clip_listen_sock);
        g_clip_listen_sock = -1;
    }
    if (g_client_sock >= 0) {
        shutdown(g_client_sock, SHUT_RDWR);
    }
}

int main(int argc, char *argv[]) {
    if (argc==2 && !strcmp(argv[1],"--file-transfer-service")) {
        char home[ASB_FILES_PATH_MAX];uid_t uid;gid_t gid;
        if (geteuid()!=0 || !find_primary_user(home,sizeof(home),&uid,&gid)) return 1;
        int listener=open_listener(ASB_CH_FILES);
        return listener<0?1:asb_files_posix_run(listener,home,uid,gid);
    }

    struct sigaction sa = {0};
    sa.sa_handler = handle_signal;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    /* Auto-reap the fork+exec children we spawn for mute/unmute and shutdown:
     * Darwin reaps children automatically when SIGCHLD is ignored, and nothing
     * here waits on a child's exit status. */
    signal(SIGCHLD, SIG_IGN);

    agent_log("Service starting (pid %d).", getpid());
    asb_files_posix_start(argv[0]);
    BOOL audio = asb_mac_audio_listen(open_listener(ASB_CH_AUDIO));

    /* Clipboard: we (root) own the vsock bind; the user LaunchAgent
     * receives accepted fds over our XPC Mach service and speaks the
     * pasteboard protocol directly on them. */
    start_clip_xpc_listener();
    start_clip_accept();

    char *grow[] = {"sh", "-c",
        "set -eu; info=$(/usr/sbin/diskutil info -plist /System/Volumes/Data); "
        "container=$(printf '%s' \"$info\" | /usr/bin/plutil -extract APFSContainerReference raw -o - -); "
        "limits=$(/usr/sbin/diskutil apfs resizeContainer \"$container\" limits -plist); "
        "current=$(printf '%s' \"$limits\" | /usr/bin/plutil -extract CurrentSize raw -o - -); "
        "maximum=$(printf '%s' \"$limits\" | /usr/bin/plutil -extract MaximumSize raw -o - -); "
        "if [ \"$((maximum - current))\" -gt 1048576 ]; then "
        "/usr/sbin/diskutil apfs resizeContainer \"$container\" 0; fi", NULL};
    posix_spawnattr_t attr;
    int rc = posix_spawnattr_init(&attr);
    if (rc == 0) {
        posix_spawn_file_actions_t actions;
        rc = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
        if (rc == 0) rc = posix_spawn_file_actions_init(&actions);
        if (rc == 0) {
            pid_t pid;
            rc = posix_spawn_file_actions_addinherit_np(&actions, STDOUT_FILENO);
            if (rc == 0) rc = posix_spawn_file_actions_addinherit_np(&actions, STDERR_FILENO);
            if (rc == 0) rc = posix_spawn(&pid, "/bin/sh", &actions, &attr, grow, *_NSGetEnviron());
            posix_spawn_file_actions_destroy(&actions);
        }
        posix_spawnattr_destroy(&attr);
    }
    if (rc != 0) agent_log("Could not start system volume expansion: %s", strerror(rc));

    while (!g_stop) {
        g_listen_sock = open_listener(AGENT_VSOCK_PORT);
        if (g_listen_sock < 0) {
            sleep(3);
            continue;
        }

        while (!g_stop) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(g_listen_sock, &rfds);
            struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
            int ret = select(g_listen_sock + 1, &rfds, NULL, NULL, &tv);
            if (ret < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (ret == 0) continue;
            int client = accept(g_listen_sock, NULL, NULL);
            if (client < 0) continue;
            handle_client(client, audio);
        }

        if (g_listen_sock >= 0) {
            close(g_listen_sock);
            g_listen_sock = -1;
        }
    }

    asb_files_posix_stop();
    agent_log("Service stopped.");
    return 0;
}
