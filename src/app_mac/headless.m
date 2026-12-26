
#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>           /* NSApplication run loop (display windows in a GUI session) */
#import <Virtualization/Virtualization.h>
#include <strings.h>               /* strcasecmp */
#import "asb_core_mac.h"
#import "usb_device.h"
#import "vz_display.h"              /* VzDisplayWindow.userClosed (displayOpen status) */
#import "host_info.h"
#import "vm_dir.h"
#include "headless.h"
#import "AppDelegate.h"
#import "MainWindowController.h"
#import "ui.h"
#include "asb_types.h"
#include "asb_events.h"
#include "api_contract.h"
#include "audio_session.h"
#include "api_operations.h"
#include "mcp_server.h"
#include "headless_vm.h"
#include "../core/file_transfer.h"
#include "input_keys.h"
#include <ImageIO/ImageIO.h>
#include <stdatomic.h>
#include <time.h>
#include <limits.h>

#include <sys/socket.h>
#include <sys/file.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <errno.h>
#include <stdarg.h>

#define ASB_API_VERSION  "v1"
#define BODY_MAX         ASB_API_BODY_MAX
#define REQ_HDR_MAX      16384

/* ---- Logging ---- */

static FILE            *g_log;
static pthread_mutex_t  g_log_mu = PTHREAD_MUTEX_INITIALIZER;

static void hlog(NSString *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    NSDateFormatter *df = [[NSDateFormatter alloc] init];
    df.dateFormat = @"HH:mm:ss.SSS";
    NSString *line = [NSString stringWithFormat:@"%@  %@",
                      [df stringFromDate:[NSDate date]], msg];
    pthread_mutex_lock(&g_log_mu);
    if (g_log) { fprintf(g_log, "%s\n", line.UTF8String); fflush(g_log); }
    fprintf(stderr, "%s\n", line.UTF8String);
    pthread_mutex_unlock(&g_log_mu);
}

/* ---- Paths ---- */

static NSString *support_dir(void) {   /* .../Application Support/AppSandbox */
    return [[VmDir vmsRootDirectory] URLByDeletingLastPathComponent].path;
}

NSString *asb_api_discovery_path(void) {
    return [support_dir() stringByAppendingPathComponent:@"host.json"];
}

static void open_log(void) {
    NSString *path = [support_dir() stringByAppendingPathComponent:@"headless.log"];
    g_log = fopen(path.fileSystemRepresentation, "w");
}

static NSString *product_version(void) {
    /* CFBundleShortVersionString is stamped from Directory.Build.props at build
       time; the fallback is a sentinel so a missing stamp is obvious. */
    NSString *v = [NSBundle mainBundle].infoDictionary[@"CFBundleShortVersionString"];
    return v.length ? v : @"0.0.0";
}

/* ---- Single-instance lock (shared with the GUI, see headless.h) ---- */

int asb_instance_lock_acquire(void) {
    NSString *path = [support_dir() stringByAppendingPathComponent:@"instance.lock"];
    int fd = open(path.fileSystemRepresentation, O_CREAT | O_RDWR, 0644);
    if (fd < 0) return -1;
    /* CLOEXEC so spawned children (QEMU, iso-patch-mac, ssh-keygen, ...) do NOT inherit this fd.
       Otherwise an orphaned child (e.g. a QEMU VM left running after the app quits) keeps the
       open-file-description alive and the flock held -> a relaunch fails "another instance running". */
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) { close(fd); return -1; }
    return fd;   /* held for the process lifetime; OS releases on exit/crash */
}

/* ---- Ownership hand-back (sudo model) ----
 * The daemon runs as root (sudo) but operates on the INVOKING user's
 * AppSandbox tree (vm_dir.m resolves SUDO_USER). Everything root creates
 * there -- vms.cfg, VM dirs/disk images, the downloaded restore image, the
 * ssh keypair, host.json -- must end up owned by the user again, or the GUI
 * and the unprivileged SDK client stop working after the daemon exits. */

static uid_t g_user_uid = 0;
static gid_t g_user_gid = 0;
static dispatch_queue_t g_chown_q;
static int   g_chown_pending = 0;   /* touched only on g_chown_q */
static NSArray<NSString *> *g_chown_disk_paths;  /* snapshot, owned by g_chown_q */

/* Resolve the invoking user's uid/gid from the SAME source vm_dir.m uses to
 * resolve the tree location -- getpwnam(SUDO_USER) -- so the chown target and
 * the directory can never disagree (using $SUDO_UID independently could chown
 * the user's files to a different/zero id). Returns NO if SUDO_USER is set but
 * unresolvable (the daemon must not silently operate on the wrong tree). */
static BOOL resolve_sudo_user(void) {
    const char *u = getenv("SUDO_USER");
    if (getuid() == 0 && u && *u && !getpwnam(u)) return NO;
    g_user_uid = [VmDir ownerUID];
    g_user_gid = [VmDir ownerGID];
    return YES;
}

int asb_host_prepare_user(void) {
    if (geteuid() != 0 || !resolve_sudo_user()) return 0;
    if (!g_chown_q)
        g_chown_q = dispatch_queue_create("com.appsandbox.core.ownership", DISPATCH_QUEUE_SERIAL);
    return 1;
}

static void chown_to_user(NSString *path) {
    if (g_user_uid && path.length)
        chown(path.fileSystemRepresentation, g_user_uid, g_user_gid);
}

/* Read the registry on the main queue; only VM disk paths may change owner. */
static NSArray<NSString *> *vm_disk_ownership_paths(void) {
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    for (int i = 0; i < asb_mac_vm_count(); i++) {
        AsbVmMac *vm = asb_mac_vm_get(i);
        if (!vm || !vm->disk_directory[0]) continue;
        NSString *name = @(vm->name);
        [paths addObject:[VmDir diskDirectoryForVm:name].path];
        [paths addObject:[VmDir diskImageURLFor:name].path];
    }
    return paths;
}

static void fix_tree_ownership_now(NSArray<NSString *> *disk_paths) {
    if (!g_user_uid) return;
    NSTask *t = [[NSTask alloc] init];
    t.launchPath = @"/usr/sbin/chown";
    t.arguments  = @[@"-R",
                     [NSString stringWithFormat:@"%u:%u",
                          (unsigned)g_user_uid, (unsigned)g_user_gid],
                     support_dir()];
    if ([t launchAndReturnError:nil]) [t waitUntilExit];
    for (NSString *path in disk_paths) {
        lchown(path.fileSystemRepresentation, g_user_uid, g_user_gid);
    }
}

/* Debounced (5s) so chatty events coalesce; chown -R is metadata-only and the
 * tree is a few hundred files, so each pass is cheap. The pending flag is read
 * and written only on g_chown_q (serial), so no cross-thread race. */
static void fix_tree_ownership_soon(void) {
    if (!g_user_uid) return;
    NSArray<NSString *> *diskPaths = vm_disk_ownership_paths();
    dispatch_async(g_chown_q, ^{
        g_chown_disk_paths = diskPaths;
        if (g_chown_pending) return;   /* a pass is already scheduled */
        g_chown_pending = 1;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                       g_chown_q, ^{
            g_chown_pending = 0;
            fix_tree_ownership_now(g_chown_disk_paths);
        });
    });
}

/* ---- SSE event broadcast (GET /v1/events) -- mirrors headless.c ---- */

#define EV_CAP 256
static pthread_mutex_t g_ev_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ev_cv = PTHREAD_COND_INITIALIZER;
static char           *g_ev_ring[EV_CAP];
static long             g_ev_seq = 0;
static _Atomic int      g_stop_all = 0;
static _Atomic int      g_server_done = 1;
static pthread_t        g_server_thread;
static BOOL             g_api_started = NO;
static BOOL             g_gui_mode = NO;
static AppDelegate     *g_headless_delegate;
static unsigned         g_api_subscription;
static AsbMcp *g_mcp;
static _Atomic int g_mcp_count;

typedef struct ApiClient { int fd; struct ApiClient *next; } ApiClient;
static ApiClient *g_clients, *g_serving_client;
static pthread_mutex_t g_clients_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_clients_cv = PTHREAD_COND_INITIALIZER;

static void client_close(ApiClient *client) {
    pthread_mutex_lock(&g_clients_mu);
    ApiClient **p = &g_clients;
    while (*p && *p != client) p = &(*p)->next;
    if (*p) *p = client->next;
    close(client->fd);
    free(client);
    pthread_cond_broadcast(&g_clients_cv);
    pthread_mutex_unlock(&g_clients_mu);
}

static void broadcast_event(NSString *json) {
    pthread_mutex_lock(&g_ev_mu);
    free(g_ev_ring[g_ev_seq % EV_CAP]);
    g_ev_ring[g_ev_seq % EV_CAP] = strdup(json.UTF8String);
    g_ev_seq++;
    pthread_cond_broadcast(&g_ev_cv);
    pthread_mutex_unlock(&g_ev_mu);
}

static NSString *json_str(id obj) {
    NSData *d = [NSJSONSerialization dataWithJSONObject:obj options:0 error:nil];
    return d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : @"{}";
}

/* ---- Core event callback ----
 * Fires on the main queue for everything data-bearing. NOTE: AGENT_STATUS's
 * int_value is overloaded (online
 * flag / ssh state / proxy event), so the daemon never interprets it -- GET
 * reads the live core fields instead; SSE forwards the same three event kinds
 * the Windows daemon emits (state/progress/alert). */
static void headless_event_cb(const CoreVmEvent *event, void *context) {
    (void)context;
    if (g_stop_all) return;
    int type = event->type, int_value = event->int_value;
    const char *vm_name = event->vm_name, *str_value = event->str_value;
    NSString *name = vm_name ? @(vm_name) : @"";
    char idText[ASB_TEMPLATE_ID_TEXT_SIZE];
    if (event->is_template) asb_template_id_format(event->vm_id,idText);
    else asb_vm_id_format(event->vm_id, idText);
    switch (type) {
    case CORE_VM_EVENT_STATE_CHANGED:
        hlog(@"[event] state    : %-20s running=%d", vm_name ?: "", int_value);
        broadcast_event(json_str(@{ @"event": event->is_template?@"templateStateChanged":@"vmStateChanged", @"id": @(idText), @"name": name,
                                    @"running": int_value ? @YES : @NO }));
        dispatch_async(dispatch_get_main_queue(), ^{ if (!g_stop_all) fix_tree_ownership_soon(); });
        break;
    case CORE_VM_EVENT_LIST_CHANGED:
    case CORE_VM_EVENT_AGENT_STATUS:
        broadcast_event(@"{\"event\":\"vmListChanged\"}");
        dispatch_async(dispatch_get_main_queue(), ^{ if (!g_stop_all) fix_tree_ownership_soon(); });
        break;
    case CORE_VM_EVENT_PROGRESS:
        hlog(@"[event] progress : %-20s %3d%%", vm_name ?: "", int_value);
        broadcast_event(json_str(@{ @"event": event->is_template?@"templateProgress":@"vmProgress", @"id": @(idText), @"name": name,
                                    @"progress": @(int_value), @"staging": @NO }));
        break;
    case CORE_VM_EVENT_ALERT:
        hlog(@"[event] ALERT    : %s", str_value ?: "");
        broadcast_event(json_str(@{ @"event": @"alert",
                                    @"message": str_value ? @(str_value) : @"" }));
        break;
    case CORE_VM_EVENT_LOG:
        hlog(@"[core] %s", str_value ?: "");
        break;
    case CORE_VM_EVENT_DIAG:
        hlog(@"[diag] %s", str_value ?: "");
        break;
    default:   /* AGENT_STATUS / INSTALL_STATUS / LIST_CHANGED: poll-observable */
        break;
    }
}

/* ---- Token + discovery file ---- */

static char g_token[48];

static void gen_token(void) {
    uint8_t r[20];
    arc4random_buf(r, sizeof(r));
    for (int i = 0; i < 20; i++)
        snprintf(g_token + i * 2, 3, "%02x", r[i]);
    g_token[40] = 0;
}

static void write_discovery(int port) {
    NSDictionary *d = @{
        @"endpoint":   [NSString stringWithFormat:@"http://127.0.0.1:%d", port],
        @"port":       @(port),
        @"token":      @(g_token),
        @"pid":        @(getpid()),
        @"version":    product_version(),
        @"apiVersion": @ASB_API_VERSION,
        @"mcpEndpoint": @(asb_mcp_endpoint(g_mcp)),
        @"mcpTransport": @"streamable-http",
    };
    NSString *path = asb_api_discovery_path();
    [json_str(d) writeToFile:path atomically:YES
                    encoding:NSUTF8StringEncoding error:nil];
    chmod(path.fileSystemRepresentation, 0600);   /* token gate = file perms */
    chown_to_user(path);   /* the unprivileged SDK client must be able to read it */
    hlog(@"discovery file written: %@", path);
}

static void delete_discovery(void) {
    [[NSFileManager defaultManager] removeItemAtPath:asb_api_discovery_path() error:nil];
}

/* ---- Create-input validation ----
 * Mirrors web/app.js validateVmName/validateUsername/validatePassword exactly
 * as they apply on a macOS host. osType may be "macOS" or "Windows" (anything
 * else is rejected; Windows additionally requires an ISO and disallows
 * templates), plus the numeric rules the Windows daemon enforces, so the API
 * rejects exactly what the UI would. Returns an English error (nil = valid). */
static NSString *validate_create_mac(NSString *name, NSString *os,
                                     id user, id password,
                                     int ram_mb, int hdd_gb, int cpu_cores,
                                     int gpu_mode, int net_mode,
                                     NSString *disk_directory,BOOL is_template) {
    BOOL is_mac = [os.lowercaseString isEqualToString:@"macos"];
    BOOL is_win = [os.lowercaseString isEqualToString:@"windows"];
    BOOL is_linux = [os.lowercaseString isEqualToString:@"linux"];
    if (!is_mac && !is_win && !is_linux) return @"Unsupported guest operating system.";

    if (!name.length) return @"VM name is required.";
    if (is_win) {
        if (name.length > 15) return @"VM name cannot exceed 15 characters (NetBIOS limit).";
    } else if (name.length > 63) {
        return is_linux ? @"VM name cannot exceed 63 characters (Ubuntu hostname limit)."
                        : @"VM name cannot exceed 63 characters (macOS LocalHostName limit).";
    }
    BOOL all_digits = YES;
    for (NSUInteger i = 0; i < name.length; i++) {
        unichar ch = [name characterAtIndex:i];
        if (is_linux && ch >= 'A' && ch <= 'Z') return @"Ubuntu hostname must be lowercase.";
        BOOL ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-';
        if (!ok) return @"VM name can only contain letters, digits, and hyphens.";
        if (!(ch >= '0' && ch <= '9')) all_digits = NO;
    }
    if (all_digits) return @"VM name cannot be only digits.";
    if ([name hasPrefix:@"-"] || [name hasSuffix:@"-"])
        return @"VM name cannot start or end with a hyphen.";
    if (asb_mac_vm_find(name.UTF8String))
        return @"A VM with this name already exists.";

    NSString *usernameError = asb_mac_validate_username(os, user, is_template?nil:name);
    if (usernameError) return usernameError;

    NSString *passwordError = asb_mac_validate_password(os, password);
    if (passwordError) return passwordError;

    const char *resource_error=ram_mb?asb_api_validate_ram_mb(ram_mb):NULL;
    if (!resource_error && hdd_gb) resource_error=asb_api_validate_hdd_gb(hdd_gb,is_linux);
    if (resource_error) return @(resource_error);
    if (cpu_cores != 0 && cpu_cores < 1) return @"CPU cores must be at least 1.";
    if (gpu_mode < 0 || gpu_mode > 1)    return @"gpuMode must be 0 (None) or 1 (Default).";
    if (net_mode != 1) return @"networkMode must be 1 (NAT) on macOS; other modes are not implemented.";

    return [VmDir validationErrorForDiskDirectory:disk_directory vmName:name];
}

/* ---- Minimal HTTP plumbing (loopback only, Connection: close) ---- */

typedef struct {
    char method[8];
    char path[1024];
    char auth[128];        /* raw Authorization header value */
    char mcp_session[64],mcp_protocol[32],origin[256];
    char body[BODY_MAX + 1];
} HttpReq;

static int g_listen_fd = -1;

static void send_raw(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

static void send_response(int fd, int status, const char *reason,
                          const char *ctype, NSString *body) {
    const char *b = body.UTF8String ?: "";
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n",
        status, reason, ctype, strlen(b));
    send_raw(fd, hdr, (size_t)n);
    send_raw(fd, b, strlen(b));
}

static void send_json(int fd, int status, const char *reason, NSString *body) {
    send_response(fd, status, reason, "application/json", body);
}

static void send_err(int fd, int status, const char *reason,
                     NSString *code, NSString *msg) {
    char *body=asb_api_error_json(code.UTF8String,msg.UTF8String);
    send_json(fd,status,reason,body?@(body):@"{\"error\":{\"code\":\"operation_failed\",\"message\":\"Operation failed.\"}}");
    free(body);
}

/* 202 action result / error -- the macOS analogue of the Windows send_hr.
   BACKEND_* codes map to the same HTTP statuses the Windows daemon produces:
   success and idempotent no-ops -> 202; unknown VM -> 404; bad input -> 400;
   anything else -> 500 (details arrive via the alert event, as on Windows). */
static void send_rc(int fd, const char *action, NSString *name, AsbVmId vm_id, int rc) {
    char idText[ASB_TEMPLATE_ID_TEXT_SIZE];
    if (strstr(action,"Template")) asb_template_id_format(vm_id,idText);
    else asb_vm_id_format(vm_id, idText);
    if (rc == BACKEND_OK || rc == BACKEND_ERR_ALREADY_RUNNING ||
        rc == BACKEND_ERR_NOT_RUNNING) {
        send_json(fd, 202, "Accepted",
                  json_str(@{ @"ok": @YES, @"accepted": @YES,
                              @"action": @(action), @"id": @(idText), @"name": name }));
    } else {
        int status=rc==BACKEND_ERR_INVALID_ARG?400:rc==BACKEND_ERR_NOT_FOUND?404:
            rc==BACKEND_ERR_NOT_READY?409:rc==BACKEND_ERR_NOT_IMPLEMENTED?501:500;
        NSString *code=status==400?@"invalid_arg":status==404?@"not_found":status==409?@"conflict":status==501?@"not_supported":@"operation_failed";
        NSString *message=status==400?@"Invalid argument.":status==404?@"Resource not found.":status==409?@"Operation conflicts with the resource state.":
            status==501?@"Operation is not supported by this host.":@"Operation failed.";
        send_err(fd,status,"Operation Failed",code,message);
    }
}

static void send_501(int fd, NSString *what) {
    (void)what;
    send_err(fd,501,"Not Implemented",@"not_supported",@"Operation is not supported by this host.");
}

/* Read one request: headers (<=16K) then Content-Length body (<=8K). */
static int read_request(int fd, HttpReq *r) {
    char buf[REQ_HDR_MAX + 1];
    int pos = 0;
    char *hdr_end = NULL;
    memset(r, 0, sizeof(*r));

    while (pos < REQ_HDR_MAX) {
        ssize_t n = recv(fd, buf + pos, (size_t)(REQ_HDR_MAX - pos), 0);
        if (n <= 0) return -1;
        pos += (int)n;
        buf[pos] = 0;
        if ((hdr_end = strstr(buf, "\r\n\r\n")) != NULL) break;
    }
    if (!hdr_end) return -1;
    int body_start = (int)(hdr_end - buf) + 4;

    /* request line */
    if (sscanf(buf, "%7s %1023s", r->method, r->path) != 2) return -1;

    /* headers */
    long content_length = 0;
    int have_length=0;
    for (char *line = strstr(buf, "\r\n"); line && line < hdr_end; ) {
        line += 2;
        char *eol = strstr(line, "\r\n");
        if (!eol) break;
        if (strncasecmp(line, "Content-Length:", 15) == 0) {
            char *end;
            if (have_length++) return -1;
            const char *start=line+15;
            while (start<eol && (*start==' ' || *start=='\t')) ++start;
            if (start==eol || *start<'0' || *start>'9') return -1;
            errno=0;
            content_length=strtol(start,&end,10);
            while (end<eol && (*end==' ' || *end=='\t')) ++end;
            if (errno || end!=eol || content_length>BODY_MAX) return -1;
        }
        else if (strncasecmp(line,"Transfer-Encoding:",18)==0) return -1;
        else if (strncasecmp(line,"Mcp-Session-Id:",15)==0 ||
                 strncasecmp(line,"Mcp-Protocol-Version:",21)==0 ||
                 strncasecmp(line,"Origin:",7)==0) {
            char *target;size_t capacity;const char *value;
            if (!strncasecmp(line,"Mcp-Session-Id:",15)) { target=r->mcp_session;capacity=sizeof(r->mcp_session);value=line+15; }
            else if (!strncasecmp(line,"Mcp-Protocol-Version:",21)) { target=r->mcp_protocol;capacity=sizeof(r->mcp_protocol);value=line+21; }
            else { target=r->origin;capacity=sizeof(r->origin);value=line+7; }
            while (value<eol && (*value==' ' || *value=='\t')) ++value;
            size_t length=(size_t)(eol-value);
            if (target[0] || length>=capacity) return -1;
            memcpy(target,value,length);target[length]=0;
        }
        else if (strncasecmp(line, "Authorization:", 14) == 0) {
            const char *v = line + 14;
            while (*v == ' ') v++;
            size_t len = (size_t)(eol - v);
            if (len >= sizeof(r->auth)) len = sizeof(r->auth) - 1;
            memcpy(r->auth, v, len);
            r->auth[len] = 0;
        }
        line = eol;
    }

    int have = pos - body_start;
    if (have > (int)content_length) have = (int)content_length;
    if (have > 0) memcpy(r->body, buf + body_start, (size_t)have);
    while (have < content_length) {
        ssize_t n = recv(fd, r->body + have, (size_t)(content_length - have), 0);
        if (n <= 0) return -1;
        have += (int)n;
    }
    r->body[have > 0 ? have : 0] = 0;
    if (memchr(r->body,0,(size_t)have)) return -1;
    return 0;
}

static NSDictionary *parse_body(const HttpReq *r) {
    if (!r->body[0]) return asb_api_validate_request(r->method,r->path,L"{}")?@{}:nil;
    NSData *d = [NSData dataWithBytes:r->body length:strlen(r->body)];
    NSString *text=[[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
    if (!text) return nil;
    wchar_t *wide=calloc(text.length+1,sizeof(*wide));
    if (!wide) return nil;
    for (NSUInteger i=0;i<text.length;++i) wide[i]=[text characterAtIndex:i];
    int valid=asb_api_validate_request(r->method,r->path,wide);
    free(wide);
    if (!valid) return nil;
    id obj = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
    return [obj isKindOfClass:[NSDictionary class]] ? obj : nil;
}

static int auth_ok(const HttpReq *r) {
    char expect[64];
    snprintf(expect, sizeof(expect), "Bearer %s", g_token);
    return strcmp(r->auth, expect) == 0;   /* exact, case-sensitive */
}

static uint64_t mcp_event_cursor(void *context)
{
    (void)context;
    pthread_mutex_lock(&g_ev_mu);uint64_t cursor=(uint64_t)g_ev_seq;pthread_mutex_unlock(&g_ev_mu);
    return cursor;
}

static int mcp_read_events(void *context,uint64_t *cursor,unsigned timeout,unsigned limit,char **json)
{
    (void)context;
    size_t capacity=64*8192+512,position=0;char *output=malloc(capacity);
    if (!output) return 500;
    struct timespec deadline;clock_gettime(CLOCK_REALTIME,&deadline);
    deadline.tv_sec+=timeout/1000;deadline.tv_nsec+=(long)(timeout%1000)*1000000;
    if (deadline.tv_nsec>=1000000000) { ++deadline.tv_sec;deadline.tv_nsec-=1000000000; }
    unsigned count=0,dropped=0;
    pthread_mutex_lock(&g_ev_mu);
    while (*cursor==(uint64_t)g_ev_seq && !g_stop_all && timeout)
        if (pthread_cond_timedwait(&g_ev_cv,&g_ev_mu,&deadline)==ETIMEDOUT) break;
    if ((uint64_t)g_ev_seq-*cursor>EV_CAP) {
        dropped=(unsigned)((uint64_t)g_ev_seq-*cursor-EV_CAP);*cursor=(uint64_t)g_ev_seq-EV_CAP;
    }
    position+=(size_t)snprintf(output,capacity,"{\"events\":[");
    while (*cursor<(uint64_t)g_ev_seq && count<limit) {
        const char *event=g_ev_ring[(*cursor)++%EV_CAP];
        if (!event) continue;
        size_t length=strlen(event);
        if (position+length+512>=capacity) { --*cursor;break; }
        if (count++) output[position++]=',';
        memcpy(output+position,event,length);position+=length;
    }
    snprintf(output+position,capacity-position,
        "],\"subscribed\":true,\"connected\":%s,\"streamEnded\":%s,\"streamError\":null,\"droppedEvents\":%u,\"pendingEvents\":%llu}",
        g_stop_all?"false":"true",g_stop_all?"true":"false",dropped,(unsigned long long)((uint64_t)g_ev_seq-*cursor));
    pthread_mutex_unlock(&g_ev_mu);*json=output;return 200;
}

typedef struct { ApiClient *client;HttpReq request; } McpCall;

static void *mcp_thread(void *context)
{
    McpCall *call=context;AsbMcpResponse result;
    pthread_detach(pthread_self());
    asb_mcp_request(g_mcp,call->request.method,call->request.mcp_session,call->request.mcp_protocol,call->request.body,&result);
    const char *body=result.json?result.json:"";char header[512];
    int length=snprintf(header,sizeof(header),
        "HTTP/1.1 %d MCP\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n%s%s%s%s\r\n",
        result.status,strlen(body),result.session[0]?"Mcp-Session-Id: ":"",result.session,result.session[0]?"\r\n":"",
        result.status==405?"Allow: POST, DELETE\r\n":"");
    send_raw(call->client->fd,header,(size_t)length);send_raw(call->client->fd,body,strlen(body));
    free(result.json);client_close(call->client);free(call);--g_mcp_count;
    return NULL;
}

static int mcp_dispatch(int fd,const HttpReq *request)
{
    if (!auth_ok(request)) { send_err(fd,401,"Unauthorized",@"unauthorized",@"A valid API bearer token is required.");return 0; }
    if (!asb_mcp_origin_allowed(g_mcp,request->origin)) { send_err(fd,403,"Forbidden",@"invalid_origin",@"Origin is not allowed.");return 0; }
    if (g_mcp_count>=64) { send_err(fd,503,"Unavailable",@"busy",@"MCP request limit reached.");return 0; }
    McpCall *call=calloc(1,sizeof(*call));pthread_t thread;
    if (!call) { send_err(fd,503,"Unavailable",@"busy",@"MCP worker allocation failed.");return 0; }
    call->client=g_serving_client;call->request=*request;++g_mcp_count;
    if (pthread_create(&thread,NULL,mcp_thread,call)) {
        --g_mcp_count;free(call);send_err(fd,503,"Unavailable",@"thread",@"MCP worker creation failed.");return 0;
    }
    return 2;
}

/* Run a block synchronously on the main queue (where the core lives). */
static void on_main(dispatch_block_t block) {
    if ([NSThread isMainThread]) {
        if (!g_stop_all) block();
        return;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        if (!g_stop_all) block();
        dispatch_semaphore_signal(done);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
}

/* ---- SSE client thread (write-only; never touches the core) ---- */

static void *sse_thread(void *param) {
    ApiClient *client = param;
    int fd = client->fd;
    pthread_detach(pthread_self());

    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    const char *hdr =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n\r\n"
        "retry: 3000\n\n";
    send_raw(fd, hdr, strlen(hdr));

    pthread_mutex_lock(&g_ev_mu);
    long my_seq = g_ev_seq;   /* only stream events from connect onward */
    pthread_mutex_unlock(&g_ev_mu);

    int alive = 1;
    while (alive && !g_stop_all) {
        char *frames[64];
        int nframes = 0;

        pthread_mutex_lock(&g_ev_mu);
        if (my_seq == g_ev_seq && !g_stop_all) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 15;   /* timeout -> heartbeat */
            pthread_cond_timedwait(&g_ev_cv, &g_ev_mu, &ts);
        }
        if (g_ev_seq - my_seq > EV_CAP) my_seq = g_ev_seq - EV_CAP;  /* dropped */
        while (my_seq < g_ev_seq && nframes < 64) {
            char *s = g_ev_ring[my_seq % EV_CAP];
            frames[nframes++] = s ? strdup(s) : NULL;
            my_seq++;
        }
        pthread_mutex_unlock(&g_ev_mu);

        if (nframes == 0) {
            if (send(fd, ": ping\n\n", 8, 0) != 8) alive = 0;   /* heartbeat */
        } else {
            for (int i = 0; i < nframes && alive; i++) {
                if (!frames[i]) continue;
                char frame[2048];
                int n = snprintf(frame, sizeof(frame), "data: %s\n\n", frames[i]);
                if (n > 0 && n < (int)sizeof(frame)) {
                    ssize_t w = send(fd, frame, (size_t)n, 0);
                    if (w != n) alive = 0;
                }
            }
        }
        for (int i = 0; i < nframes; i++) free(frames[i]);
    }
    client_close(client);
    return NULL;
}

/* ---- Clean exit ---- */

static int g_lock_fd = -1;

static void cleanup_and_exit(int code) {
    /* Reachable from the SIGINT/SIGTERM dispatch sources and the /v1/shutdown
       block (all on the main queue). Guard against a second pass (e.g. SIGTERM
       arriving while the first teardown is mid-flight). */
    static int done = 0;
    if (done) return;
    done = 1;
    asb_api_stop();
    hlog(@"stopping: cleaning up (VMs terminate with the application).");
    /* Orderly teardown of agent/proxy/clipboard threads; the VZ VMs themselves
       are in-process and terminate with us -- the daemon owns its VMs. */
    NSArray<NSString *> *diskPaths = vm_disk_ownership_paths();
    asb_mac_cleanup();
    /* Final synchronous hand-back: everything root touched in the user's
       AppSandbox tree is the user's again before we exit. */
    fix_tree_ownership_now(diskPaths);
    hlog(@"cleaned up. exit %d.", code);
    if (g_log) { fclose(g_log); g_log = NULL; }
    if (g_lock_fd >= 0) close(g_lock_fd);
    exit(code);
}

/* ---- Request dispatch. Returns 1 if the daemon should stop. ---- */

static BOOL display_is_open(const AsbVmMac *vm)
{
    return vm && vm->display && !vm->display.userClosed;
}

static NSDictionary *api_vm_snapshot(const AsbVmMac *vm)
{
    NSDictionary *snapshot=asb_mac_vm_snapshot(vm);
    NSArray *fields=[NSJSONSerialization JSONObjectWithData:[@(asb_api_vm_fields_json()) dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
    NSMutableDictionary *result=[NSMutableDictionary dictionary];
    for (NSString *field in fields) result[field]=snapshot[field] ?: @"";
    for (NSString *field in @[@"gpuMemoryMb", @"gpuAcceptedMemoryMb", @"gpuWorkerReady"]) result[field] = snapshot[field];
    if (![result[@"agentVersion"] length]) result[@"agentVersion"] = @"unknown";
    return result;
}

typedef struct { ApiClient *client;_Atomic unsigned *count;AsbMacHeadlessTarget target;char operation[32],body[BODY_MAX+1]; } ServiceCall;
static _Atomic unsigned g_service_count,g_ssh_read_count;

static NSDictionary *input_status_object(const AsbMacHeadlessTarget *target,const AsbMacInputStatus *s)
{
    char identity[ASB_VM_ID_TEXT_SIZE];asb_vm_id_format(target->id,identity);
    __block BOOL open=NO,focused=NO;
    on_main(^{ AsbVmMac *vm=asb_mac_vm_find_by_id(target->id);open=display_is_open(vm);
        focused=open && vm->display.window.isKeyWindow; });
    char array[INPUT_PAD_SLOTS*256];
    if (!asb_api_gamepads_json(&s->gamepads,array,sizeof(array))) return nil;
    NSArray *pads=[NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:array length:strlen(array)] options:0 error:nil];
    if (!pads) return nil;
    NSMutableDictionary *result=[@{@"vmId":@(identity),@"vm":@(target->name),
        @"gamepadVersion":@(s->gamepads.version),@"gamepadError":@(asb_gamepad_error(&s->gamepads)),@"gamepads":pads,
        @"state":(s->flags&ASB_STATUS_AGENT_HAS_CONTROL)?@"agent":(s->flags&ASB_STATUS_USER_PAUSED)?@"user":@"available",
        @"generation":@(s->generation),@"work_id":@(s->work_id),
        @"agent_has_control":@((BOOL)((s->flags&ASB_STATUS_AGENT_HAS_CONTROL)!=0)),
        @"agent_waiting_for_control":@((BOOL)((s->flags&ASB_STATUS_AGENT_WAITING)!=0)),
        @"user_has_control":@((BOOL)((s->flags&ASB_STATUS_USER_HAS_CONTROL)!=0)),
        @"agent_finished":@((BOOL)((s->flags&ASB_STATUS_AGENT_FINISHED)!=0)),
        @"agent_cancelled":@((BOOL)((s->flags&ASB_STATUS_AGENT_CANCELLED)!=0)),@"revoked":@((BOOL)((s->flags&ASB_STATUS_USER_PAUSED)!=0)),
        @"viewer_open":@(open),@"viewer_focused":@(focused),
        @"cursor":s->x==UINT32_MAX || s->y==UINT32_MAX?(id)NSNull.null:@{@"xNormalized":@(s->x),@"yNormalized":@(s->y),@"range":@65535}} mutableCopy];
    if (!(s->flags&ASB_STATUS_AGENT_FINISHED)) {
        result[@"identity"]=@(s->identity);result[@"vendor"]=@(s->vendor);result[@"model"]=@(s->model);result[@"purpose"]=@(s->purpose);
    }
    return result;
}

static NSData *capture_png(AsbScreenshotReply *reply,unsigned char *pixels)
{
    for (uint32_t i=3;i<reply->data_size;i+=4) pixels[i]=255;
    CGColorSpaceRef color=CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef provider=CGDataProviderCreateWithData(NULL,pixels,reply->data_size,NULL);
    CGImageRef image=provider?CGImageCreate(reply->width,reply->height,8,32,reply->stride,color,
        kCGBitmapByteOrder32Little|kCGImageAlphaPremultipliedFirst,provider,NULL,false,kCGRenderingIntentDefault):NULL;
    NSMutableData *data=[NSMutableData data];
    CGImageDestinationRef destination=image?CGImageDestinationCreateWithData((__bridge CFMutableDataRef)data,CFSTR("public.png"),1,NULL):NULL;
    BOOL ok=NO;
    if (destination) { CGImageDestinationAddImage(destination,image,NULL);ok=CGImageDestinationFinalize(destination);CFRelease(destination); }
    if (image) CGImageRelease(image);if (provider) CGDataProviderRelease(provider);CGColorSpaceRelease(color);
    return ok?data:nil;
}

typedef struct { AsbMacInput *session;uint32_t lease,devices; } InputExecution;
static uint32_t input_send_packet(void *context,const InputPacket *packet)
{
    InputExecution *e=context;return asb_mac_input_send(e->session,1,e->lease,packet);
}
static uint32_t input_text_packet(void *context,uint32_t scalar)
{
    InputPacket packets[8];unsigned count=0;uint32_t error=asb_mac_text_packets(scalar,packets,&count);
    for (unsigned i=0;i<count && !error;++i) error=input_send_packet(context,&packets[i]);
    return error;
}
static uint32_t input_barrier(void *context,int pad)
{
    InputExecution *e=context;return asb_mac_input_barrier(e->session,e->lease,pad?e->devices&~ASB_BATCH_DESKTOP:ASB_BATCH_DESKTOP,10000);
}
static void input_sleep(unsigned ms) { usleep(ms*1000); }

static uint32_t execute_input(const AsbMacHeadlessTarget *target,AsbMacInput *session,NSDictionary *body,const AsbMacInputStatus *status)
{
    uint32_t lease=status->generation;
    NSString *source=json_str(body);wchar_t *wide=calloc(source.length+1,sizeof(*wide));
    ApiJsonToken *tokens=calloc(ASB_API_JSON_TOKENS,sizeof(*tokens));ApiJson json;AsbApiInputAction actions[128]={0};int count=0;
    uint32_t error=wide && tokens?0:ASB_MEMORY;
    if (!error) {
        for (NSUInteger i=0;i<source.length;++i) wide[i]=[source characterAtIndex:i];
        if (!api_json_parse(&json,wide,tokens,ASB_API_JSON_TOKENS)) error=ASB_INVALID;
        else error=asb_api_parse_input(&json,actions,&count,
            status->keyboard_version>=INPUT_KEYBOARD_UNICODE_VERSION || !strcasecmp(target->os_type,"Windows"));
    }
    for (int i=0;i<count && !error;++i) {
        if (actions[i].type==INPUT_KEY_PHYSICAL && !strcasecmp(target->os_type,"macOS")) {
            InputPacket packet={INPUT_MAGIC,INPUT_KEY_PHYSICAL,0,(uint32_t)actions[i].scan,
                actions[i].extended?INPUT_KEY_EXTENDED:0};
            if (asb_mac_key_code(&packet)<0) { error=120;break; }
        }
        if (actions[i].type==ASB_API_TEXT) for (const wchar_t *p=actions[i].text;*p && !error;++p) {
            InputPacket packets[8];unsigned n;error=asb_mac_text_packets((uint32_t)*p,packets,&n);
        }
        if (actions[i].type==INPUT_MOUSE_MOVE || actions[i].type==ASB_API_CLICK)
            asb_mac_input_dimensions(target->id,(unsigned)actions[i].width,(unsigned)actions[i].height);
    }
    if (!error) {
        uint32_t devices=asb_api_input_devices(actions,count);
        error=asb_mac_input_begin_batch(session,lease,devices);
        if (!error) {
            InputExecution context={session,lease,devices};AsbApiInputOps ops={input_send_packet,input_text_packet,input_barrier,input_sleep,!strcasecmp(target->os_type,"Linux")};
            error=asb_api_perform_input(actions,count,&context,&ops);asb_mac_input_end_batch(session,devices);
        }
    }
    for (int i=0;i<count;++i) free(actions[i].text);
    free(wide);free(tokens);return error;
}

static int copy_label(NSDictionary *body,NSString *key,char *out,size_t capacity,unsigned limit)
{
    NSString *value=[body[key] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    NSData *scalars=[value dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
    if (!value.length || scalars.length/4>limit) return 0;
    const char *bytes=value.UTF8String;if (!bytes || strlen(bytes)>=capacity) return 0;
    memcpy(out,bytes,strlen(bytes)+1);return 1;
}

static uint32_t service_execute(ServiceCall *call,NSDictionary *body,id *result)
{
    const AsbMacHeadlessTarget *target=&call->target;const char *operation=call->operation;
    if (!strncmp(operation,"file_",5)) return asb_mac_file_execute(target,operation,call->body,target->transfer_id,result);
    char vm[ASB_VM_ID_TEXT_SIZE],ssh[24];asb_vm_id_format(target->id,vm);
    if (!strncmp(operation,"ssh_",4)) {
        uint64_t session=target->ssh_session;uint32_t error=0;
        if (!strcmp(operation,"ssh_open")) {
            NSString *command=body[@"command"] ?: @"";
            if (command.length>16384) return ASB_INVALID;
            error=asb_mac_ssh_open(target,command.UTF8String,[body[@"pty"] boolValue],&session);
        } else if (!strcmp(operation,"ssh_close")) error=asb_mac_ssh_close(target->id,session);
        else if (!strcmp(operation,"ssh_read")) {
            AsbMacSshOutput output;error=asb_mac_ssh_read(target->id,session,body[@"timeoutMs"]?[body[@"timeoutMs"] unsignedIntValue]:1000,&output);
            if (error) return error;
            snprintf(ssh,sizeof(ssh),"ssh-%016llx",(unsigned long long)session);
            *result=@{@"vmId":@(vm),@"sshSessionId":@(ssh),@"running":@((BOOL)(output.running!=0)),@"exitCode":@(output.exit_code),
                @"stdinError":@(output.stdin_error),@"stdoutBase64":[[NSData dataWithBytes:output.stdout_bytes length:output.stdout_size] base64EncodedStringWithOptions:0],
                @"stderrBase64":[[NSData dataWithBytes:output.stderr_bytes length:output.stderr_size] base64EncodedStringWithOptions:0]};
            asb_mac_ssh_output_free(&output);return 0;
        } else if (!strcmp(operation,"ssh_write")) {
            if (body[@"stdin"] && body[@"stdinBase64"]) return ASB_INVALID;
            NSData *bytes=body[@"stdin"]?[body[@"stdin"] dataUsingEncoding:NSUTF8StringEncoding]:
                body[@"stdinBase64"]?[[NSData alloc] initWithBase64EncodedString:body[@"stdinBase64"] options:0]:[NSData data];
            if (!bytes || bytes.length>65536) return ASB_INVALID;
            error=asb_mac_ssh_write(target->id,session,bytes.bytes,bytes.length,[body[@"closeStdin"] boolValue]);
            if (error) return error;
            snprintf(ssh,sizeof(ssh),"ssh-%016llx",(unsigned long long)session);
            *result=@{@"vmId":@(vm),@"sshSessionId":@(ssh),@"queuedBytes":@(bytes.length),@"stdinClosing":@([body[@"closeStdin"] boolValue])};return 0;
        } else return ASB_INVALID;
        if (error) return error;
        snprintf(ssh,sizeof(ssh),"ssh-%016llx",(unsigned long long)session);
        *result=@{@"vmId":@(vm),@"sshSessionId":@(ssh),@"closed":@((BOOL)!strcmp(operation,"ssh_close"))};return 0;
    }
    if (!strncmp(operation,"usb_",4)) {
        __block AsbUsbPort *port=nil;
        __block BOOL active=NO;
        on_main(^{
            AsbVmMac *machine=asb_mac_vm_find_by_id(target->id);
            active=machine && machine->running && !machine->shutting_down && machine->run_id==target->run_id;
            if (active) port=asb_mac_vm_usb(target->id);
        });
        if (!active) return ASB_USB_SESSION_ENDED;
        if (strcmp(operation,"usb_status")) {
            if (!port) return ASB_NOT_IMPLEMENTED;
            BOOL attach=!strcmp(operation,"usb_connect");
            uint32_t error=[port setDevice:body[@"deviceId"] connected:attach force:[body[@"force"] boolValue]];
            if (error==ASB_BUSY || error==ASB_NOT_READY) return ASB_USB_NOT_READY;
            if (error) return error;
            on_main(^{ active=asb_mac_vm_usb(target->id)==port; });
            if (!active) return ASB_USB_SESSION_ENDED;
        }
        *result=port.status ?: @{@"supported":@NO,@"capacity":@0,@"connected":@[],@"available":@[]};
        return 0;
    }
    if (!strncmp(operation,"microphone_",11)) {
        if (!strcasecmp(target->os_type,"macOS") && strcmp(operation,"microphone_status") &&
            !asb_mic_status(target->id).supported) return ASB_NOT_IMPLEMENTED;
        unsigned error=0;
        if (!strcmp(operation,"microphone_cancel")) {
            error=asb_mic_cancel(target->id);
        } else if (!strcmp(operation,"microphone_inject")) {
            NSData *pcm=[[NSData alloc] initWithBase64EncodedString:body[@"pcmBase64"] options:0];
            error=asb_mic_inject(target->id,pcm.bytes,(unsigned)pcm.length,[body[@"offsetFrames"] unsignedIntValue],
                                 [body[@"final"] ?: @YES boolValue]);
        }
        if (error) return error;
        char *json=asb_mic_status_json(target->id);
        if (!json) return ASB_MEMORY;
        *result=[NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:json length:strlen(json) freeWhenDone:YES] options:0 error:nil];
        return *result ? 0 : ASB_INVALID;
    }
    if (!strcmp(operation,"screenshot")) {
        unsigned char *pixels=NULL;AsbScreenshotReply reply;uint64_t start=asb_mac_milliseconds();
        uint32_t error=asb_mac_capture(target,body[@"timeoutMs"]?[body[@"timeoutMs"] unsignedIntValue]:5000,&reply,&pixels);
        if (!error) {
            NSData *png=capture_png(&reply,pixels);
            const AsbApiGuestOs *guest=asb_api_guest_os_utf8(target->os_type);
            NSString *os_type=guest?[[NSString alloc] initWithBytes:guest->id length:wcslen(guest->id)*sizeof(wchar_t) encoding:NSUTF32LittleEndianStringEncoding]:@(target->os_type);
            NSString *os_name=guest?[[NSString alloc] initWithBytes:guest->name length:wcslen(guest->name)*sizeof(wchar_t) encoding:NSUTF32LittleEndianStringEncoding]:@(target->os_type);
            if (!png) error=ASB_DATA;
            else *result=@{@"metadata":@{@"vmId":@(vm),@"vm":@(target->name),@"osType":os_type,@"osName":os_name,
                @"width":@(reply.width),@"height":@(reply.height),@"stride":@(reply.stride),@"frameSeq":@(reply.frame_seq),
                @"gpuSharingActive":@((BOOL)((reply.flags&ASB_SCREENSHOT_GPU_SHARED)!=0)),@"elapsedMs":@(asb_mac_milliseconds()-start)},
                @"image":@{@"mimeType":@"image/png",@"data":[png base64EncodedStringWithOptions:0]}};
        }
        free(pixels);return error;
    }
    AsbMacInput *session=asb_mac_input_session(target);if (!session) return ASB_MEMORY;
    AsbMacInputStatus status;uint32_t error=0;
    if (!strcmp(operation,"request_control")) {
        AsbMacInputStatus labels={0};
        if (!copy_label(body,@"identity",labels.identity,sizeof(labels.identity),80) ||
            !copy_label(body,@"vendor",labels.vendor,sizeof(labels.vendor),80) ||
            !copy_label(body,@"model",labels.model,sizeof(labels.model),80) ||
            !copy_label(body,@"purpose",labels.purpose,sizeof(labels.purpose),300)) error=ASB_INVALID;
        else {
            BOOL native=!strcasecmp(target->os_type,"macOS");
            asb_mac_input_status(session,&status);
            BOOL transfer=!(status.flags&(ASB_STATUS_AGENT_HAS_CONTROL|ASB_STATUS_USER_PAUSED|ASB_STATUS_AGENT_CANCELLED));
            __block VzDisplayWindow *display=nil;
            if (native) on_main(^{
                AsbVmMac *vm=asb_mac_vm_find_by_id(target->id);
                if (display_is_open(vm) && vm->run_id==target->run_id && vm->display.window.visible) {
                    display=vm->display;if (transfer) [display prepareForAgentInput];
                }
            });
            error=asb_mac_input_claim(session,&labels);
            if (display && transfer) on_main(^{ [display finishPreparingForAgentInput]; });
        }
    } else if (!strcmp(operation,"finish")) error=asb_mac_input_control(session,ASB_INPUT_AGENT_END,0);
    else if (!strcmp(operation,"input")) {
        asb_mac_input_status(session,&status);
        error=status.flags&ASB_STATUS_AGENT_CANCELLED?ASB_CANCELLED:
            !(status.flags&ASB_STATUS_AGENT_HAS_CONTROL)?ASB_DENIED:execute_input(target,session,body,&status);
    } else if (!strcmp(operation,"wait_control")) {
        uint64_t deadline=asb_mac_milliseconds()+(body[@"timeoutMs"]?[body[@"timeoutMs"] unsignedIntValue]:30000);
        do {
            asb_mac_input_status(session,&status);
            if (status.flags&(ASB_STATUS_AGENT_HAS_CONTROL|ASB_STATUS_AGENT_FINISHED)) break;
            usleep(50000);
        } while (!g_stop_all && asb_mac_milliseconds()<deadline);
    } else if (strcmp(operation,"input_status")) error=ASB_INVALID;
    if (!error) {
        asb_mac_input_status(session,&status);NSDictionary *control=input_status_object(target,&status);
        if (!control) error=ASB_MEMORY;
        else *result=!strcmp(operation,"input")?@{@"handledActions":@([body[@"actions"] count]),
            @"acknowledgement":!strcasecmp(target->os_type,"macOS")?@"virtual_device_dispatched":@"injector_processed",@"control":control}:control;
    }
    asb_mac_input_release(session);return error;
}

static void service_error(int fd,uint32_t error,int input_operation)
{
    AsbApiOperationError response=asb_api_operation_error(error,input_operation);
    send_err(fd,response.status,"Operation Failed",@(response.code),@(response.message));
}

static NSString *vm_edit_gpu_id(const AsbVmMac *vm, NSDictionary *body, int *mode, int *memory)
{
    NSString *gpuId = body[@"gpuId"];
    *mode = body[@"gpuMode"] ? [body[@"gpuMode"] intValue] : gpuId.length ? 1 : vm->gpu_mode;
    if (!gpuId) gpuId = *mode == 1 && vm->windows_gpu_pv ? ASB_MAC_METAL_GPU_ID : @"";
    *memory = body[@"gpuMemoryMb"] ? [body[@"gpuMemoryMb"] intValue] :
        gpuId.length && vm->windows_gpu_pv ? vm->gpu_memory_mb : 0;
    return gpuId;
}

static int apply_vm_settings(AsbVmId vm_id, NSDictionary *body)
{
    for (NSString *field in @[@"ramMb", @"cpuCores", @"networkMode"]) {
        if (!body[field]) continue;
        NSString *value = [NSString stringWithFormat:@"%d", [body[field] intValue]];
        int result = asb_mac_vm_edit(vm_id, field.UTF8String, value.UTF8String);
        if (result != BACKEND_OK) return result;
    }
    if (body[@"gpuMode"] || body[@"gpuId"] || body[@"gpuMemoryMb"]) {
        AsbVmMac *vm = asb_mac_vm_find_by_id(vm_id);
        if (!vm) return BACKEND_ERR_NOT_FOUND;
        int mode, memory;
        NSString *gpuId = vm_edit_gpu_id(vm, body, &mode, &memory);
        return asb_mac_vm_set_gpu(vm_id, mode, gpuId, memory);
    }
    return BACKEND_OK;
}

static void serve_disk_edit(ServiceCall *call, NSDictionary *body)
{
    AsbVmId vm_id = call->target.id;
    NSString *size = [NSString stringWithFormat:@"%d", [body[@"hddGb"] intValue]];
    __block int rc = BACKEND_ERR_FAILED;
    __block NSString *detail = nil;
    __block NSDictionary *snapshot = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    on_main(^{
        asb_mac_vm_set_disk_size(vm_id, size.UTF8String, ^(int result, NSString *error) {
            rc = result;
            detail = error;
            if (rc == BACKEND_OK && !g_stop_all) {
                rc = apply_vm_settings(vm_id, body);
                AsbVmMac *vm = asb_mac_vm_find_by_id(vm_id);
                if (vm) snapshot = api_vm_snapshot(vm);
            }
            dispatch_semaphore_signal(done);
        });
    });
    while (!g_stop_all) {
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) continue;
        int fd = call->client->fd;
        if (rc == BACKEND_OK && snapshot) send_json(fd, 200, "OK", json_str(snapshot));
        else if (rc == BACKEND_ERR_AGENT_UNSUPPORTED)
            send_err(fd, 409, "Conflict", @"disk_resize_agent_unsupported", detail);
        else if (rc == BACKEND_ERR_FAILED && detail)
            send_err(fd, 500, "Operation Failed", @"operation_failed", detail);
        else send_rc(fd, "editVm", @(call->target.name), vm_id, rc);
        break;
    }
}

static void *service_thread(void *context)
{
    ServiceCall *call=context;pthread_detach(pthread_self());
    @autoreleasepool {
        if (!strcmp(call->operation,"screenshot")) pthread_set_qos_class_self_np(QOS_CLASS_UTILITY,0);
        NSData *data=[NSData dataWithBytes:call->body length:strlen(call->body)];
        NSDictionary *body=data.length?[NSJSONSerialization JSONObjectWithData:data options:0 error:nil]:@{};
        if (!strcmp(call->operation,"edit_disk")) serve_disk_edit(call,body);
        else {
            id result=nil;uint32_t error=service_execute(call,body,&result);
            if (error && !strncmp(call->operation,"file_",5)) send_err(call->client->fd,asb_file_http_status(error),"File operation failed",@(asb_file_http_error_code(error)),@(asb_file_error(error)));
            else if (error) service_error(call->client->fd,error,strcmp(call->operation,"screenshot") && strncmp(call->operation,"ssh_",4) && strncmp(call->operation,"microphone_",11) && strncmp(call->operation,"usb_",4));
            else {
                int accepted=!strcmp(call->operation,"file_transfer_start") || !strcmp(call->operation,"file_transfer_batch");
                send_json(call->client->fd,accepted?202:200,accepted?"Accepted":"OK",json_str(result ?: @{}));
            }
        }
        asb_mac_channel_release(call->target.channel);client_close(call->client);--*call->count;free(call);
    }
    return NULL;
}

static int defer_service(int fd,const HttpReq *request,uint64_t identity,const wchar_t *operation,uint64_t session_id)
{
    ServiceCall *call=calloc(1,sizeof(*call));if (!call) { send_err(fd,500,"Internal Server Error",@"memory",@"Allocation failed.");return 0; }
    BOOL reading=!wcscmp(operation,L"ssh_read");
    call->count=reading?&g_ssh_read_count:&g_service_count;
    if (atomic_fetch_add(call->count,1)>=(reading?ASB_MAX_SSH_SESSIONS:64)) {
        --*call->count;free(call);send_err(fd,503,"Service Unavailable",@"busy",@"Too many active headless requests.");return 0;
    }
    __block BOOL exists=NO,running=NO;__block AsbMacHeadlessTarget target={0};
    on_main(^{
        AsbVmMac *vm=asb_mac_vm_find_by_id(identity);exists=vm!=NULL;running=vm && vm->running && !vm->shutting_down;
        if (vm) {
            if (running) asb_mac_target(identity,&target);
            target.id=identity;target.run_id=vm->run_id;
            strlcpy(target.name,vm->name,sizeof(target.name));strlcpy(target.os_type,vm->os_type,sizeof(target.os_type));
        }
    });
    if (!exists || (!running && wcscmp(operation,L"input_status") && wcscmp(operation,L"edit_disk") &&
        wcscmp(operation,L"file_transfer_list") && wcscmp(operation,L"file_transfer_status") && wcscmp(operation,L"file_transfer_cancel"))) {
        --*call->count;free(call);send_err(fd,exists?409:404,exists?"Conflict":"Not Found",exists?@"not_running":@"not_found",exists?@"VM is not running.":@"no such VM");return 0;
    }
    call->target=target;call->target.ssh_session=session_id;call->target.transfer_id=session_id;call->client=g_serving_client;
    for (size_t i=0;operation[i] && i+1<sizeof(call->operation);++i) call->operation[i]=(char)operation[i];
    memcpy(call->body,request->body,strlen(request->body)+1);pthread_t thread;
    if (pthread_create(&thread,NULL,service_thread,call)) {
        --*call->count;asb_mac_channel_release(target.channel);free(call);send_err(fd,500,"Internal Server Error",@"thread",@"Worker creation failed.");return 0;
    }
    return 2;
}

static int handle_request(int fd, HttpReq *r) {
    NSString *path = [@(r->path) componentsSeparatedByString:@"?"][0];
    BOOL isGET    = strcmp(r->method, "GET") == 0;
    BOOL isPOST   = strcmp(r->method, "POST") == 0;
    BOOL isPUT    = strcmp(r->method, "PUT") == 0;

    /* /v1/version is open; everything else requires the token. */
    if (isGET && [path isEqualToString:@"/v1/version"]) {
        NSMutableDictionary *capabilities = [NSJSONSerialization JSONObjectWithData:
            [@(asb_api_capabilities_json(0)) dataUsingEncoding:NSUTF8StringEncoding]
            options:NSJSONReadingMutableContainers error:nil];
        BOOL metal = asb_mac_gpu_choices().count != 0;
        capabilities[@"gpuSelection"] = @(metal);
        capabilities[@"metalGpuMemory"] = @(metal);
        send_json(fd, 200, "OK", json_str(@{
            @"product": @"AppSandbox", @"version": product_version(),
            @"apiVersion": @ASB_API_VERSION, @"hostOs": @"macOS",
            @"capabilities": capabilities }));
        return 0;
    }
    if (!auth_ok(r)) {
        send_err(fd, 401, "Unauthorized", @"unauthorized",
                 @"missing or bad bearer token");
        return 0;
    }
    NSDictionary *requestBody=parse_body(r);
    if (!requestBody) {
        send_err(fd,400,"Bad Request",@"invalid_arg",@"Request body must be a valid JSON object with valid field types within the API size limits.");
        return 0;
    }
    if (isGET && [path isEqualToString:@"/v1/operations"]) {
        send_json(fd,200,"OK",@(asb_api_operations_json()));return 0;
    }

    /* SSE event stream -- handed to a dedicated thread. */
    if (isGET && [path isEqualToString:@"/v1/events"]) {
        pthread_t t;
        if (pthread_create(&t, NULL, sse_thread, g_serving_client) == 0)
            return 2;   /* socket ownership moved to the SSE thread */
        send_err(fd, 500, "Internal Server Error", @"thread", @"spawn failed");
        return 0;
    }

    BOOL windowedGrid = isPOST && [path isEqualToString:@"/v1/host/grid/window"];
    BOOL gridRoute = [path isEqualToString:@"/v1/host/grid"];
    if (windowedGrid || (isGET && [path isEqualToString:@"/v1/host/monitors"]) ||
        (gridRoute && (isPOST || isGET || isPUT || !strcmp(r->method,"DELETE")))) {
        __block NSInteger status = 501;
        __block NSDictionary *result;
        on_main(^{
            MainWindowController *controller = [(AppDelegate *)NSApp.delegate mainWindowController];
            if (!controller) return;
            if (isGET) {
                result = gridRoute ? (controller.viewerGrid ?: @{@"active": @NO}) : @{@"monitors": [controller hostMonitors]};
                status = 200;
                return;
            }
            if (!isPOST) {
                if (!controller.viewerGrid) { status = 409; return; }
                if (isPUT) {
                    wchar_t *settings = api_json_wide(r->body);
                    wchar_t *state = api_json_wide(json_str(controller.viewerGrid).UTF8String);
                    BOOL valid = asb_api_validate_grid(settings,state);
                    free(settings);
                    free(state);
                    if (!valid) { status = 400; return; }
                }
                ui_post_message(@{@"type": isPUT ? @"gridConfigure" : @"gridClose", @"settings": requestBody});
                status = 202;
                return;
            }
            NSString *expanded = requestBody[@"expandedVmId"];
            if (expanded && ![expanded isEqualToString:@"all"]) {
                AsbVmMac *vm = asb_mac_vm_find_by_id(asb_vm_id_parse(expanded.UTF8String));
                if (!vm || vm->is_template || !vm->running) { status = 400; return; }
            }
            NSScreen *screen = windowedGrid ? nil : [controller screenForMonitorId:requestBody[@"monitorId"]];
            if (!windowedGrid && !screen) { status = 404; return; }
            status = [controller showGridOnScreen:screen expandedVmId:expanded] ? 202 : 409;
        });
        if (status == 200) send_json(fd,200,"OK",json_str(result));
        else if (status == 202) send_json(fd,202,"Accepted",@"{\"accepted\":true}");
        else if (status == 400) send_err(fd,400,"Bad Request",@"invalid_arg",isPOST ? @"Specify a running VM id or all for expandedVmId." : @"Specify Swarm Manager settings, a percentage in steps of 5 and unique IDs from grid_status.");
        else if (status == 404) send_err(fd,404,"Not Found",@"not_found",@"Monitor not found. Refresh host_monitors.");
        else if (status == 409) send_err(fd,409,"Conflict",@"conflict",@"Open Swarm Manager with grid_open or grid_fullscreen and wait for the window transition before retrying.");
        else send_err(fd,501,"Not Implemented",@"not_supported",@"Swarm Manager requires the App Sandbox desktop app.");
        return 0;
    }

    if (isGET && [path isEqualToString:@"/v1/host"]) {
        __block NSDictionary *info = nil;
        on_main(^{
            int vmCores = 0, vmRamMb = 0, vmHddGb = 0;
            int count = asb_mac_vm_count();
            for (int i = 0; i < count; i++) {
                AsbVmMac *v = asb_mac_vm_get(i);
                if (!v || v->template_ready) continue;
                if (v->running) { vmCores += v->cpu_cores; vmRamMb += v->ram_mb; }
                vmHddGb += v->hdd_gb;
            }
            info = @{ @"hostCores": @([HostInfo hostCores]),
                      @"hostRamMb": @([HostInfo hostRamMb]),
                      @"freeGb":    @([HostInfo freeGb]),
                      @"defaultDiskDirectory": [VmDir vmsRootDirectory].path,
                      @"vmCores":   @(vmCores), @"vmRamMb": @(vmRamMb),
                      @"vmHddGb":   @(vmHddGb),@"gpus":asb_mac_gpu_choices() };
        });
        send_json(fd, 200, "OK", json_str(info));
        return 0;
    }

    if (isGET && [path isEqualToString:@"/v1/templates"]) {
        __block NSArray *templates;
        on_main(^{ templates = asb_mac_templates(); });
        send_json(fd, 200, "OK", json_str(@{ @"templates": templates }));
        return 0;
    }
    if ([path hasPrefix:@"/v1/templates/"] || [path hasPrefix:@"/v1/template-ids/"]) {
        BOOL byID=[path hasPrefix:@"/v1/template-ids/"];
        NSString *target=[[path substringFromIndex:byID?17:14] stringByRemovingPercentEncoding];
        if (!target) { send_err(fd,400,"Bad Request",@"invalid_arg",@"Invalid resource selector.");return 0; }
        __block NSString *name=target;
        __block int rc = BACKEND_ERR_NOT_FOUND;
        __block AsbVmId identity = 0;
        __block NSDictionary *info=nil;
        on_main(^{
            AsbVmMac *vm=byID?asb_mac_vm_find_by_id(asb_template_id_parse(target.UTF8String)):asb_mac_vm_find(target.UTF8String);
            if (vm && vm->is_template) {
                identity = vm->unique_id;
                name=@(vm->name);
                char id[ASB_TEMPLATE_ID_TEXT_SIZE];asb_template_id_format(identity,id);
                const AsbApiGuestOs *guest=asb_api_guest_os_utf8(vm->os_type);
                info=@{@"id":@(id),@"name":name,@"osType":guest?[[NSString alloc] initWithBytes:guest->id length:wcslen(guest->id)*sizeof(wchar_t) encoding:NSUTF32LittleEndianStringEncoding]:@(vm->os_type),
                    @"osName":guest?[[NSString alloc] initWithBytes:guest->name length:wcslen(guest->name)*sizeof(wchar_t) encoding:NSUTF32LittleEndianStringEncoding]:@(vm->os_type),@"hddGb":@(vm->hdd_gb),
                    @"ready":@((BOOL)vm->template_ready),@"state":vm->template_ready?@"ready":@"building",
                    @"building":@((BOOL)!vm->template_ready),@"progress":@(vm->template_ready?100:vm->install_progress)};
                if (!strcmp(r->method,"DELETE")) rc=asb_mac_template_delete(identity);
            }
        });
        if (!info) { send_err(fd,404,"Not Found",@"not_found",@"no such template");return 0; }
        if (isGET) { send_json(fd,200,"OK",json_str(info));return 0; }
        if (strcmp(r->method,"DELETE")) { send_err(fd,405,"Method Not Allowed",@"method",@"use GET or DELETE");return 0; }
        send_rc(fd, "deleteTemplate", name, identity, rc);
        return 0;
    }

    /* ---- /v1/vms (collection) ---- */
    if ([path isEqualToString:@"/v1/vms"] || ([path isEqualToString:@"/v1/templates"] && isPOST)) {
        if (isGET) {
            __block NSMutableArray *vms = [NSMutableArray array];
            on_main(^{
                int count = asb_mac_vm_count();
                for (int i = 0; i < count; i++) {
                    AsbVmMac *v = asb_mac_vm_get(i);
                    if (v && !v->is_template) [vms addObject:api_vm_snapshot(v)];
                }
            });
            send_json(fd, 200, "OK", json_str(@{ @"vms": vms }));
            return 0;
        }
        if (isPOST) {
            NSDictionary *b = requestBody;
            NSString *name = [[b[@"name"] description] stringByTrimmingCharactersInSet:
                              [NSCharacterSet whitespaceAndNewlineCharacterSet]];
            if (!b[@"name"]) name = @"";
            NSString *os   = b[@"osType"] ?: @"";
            const AsbApiGuestOs *guest_os=asb_api_guest_os_utf8(os.UTF8String);
            if (guest_os) os=@(guest_os->backend_utf8);
            NSString *img  = b[@"imagePath"] ? [b[@"imagePath"] description] : @"";
            if (b[@"diskDirectory"] && ![b[@"diskDirectory"] isKindOfClass:[NSString class]]) {
                send_err(fd, 400, "Bad Request", @"invalid_arg", @"diskDirectory must be a string.");
                return 0;
            }
            NSString *diskDirectory = b[@"diskDirectory"] ?: @"";
            NSString *user = b[@"adminUser"];
            NSString *pass = b[@"adminPass"];
            int ram = [b[@"ramMb"] intValue], hdd = [b[@"hddGb"] intValue];
            int cpu = [b[@"cpuCores"] intValue], gpu = [b[@"gpuMode"] intValue];
            BOOL isTemplate=[path isEqualToString:@"/v1/templates"] || [b[@"isTemplate"] boolValue];
            NSString *gpuId = b[@"gpuId"] ?: @"";
            if (!isTemplate && guest_os && !b[@"gpuId"] && !b[@"gpuMode"]) {
                NSString *osId = [[NSString alloc] initWithBytes:guest_os->id length:wcslen(guest_os->id)*sizeof(wchar_t)
                                                       encoding:NSUTF32LittleEndianStringEncoding];
                for (NSDictionary *choice in asb_mac_gpu_choices())
                    if ([choice[@"defaultFor"] containsObject:osId]) { gpuId = choice[@"id"]; break; }
            }
            if (gpuId.length && !b[@"gpuMode"]) gpu = 1;
            int gpuMemory = [b[@"gpuMemoryMb"] intValue];
            int net = b[@"networkMode"] ? [b[@"networkMode"] intValue] : ASB_API_DEFAULT_NETWORK_MODE;
            BOOL sshEnabled = [b[@"sshEnabled"] boolValue];
            BOOL sshDeploy  = [b[@"sshDeployKey"] boolValue];
            BOOL testMode   = [b[@"testMode"] boolValue];
            wchar_t guest[32]={0};
            for (NSUInteger i=0;i<os.length && i<31;++i) guest[i]=[os characterAtIndex:i];
            if (asb_api_guest_support(0,guest,isTemplate)==120) { send_501(fd,@"Guest platform");return 0; }
            if (b[@"networkMode"] && (net<0 || net>3)) {
                send_err(fd,400,"Bad Request",@"invalid_arg",@"networkMode must be between 0 and 3.");return 0;
            }
            if (net!=1 || [b[@"netAdapter"] length]) {
                send_501(fd,@"Selected network mode");return 0;
            }
            NSString *templateName = [b[@"templateName"] isKindOfClass:[NSString class]] ? b[@"templateName"] : @"";
            NSString *templateId = [b[@"templateId"] isKindOfClass:[NSString class]] ? b[@"templateId"] : @"";
            AsbTemplateId templateIdentity=asb_template_id_parse(templateId.UTF8String);
            if ((templateId.length && !templateIdentity) || (templateId.length && templateName.length)) {
                send_err(fd, 400, "Bad Request", @"invalid_arg", @"Invalid template ID.");
                return 0;
            }

            if (sshDeploy && !sshEnabled) {
                send_err(fd, 400, "Bad Request", @"invalid_arg",
                         @"sshDeployKey requires sshEnabled");
                return 0;
            }
            __block NSString *verr = nil;
            on_main(^{
                verr = validate_create_mac(name, os, user, pass,
                                           ram, hdd, cpu, gpu, net, diskDirectory,isTemplate);
                if (!verr) verr = asb_mac_validate_gpu_selection(os, gpu, gpuId, gpuMemory, ram,
                    isTemplate);
            });
            if (verr) {
                send_err(fd, 400, "Bad Request", @"invalid_arg", verr);
                return 0;
            }
            if ([os.lowercaseString isEqualToString:@"windows"] && img.length == 0 && !templateName.length && !templateIdentity) {
                send_err(fd, 400, "Bad Request", @"invalid_arg",
                         @"A Windows ISO (imagePath) is required to create a Windows VM.");
                return 0;
            }

            __block int rc = BACKEND_ERR_FAILED;
            __block AsbVmId vm_id = 0;
            on_main(^{
                if (g_stop_all) return;
                rc = asb_mac_vm_create(name.UTF8String, os.UTF8String,
                                       ram, hdd, cpu, gpu, gpuId.UTF8String, gpuMemory, net,
                                       img.length ? img.UTF8String : NULL,
                                       diskDirectory.UTF8String,
                                       user.UTF8String, pass.UTF8String,
                                       sshEnabled, sshDeploy, testMode, isTemplate, templateIdentity,
                                       templateName.UTF8String);
                AsbVmMac *vm = rc == BACKEND_OK ? asb_mac_vm_find(name.UTF8String) : NULL;
                if (vm) vm_id = vm->unique_id;
            });
            send_rc(fd,isTemplate?"createTemplate":"createVm",name,vm_id,rc);
            return 0;
        }
    }

    if ([path hasPrefix:@"/v1/vms/"] || [path hasPrefix:@"/v1/vm-ids/"]) {
        BOOL byID = [path hasPrefix:@"/v1/vm-ids/"];
        NSString *rest = [path substringFromIndex:byID ? 11 : 8];
        NSRange slash = [rest rangeOfString:@"/"];
        NSString *target = (slash.location == NSNotFound)
                             ? rest : [rest substringToIndex:slash.location];
        target=[target stringByRemovingPercentEncoding];
        if (!target) { send_err(fd,400,"Bad Request",@"invalid_arg",@"Invalid resource selector.");return 0; }
        NSString *sub  = (slash.location == NSNotFound)
                             ? nil  : [rest substringFromIndex:slash.location + 1];
        if (target.length == 0 || target.length > 255) {
            send_err(fd, 400, "Bad Request", @"invalid_arg", @"bad VM name");
            return 0;
        }

        __block AsbVmId vm_id = 0;
        __block NSString *name = target;
        on_main(^{
            AsbVmMac *v = byID ? asb_mac_vm_find_by_id(asb_vm_id_parse(target.UTF8String))
                              : asb_mac_vm_find(target.UTF8String);
            if (v && !v->is_template) { vm_id = v->unique_id; name = @(v->name); }
        });
        if (!vm_id) {
            send_err(fd, 404, "Not Found", @"not_found", @"no such VM");
            return 0;
        }
        if (!isGET) {
            __block BOOL starting=NO;
            on_main(^{ AsbVmMac *v=asb_mac_vm_find_by_id(vm_id);starting=v && v->starting; });
            if (starting) {
                send_err(fd,409,"Conflict",@"vm_starting",@"VM start is in progress; retry once it completes");return 0;
            }
        }

        if (sub) {
            wchar_t route[1024];
            if (sub.length>=sizeof(route)/sizeof(*route)) {
                send_err(fd,400,"Bad Request",@"invalid_arg",@"Invalid route.");return 0;
            }
            for (NSUInteger i=0;i<sub.length;++i) route[i]=[sub characterAtIndex:i];
            route[sub.length]=0;
            int snapshot_index,branch_index;
            int snapshot_route=asb_api_snapshot_route(r->method,route,&snapshot_index,&branch_index);
            if (snapshot_route<0) {
                send_err(fd,400,"Bad Request",@"invalid_arg",@"Invalid snapshot index or path.");return 0;
            }
            if (snapshot_route) { send_501(fd,@"Snapshots");return 0; }
            uint64_t session_id;
            const wchar_t *operation=asb_api_headless_route(r->method,route,&session_id);
            if (operation) return defer_service(fd,r,vm_id,operation,session_id);
        }

        if (sub == nil) {
            if (isGET) {
                __block NSDictionary *st = nil;
                on_main(^{
                    AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                    if (v) st = api_vm_snapshot(v);
                });
                if (!st) send_err(fd, 404, "Not Found", @"not_found", @"no such VM");
                else     send_json(fd, 200, "OK", json_str(st));
                return 0;
            }
            if (isPUT) {   /* edit -- VM must be stopped (and not installing) */
                NSDictionary *b = requestBody;
                if (b[@"netAdapter"]) { send_501(fd,@"Network adapter selection");return 0; }
                __block int conflict = 0;
                on_main(^{
                    AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                    if (v && asb_mac_vm_is_building(v)) conflict = 2;
                    else if (v && v->running)  conflict = 1;
                    else if (v && !v->install_complete) conflict = 3;
                });
                if (conflict == 2) {
                    send_err(fd, 409, "Conflict", @"vm_building",
                             @"cannot edit a VM while it is installing; wait for the install to finish");
                    return 0;
                }
                if (conflict == 1) {
                    send_err(fd, 409, "Conflict", @"vm_running",
                             @"cannot edit a running VM; stop it first");
                    return 0;
                }
                if (conflict == 3) {
                    send_err(fd, 409, "Conflict", @"vm_install_incomplete",
                             @"Finish installing the VM before editing its configuration.");
                    return 0;
                }
                if (b[@"ramMb"]) {
                    int iv = [b[@"ramMb"] intValue];
                    const char *error=asb_api_validate_ram_mb(iv);
                    if (error) {
                        send_err(fd, 400, "Bad Request", @"invalid_arg",
                                 @(error));
                        return 0;
                    }
                }
                if (b[@"cpuCores"] && [b[@"cpuCores"] intValue] < 1) {
                    send_err(fd, 400, "Bad Request", @"invalid_arg",
                             @"CPU cores must be at least 1");
                    return 0;
                }
                if (b[@"hddGb"]) {
                    long long gb = [b[@"hddGb"] longLongValue];
                    if (gb < 1 || gb > INT_MAX || [b[@"hddGb"] doubleValue] != (double)gb) {
                        send_err(fd, 400, "Bad Request", @"invalid_arg", @"hddGb must be a positive whole number.");
                        return 0;
                    }
                }
                if (b[@"gpuMode"]) {
                    int iv = [b[@"gpuMode"] intValue];
                    if (iv < 0 || iv > 1) {
                        send_err(fd, 400, "Bad Request", @"invalid_arg",
                                 @"gpuMode must be 0 (None) or 1 (Default)");
                        return 0;
                    }
                }
                if (b[@"networkMode"]) {
                    int iv = [b[@"networkMode"] intValue];
                    if (iv != 1) {
                        if (iv<0 || iv>3) send_err(fd,400,"Bad Request",@"invalid_arg",@"networkMode must be between 0 and 3.");
                        else send_501(fd,@"Selected network mode");
                        return 0;
                    }
                }
                if (b[@"gpuMode"] || b[@"gpuId"] || b[@"gpuMemoryMb"]) {
                    __block NSString *memoryError = nil;
                    on_main(^{
                        const AsbVmMac *vm = asb_mac_vm_find_by_id(vm_id);
                        if (!vm) return;
                        int mode, memory;
                        NSString *gpuId = vm_edit_gpu_id(vm, b, &mode, &memory);
                        memoryError = asb_mac_validate_gpu_selection(@(vm->os_type), mode, gpuId, memory,
                            b[@"ramMb"] ? [b[@"ramMb"] intValue] : vm->ram_mb, vm->is_template);
                    });
                    if (memoryError) {
                        send_err(fd, 400, "Bad Request", @"invalid_arg", memoryError);
                        return 0;
                    }
                }
                if (b[@"hddGb"]) return defer_service(fd, r, vm_id, L"edit_disk", 0);
                __block int rc = BACKEND_OK;
                __block NSDictionary *st = nil;
                on_main(^{
                    rc = apply_vm_settings(vm_id, b);
                    AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                    if (v) st = api_vm_snapshot(v);
                });
                if (rc == BACKEND_OK && st) send_json(fd, 200, "OK", json_str(st));
                else send_rc(fd, "editVm", name, vm_id, rc);
                return 0;
            }
            send_err(fd, 405, "Method Not Allowed", @"method", @"unsupported method");
            return 0;
        }

        /* sub-routes */
        if (isPOST && [sub isEqualToString:@"start"]) {
            NSDictionary *options=requestBody;
            int snapshot=options[@"snapIndex"]?[options[@"snapIndex"] intValue]:-1;
            int branch=options[@"branchIndex"]?[options[@"branchIndex"] intValue]:-1;
            NSString *branchName=options[@"branchName"] ?: @"";
            if (!asb_api_validate_start_options(snapshot,branch,branchName.length!=0)) {
                send_err(fd,400,"Bad Request",@"invalid_arg",@"Invalid start request.");return 0;
            }
            if (snapshot!=-1 || branch!=-1 || branchName.length) {
                send_501(fd,@"snapshot and branch start options");return 0;
            }
            __block int rc = BACKEND_ERR_FAILED;
            on_main(^{
                rc = asb_mac_vm_start(vm_id);
                if (rc==BACKEND_OK && options[@"openDisplay"]) {
                    AsbVmMac *v=asb_mac_vm_find_by_id(vm_id);
                    if (v) v->display_suppressed=![options[@"openDisplay"] boolValue];
                }
            });
            send_rc(fd, "start", name, vm_id, rc);
            return 0;
        }
        if (isPOST && [sub isEqualToString:@"shutdown"]) {
            __block int rc = BACKEND_ERR_FAILED;
            on_main(^{ rc = asb_mac_vm_stop(vm_id, 0); });
            send_rc(fd, "shutdown", name, vm_id, rc);
            return 0;
        }
        if (isPOST && [sub isEqualToString:@"stop"]) {
            __block int rc = BACKEND_ERR_FAILED;
            on_main(^{ rc = asb_mac_vm_stop(vm_id, 1); });
            send_rc(fd, "stop", name, vm_id, rc);
            return 0;
        }
        if (isPOST && [sub isEqualToString:@"delete"]) {
            __block int conflict = 0;
            __block int rc = BACKEND_OK;
            on_main(^{
                AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                if (v && asb_mac_vm_is_building(v)) conflict = 1;   /* iso-patch-mac owns the disk */
                else rc = asb_mac_vm_delete(vm_id);
            });
            if (conflict) {
                send_err(fd, 409, "Conflict", @"vm_building",
                         @"cannot delete a VM while it is installing; "
                         @"wait for the install to finish, then delete");
                return 0;
            }
            send_rc(fd, "delete", name, vm_id, rc);
            return 0;
        }

        if (isGET && [sub isEqualToString:@"sshInfo"]) {
            __block NSDictionary *info = nil;
            on_main(^{
                AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                if (!v) return;
                info = @{ @"host": @"127.0.0.1",
                          @"port": @(v->ssh_port),
                          @"user": @(v->admin_user[0] ? v->admin_user : "user"),
                          @"sshState": @((v->ssh_key_deployed && v->ssh_state == 2) ? 4 : v->ssh_state),
                          @"enabled": v->ssh_enabled ? @YES : @NO,
                          @"keyDeployed": v->ssh_key_deployed ? @YES : @NO };
            });
            if (!info) send_err(fd, 404, "Not Found", @"not_found", @"no such VM");
            else       send_json(fd, 200, "OK", json_str(info));
            return 0;
        }

        if ([sub isEqualToString:@"sas"]) {
            if (!isPOST) {
                send_err(fd, 405, "Method Not Allowed", @"method", @"use POST to send Ctrl+Alt+Del");
                return 0;
            }
            __block int result = ASB_NOT_SUPPORTED;
            on_main(^{ result = asb_mac_vm_send_sas(vm_id); });
            if (result == ASB_NOT_SUPPORTED)
                send_err(fd, 409, "Conflict", @"not_supported", @"the connected Windows guest does not support Ctrl+Alt+Del");
            else if (result != ASB_OK)
                send_err(fd, 409, "Conflict", @"busy", @"the guest agent is busy; retry shortly");
            else send_json(fd, 202, "Accepted", @"{\"ok\":true,\"accepted\":true}");
            return 0;
        }

        if ([sub isEqualToString:@"display"]) {
            BOOL isDELETE = strcmp(r->method, "DELETE") == 0;
            if (strcmp(r->method, "PUT") == 0) {
                NSNumber *enabled = requestBody[@"automaticallyDisableExtraDisplays"];
                NSNumber *fullscreen = requestBody[@"fullscreen"];
                NSNumber *hdr = requestBody[@"hdrEnabled"];
                const char *error = asb_api_validate_display_options(enabled != nil, fullscreen != nil, hdr != nil);
                if (error) {
                    send_err(fd, 400, "Bad Request", @"invalid_arg", @(error));
                    return 0;
                }
                __block int result = ASB_OK;
                __block BOOL open = YES, viewerReady = YES, grid = NO;
                on_main(^{
                    if (fullscreen) {
                        AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                        open = display_is_open(v);
                        if (!open) return;
                        grid = [(AppDelegate *)NSApp.delegate mainWindowController].viewerGrid != nil;
                        if (grid && fullscreen.boolValue) return;
                    }
                    if (hdr) result = asb_mac_vm_set_display_hdr_enabled(vm_id, hdr.boolValue);
                    else if (enabled) result = asb_mac_vm_set_display_monitor_enabled(vm_id, enabled.boolValue);
                    if (result == ASB_OK && fullscreen && !grid)
                        viewerReady = asb_mac_set_display_fullscreen(vm_id, fullscreen.boolValue);
                });
                if (!open)
                    send_err(fd, 409, "Conflict", @"no_display", @"open the viewer before configuring fullscreen");
                else if (grid && fullscreen.boolValue)
                    send_err(fd, 409, "Conflict", @"conflict", @ASB_GRID_FULLSCREEN_CONFLICT);
                else if (result == ASB_NOT_SUPPORTED)
                    send_err(fd, 409, "Conflict", @"not_supported",
                             hdr ? @"HDR control is unavailable for this guest display" :
                                   @"the connected Windows guest does not support watcher controls");
                else if (result != ASB_OK)
                    send_err(fd, 409, "Conflict", @"busy", @"the guest agent is busy; retry shortly");
                else if (!viewerReady)
                    send_err(fd,409,"Conflict",@"display_not_ready",@"open the viewer and wait for any fullscreen transition to finish");
                else send_json(fd, 202, "Accepted", @"{\"ok\":true,\"accepted\":true}");
                return 0;
            }
            if (isPOST) {   /* open (or focus) the display window */
                __block int rc = BACKEND_OK;
                __block BOOL open = NO;
                on_main(^{
                    rc = ui_open_display(vm_id);
                    open = display_is_open(asb_mac_vm_find_by_id(vm_id));
                });
                if (rc == BACKEND_OK && !open)
                    send_json(fd, 202, "Accepted", @"{\"ok\":true,\"accepted\":true,\"displayOpen\":false}");
                else if (rc == BACKEND_OK)
                    send_json(fd, 200, "OK",
                              json_str(@{ @"ok": @YES, @"displayOpen": @YES }));
                else if (rc == BACKEND_ERR_NO_DISPLAY)
                    send_err(fd, 409, "Conflict", @"no_display",
                             @"no local interactive desktop is available to show the "
                             @"window (the daemon is in a non-interactive/service session)");
                else if (rc == BACKEND_ERR_NOT_RUNNING)
                    send_err(fd, 409, "Conflict", @"not_running",
                             @"VM is not running; start it before opening the display");
                else if (rc == BACKEND_ERR_NOT_READY)
                    send_err(fd, 409, "Conflict", @"display_not_ready",
                             @"the VM's guest agent is not online yet; retry shortly");
                else if (rc == BACKEND_ERR_NOT_FOUND)
                    send_err(fd, 404, "Not Found", @"not_found", @"no such VM");
                else
                    send_err(fd,500,"Internal Server Error",@"display_failed",@"failed to open display");
                return 0;
            }
            if (isDELETE) {   /* close the window (no-op if already closed) */
                __block BOOL open = NO;
                on_main(^{
                    if (![(AppDelegate *)NSApp.delegate mainWindowController].viewerGrid) asb_mac_close_display(vm_id);
                    open = display_is_open(asb_mac_vm_find_by_id(vm_id));
                });
                send_json(fd, 200, "OK", json_str(@{ @"ok": @YES, @"displayOpen": @(open) }));
                return 0;
            }
            if (isGET) {
                /* Pollable + passive: reads flags, opens no window, touches no frame channel.
                   A macOS guest binds the in-process framebuffer (ready == running && agent_online);
                   a Windows guest streams VDD frames over ivshmem and is ready only once its IDD
                   driver is up (idd_ready) -- matching the open precondition (asb_mac_open_display). */
                __block BOOL open = NO, ready = NO;
                __block int monitor = -1, hdr = -1;
                __block BOOL sas = NO,fullscreen=NO;
                on_main(^{
                    AsbVmMac *v = asb_mac_vm_find_by_id(vm_id);
                    if (!v) return;
                    BOOL is_win = (strcasecmp(v->os_type, "Windows") == 0);
                    monitor = asb_mac_vm_display_monitor_state(vm_id);
                    hdr = asb_mac_vm_display_hdr_state(vm_id);
                    sas = asb_mac_vm_sas_supported(vm_id);
                    fullscreen=asb_mac_display_fullscreen(vm_id);
                    open = display_is_open(v);
                    ready = open || (v->running && v->agent_online && (!is_win || v->idd_ready));
                });
                send_json(fd, 200, "OK",
                          json_str(@{ @"open": open ? @YES : @NO,
                                      @"ready": ready ? @YES : @NO,
                                      @"automaticallyDisableExtraDisplays": monitor < 0 ? NSNull.null : (monitor ? @YES : @NO),
                                      @"hdrEnabled": hdr < 0 ? NSNull.null : (hdr ? @YES : @NO),
                                      @"sasSupported": @(sas), @"fullscreen":@(fullscreen) }));
                return 0;
            }
            send_err(fd, 405, "Method Not Allowed", @"method",
                     @"use GET to read state, PUT to configure the display, POST to open it, DELETE to close it");
            return 0;
        }

        send_err(fd, 404, "Not Found", @"not_found", @"no such route");
        return 0;
    }

    /* POST /v1/shutdown -> clean daemon stop. The daemon owns its VMs (VZ is
       in-process), so exit terminates them -- refuse while any VM is running
       or mid-install unless the caller passes {"force":true}. */
    if (isPOST && [path isEqualToString:@"/v1/shutdown"]) {
        BOOL force = [requestBody[@"force"] boolValue];
        __block NSMutableArray *active = [NSMutableArray array];
        on_main(^{
            int count = asb_mac_vm_count();
            for (int i = 0; i < count; i++) {
                AsbVmMac *v = asb_mac_vm_get(i);
                if (v && (v->running || v->starting || asb_mac_vm_is_building(v)))
                    [active addObject:@(v->name)];
            }
        });
        if (active.count && !force) {
            send_json(fd, 409, "Conflict", json_str(@{ @"error": @{
                @"code": @"vms_active",
                @"message": @"VMs are running or still installing; stop/finish "
                            @"them first or POST {\"force\":true} to terminate "
                            @"them on shutdown.",
                @"active": active } }));
            return 0;
        }
        send_json(fd, 200, "OK", json_str(@{ @"ok": @YES, @"stopping": @YES }));
        return 1;
    }

    send_err(fd, 404, "Not Found", @"not_found", @"no such route");
    return 0;
}

/* ---- HTTP server thread: serial accept->handle loop (= the one command
   thread; one request runs to completion before the next). ---- */

static void *server_thread(void *param) {
    (void)param;
    while (!g_stop_all) {
        struct pollfd listener = { .fd = g_listen_fd, .events = POLLIN };
        int ready = poll(&listener, 1, 100);
        if (g_stop_all) break;
        if (ready < 0) { if (errno == EINTR) continue; break; }
        if (!ready) continue;
        if (!(listener.revents & POLLIN)) break;
        int fd = accept(g_listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;   /* listener closed -> shutting down */
        }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) { close(fd); continue; }
        struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        ApiClient *client = calloc(1, sizeof(*client));
        if (!client) { close(fd); continue; }
        client->fd = fd;
        pthread_mutex_lock(&g_clients_mu);
        client->next = g_clients; g_clients = client;
        if (g_stop_all) shutdown(fd, SHUT_RDWR);
        pthread_mutex_unlock(&g_clients_mu);
        g_serving_client = client;
        HttpReq req;
        if (read_request(fd, &req) != 0 || g_stop_all) {
            if (!g_stop_all) send_err(fd,400,"Bad Request",@"invalid_arg",@"Invalid or oversized HTTP request body.");
            client_close(client);continue;
        }

        int rc;
        @autoreleasepool { rc = !strcmp(req.path,"/mcp")?mcp_dispatch(fd,&req):handle_request(fd, &req); }
        if (rc != 2) client_close(client);          /* 2 = SSE thread owns the socket */
        if (rc == 1) {                   /* POST /v1/shutdown accepted */
            dispatch_async(dispatch_get_main_queue(), ^{
                if (g_gui_mode) {
                    asb_api_stop();
                    asb_mac_cleanup();
                    [NSApp terminate:nil];
                } else cleanup_and_exit(0);
            });
            break;
        }
    }
    g_server_done = 1;
    if (!g_stop_all && g_gui_mode) asb_events_changed();
    return NULL;
}

static int http_start(int *out_port) {
    int preferred = asb_mac_get_api_port();
    if (preferred < 1 || preferred > 65535) {
        hlog(@"FATAL: ApiPort must be an integer from 1 to 65535 in vms.cfg [Settings].");
        return 0;
    }
    for (int port = preferred; port <= 65535; port++) {
        int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (fd < 0) { hlog(@"socket failed: %s", strerror(errno));return 0; }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* loopback only */
        a.sin_port = htons((uint16_t)port);
        if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 16) != 0) {
            int error = errno;
            close(fd);
            if (error != EADDRINUSE) { hlog(@"HTTP listener on port %d failed: %s", port, strerror(error));return 0; }
            continue;
        }
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            int error = errno;close(fd);hlog(@"fcntl on port %d failed: %s", port, strerror(error));return 0;
        }
        g_listen_fd = fd;
        *out_port = port;
        return 1;
    }
    hlog(@"FATAL: no free port in %d..65535.", preferred);
    return 0;
}

NSString *asb_api_mcp_endpoint(void) {
    return g_api_started && !g_server_done && !g_stop_all ? @(asb_mcp_endpoint(g_mcp)) : @"";
}

int asb_api_start(int with_gui) {
    if (g_api_started) return 1;
    if (!asb_host_prepare_user()) return 0;
    g_gui_mode = with_gui != 0;
    g_stop_all = 0;
    signal(SIGPIPE, SIG_IGN);
    if (!g_log) open_log();
    chown_to_user([support_dir() stringByAppendingPathComponent:@"headless.log"]);
    chown_to_user([support_dir() stringByAppendingPathComponent:@"instance.lock"]);
    fix_tree_ownership_soon();
    gen_token();
    int port = 0;
    if (!http_start(&port)) return 0;
    AsbMcpEvents mcp_events={NULL,mcp_event_cursor,mcp_read_events};
    g_mcp=asb_mcp_create((unsigned)port,g_token,product_version().UTF8String,&mcp_events);
    if (!g_mcp) { close(g_listen_fd);g_listen_fd=-1;return 0; }
    g_api_subscription = asb_events_subscribe(headless_event_cb, NULL);
    if (!g_api_subscription) { asb_mcp_destroy(g_mcp);g_mcp=NULL;close(g_listen_fd); g_listen_fd = -1; return 0; }
    g_server_done = 0;
    if (pthread_create(&g_server_thread, NULL, server_thread, NULL) != 0) {
        g_server_done = 1;
        asb_events_unsubscribe(g_api_subscription);
        asb_mcp_destroy(g_mcp);g_mcp=NULL;
        close(g_listen_fd); g_listen_fd = -1;
        return 0;
    }
    g_api_started = YES;
    write_discovery(port);
    asb_api_log_endpoints((unsigned)port);
    return 1;
}

void asb_api_stop(void) {
    asb_file_forget(0);
    if (!g_api_started) return;
    g_api_started = NO;
    g_stop_all = 1;
    asb_events_unsubscribe(g_api_subscription);
    delete_discovery();
    shutdown(g_listen_fd, SHUT_RDWR);
    pthread_mutex_lock(&g_ev_mu);
    pthread_cond_broadcast(&g_ev_cv);
    pthread_mutex_unlock(&g_ev_mu);
    pthread_mutex_lock(&g_clients_mu);
    for (ApiClient *c = g_clients; c; c = c->next) shutdown(c->fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_clients_mu);
    while (!g_server_done)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    pthread_join(g_server_thread, NULL);
    close(g_listen_fd); g_listen_fd = -1;
    for (;;) {
        pthread_mutex_lock(&g_clients_mu);BOOL pending=g_clients!=NULL;pthread_mutex_unlock(&g_clients_mu);
        if (!pending) break;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode,0.01,true);
    }
    fix_tree_ownership_now(vm_disk_ownership_paths());
    asb_mcp_destroy(g_mcp);g_mcp=NULL;
}

/* ---- Entry ---- */

int run_headless(int argc, const char *argv[]) {
    (void)argc; (void)argv;

    /* ---- Fail fast (mirrors the Windows daemon's startup checks, s5.2a):
       every prerequisite is verified at RUNTIME BEFORE anything binds or
       initializes, with a clear reason on stderr -- the daemon never
       half-starts. ---- */

    /* (1) Minimum macOS -- the runtime analogue of Windows' os_supported. The
       required version is the bundle's own LSMinimumSystemVersion (the single
       source of truth), so this never drifts from the build's deployment
       target. A direct --headless launch bypasses the LaunchServices gate that
       protects the GUI, so we must check it ourselves. */
    {
        NSString *minStr = [NSBundle mainBundle].infoDictionary[@"LSMinimumSystemVersion"];
        if (!minStr.length) minStr = @"27.0";
        NSArray<NSString *> *p = [minStr componentsSeparatedByString:@"."];
        NSOperatingSystemVersion minV = {0};
        if (p.count > 0) minV.majorVersion = [p[0] integerValue];
        if (p.count > 1) minV.minorVersion = [p[1] integerValue];
        if (p.count > 2) minV.patchVersion = [p[2] integerValue];
        if (![[NSProcessInfo processInfo] isOperatingSystemAtLeastVersion:minV]) {
            fprintf(stderr, "AppSandbox --headless: unsupported macOS -- detected %s, "
                    "requires %s or newer.\n",
                    [NSProcessInfo processInfo].operatingSystemVersionString.UTF8String,
                    minStr.UTF8String);
            return 3;
        }
    }

    if (![VZVirtualMachine isSupported]) {
        fprintf(stderr, "AppSandbox --headless: Virtualization is not supported on "
                "this Mac (Apple silicon + the Hypervisor entitlement are required).\n");
        return 3;
    }

    /* (3) Elevation, up front -- like Windows' is_elevated check. Root makes the
       daemon fully NON-INTERACTIVE: the privileged install/stage step runs
       directly (no admin password prompt, which would be unscriptable).
       vm_dir.m resolves SUDO_USER so the daemon still operates on the
       invoking user's VM registry + cached restore image, and the ownership
       hand-back below returns every artifact to that user. */
    if (geteuid() != 0) {
        fprintf(stderr,
            "AppSandbox --headless must be run elevated (VM creation stages "
            "the guest disk as root,\nand prompting for a password would not "
            "be scriptable). Run it with sudo:\n"
            "    sudo \"%s\" --headless\n",
            [NSProcessInfo processInfo].arguments.firstObject.UTF8String
                ?: "AppSandbox.app/Contents/MacOS/AppSandbox");
        return 3;
    }
    /* Resolve the invoking user from SUDO_USER (same source vm_dir.m uses for
       the tree). If SUDO_USER is set but can't be resolved, abort rather than
       silently operate on root's registry with the user's files left orphaned. */
    if (!resolve_sudo_user()) {
        fprintf(stderr, "AppSandbox --headless: cannot resolve SUDO_USER '%s' "
                "-- aborting (would operate on the wrong VM registry).\n",
                getenv("SUDO_USER") ?: "");
        return 3;
    }
    if (!g_user_uid)
        fprintf(stderr,
            "WARNING: no SUDO_USER -- running as true root, so the VM registry "
            "is /var/root/Library/Application Support/AppSandbox.\n");

    /* Lock FIRST, log file after: open_log truncates headless.log, so a
       losing second instance must never touch it (it would wipe the running
       daemon's log mid-write). Pre-lock messages go to stderr via hlog. */
    g_lock_fd = asb_instance_lock_acquire();
    if (g_lock_fd < 0) {
        hlog(@"Another AppSandbox instance (GUI or daemon) is already running. Exiting.");
        return 2;
    }
    g_chown_q = dispatch_queue_create("com.appsandbox.headless.chown",
                                      DISPATCH_QUEUE_SERIAL);
    chown_to_user([support_dir() stringByAppendingPathComponent:@"instance.lock"]);
    open_log();
    chown_to_user([support_dir() stringByAppendingPathComponent:@"headless.log"]);
    hlog(@"=== AppSandbox --headless starting (pid %d, sudo user %u) ===",
         getpid(), (unsigned)g_user_uid);
    hlog(@"single-instance lock acquired.");

    /* Headless BEFORE init/any start: gates the display window, clipboard,
       and VM audio devices (see asb_mac_set_headless). */
    asb_mac_set_headless(YES);
    asb_mac_init();
    hlog(@"core initialized (%d VMs).", asb_mac_vm_count());

    if (!asb_api_start(0)) { asb_mac_cleanup(); return 1; }

    /* SIGINT/SIGTERM -> clean exit (delete discovery, terminate VMs). */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGPIPE, SIG_IGN);
    dispatch_source_t s_int = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(s_int, ^{ cleanup_and_exit(0); });
    dispatch_resume(s_int);
    dispatch_source_t s_term = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
    dispatch_source_set_event_handler(s_term, ^{ cleanup_and_exit(0); });
    dispatch_resume(s_term);

    /* Main run loop. Both [NSApp run] and CFRunLoopRun drain the MAIN DISPATCH
       QUEUE -- where every VZ op, agent callback, and core mutation runs -- so
       the daemon behaves identically either way (and the SIGINT/SIGTERM dispatch
       sources still fire). We use AppKit's loop ONLY in a console GUI session,
       because the display window (a VZVirtualMachineView in an NSWindow) needs the
       window server; with no session we keep the bare CFRunLoop so the daemon
       still runs over SSH / launchd (display-open is then refused by the same
       A-gate). cleanup_and_exit calls exit() directly, so neither loop needs an
       explicit stop. iso-patch-mac proves VZ runs fine under a bare CFRunLoop. */
    if (asb_mac_have_gui_session()) {
        hlog(@"entering AppKit run loop (console GUI session -- display windows available).");
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        g_headless_delegate = [[AppDelegate alloc] init];
        g_headless_delegate.headlessQuitHandler = ^{ cleanup_and_exit(0); };
        [NSApp setDelegate:g_headless_delegate];
        [NSApp run];
    } else {
        hlog(@"entering bare CFRunLoop (no GUI session -- display unavailable).");
        CFRunLoopRun();
    }

    /* Not normally reached (exit paths call cleanup_and_exit). */
    cleanup_and_exit(0);
    return 0;
}
