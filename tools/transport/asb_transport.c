/*
 * asb_transport.c — AppSandbox guest transport (PC: AF_HYPERV; Mac: ivshmem shared memory).
 * See asb_transport.h. No third-party code.
 *
 * Build: part of each guest binary (agent, the 4 channel EXEs, p9copy, vdd). Links setupapi/ws2_32.
 * NOTE: written from the validated ivshmem primitive + the exact agent.c socket surface; needs a
 * build+run pass on the dev VM (the ivshmem ring path especially).
 */
#include "asb_transport.h"
#include "asb_shm_layout.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN     /* keep windows.h from pulling in the old winsock.h */
#endif
#include <winsock2.h>          /* must precede windows.h */
#include <ws2tcpip.h>
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../ivshmem/AppSandboxSHM.h"   /* GUID_DEVINTERFACE_APPSANDBOX_SHM, IOCTL_APPSANDBOX_SHM_MAP */
#include <intrin.h>
/* _InterlockedIncrement acts on g_accept_seq — a regular GLOBAL, NOT the ivshmem BAR — so it is legal
 * (casal/ldxr-stxr work on normal RAM; only atomics on the BAR fault with 0xc000001d on QEMU+HVF). The
 * connect/accept handshake is CAS-FREE (strict single-writer state), so there is NO _InterlockedCompare-
 * Exchange on the BAR. (Mac host uses __sync_* in asb_ivshmem_transport.m.) */
#pragma intrinsic(_InterlockedIncrement)

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "setupapi.lib")
#define ASB_SELECT_NFDS(s) 0
#else
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <linux/vm_sockets.h>
typedef int SOCKET;
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef uint64_t ULONGLONG;
typedef void *LPVOID;
typedef pthread_mutex_t CRITICAL_SECTION;
#define INVALID_SOCKET (-1)
#define ASB_SELECT_NFDS(s) ((s)+1)
#define WINAPI
#define closesocket close
#define MemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define InterlockedIncrement(p) __atomic_add_fetch(p, 1, __ATOMIC_RELAXED)
#define GetCurrentProcessId() getpid()
#define InitializeCriticalSection(p) pthread_mutex_init(p, NULL)
#define EnterCriticalSection(p) pthread_mutex_lock(p)
#define LeaveCriticalSection(p) pthread_mutex_unlock(p)
static ULONGLONG GetTickCount64(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void Sleep(DWORD ms) {
    if (!ms) { sched_yield(); return; }
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}
#endif

/* ================================================================================
 * Backend state.
 * ================================================================================ */
static int            g_is_ivshmem = 0;
static uint8_t       *g_bar = NULL;        /* mapped BAR base (Mac) */
static uint64_t       g_bar_size = 0;
static AsbShmDirectory *g_dir = NULL;

/* ivshmem slot-ownership identity (Mac path only). owner_id = (g_guest_pid<<32)|accept_seq stamps each
 * acceptance so the host pump can tell when a NEW acceptance takes a slot. g_accept_seq is seeded NONZERO
 * at init so a restarted process never reuses a predecessor's owner_id even on guest PID reuse. */
static uint32_t       g_guest_pid = 0;
static volatile LONG  g_accept_seq = 0;

/* ---- Guest liveness beacon (ivshmem). ONE per-process ticker thread bumps the guest_hb word of every
 * live conn ~4Hz, DATA-INDEPENDENTLY, so the host can detect THIS guest process dying (force-kill/crash)
 * even on an idle or read-only channel (audio/clipboard-reader) where there is no I/O to fail. It is the
 * ivshmem analog of the OS-delivered peer death that hvsocket (Win<->Win) and vsock (Mac<->Mac) provide
 * for free. Per-process: each helper only beats the slots IT owns, so each guest_hb word still has exactly
 * one writer (the single-writer-per-word BAR rule holds; a plain `(*p)++` is load/add/store, NOT a BAR
 * atomic). The host keys on the value CHANGING (clock-domain-safe) and only after >=1 observed change, so
 * a legacy guest that never beats is never false-killed. ---- */
#define ASB_HB_TICK_MS   250
#define ASB_HB_MAX_CONNS 64
static CRITICAL_SECTION g_hb_cs;
static int              g_hb_cs_inited = 0;
static struct AsbConn  *g_hb_conns[ASB_HB_MAX_CONNS];
static int              g_hb_count = 0;

/* ---- AF_HYPERV definitions (PC backend), matching agent.c ---- */
#ifdef _WIN32
#define AF_HYPERV 34
typedef struct _SOCKADDR_HV {
    ADDRESS_FAMILY Family;
    USHORT         Reserved;
    GUID           VmId;
    GUID           ServiceId;
} SOCKADDR_HV;
static const GUID HV_GUID_WILDCARD = { 0,0,0,{0,0,0,0,0,0,0,0} };

/* channel -> a5b0cafe-000N-4000-8000-000000000001 (N = channel, low 16 bits). 9P uses a different
 * template on PC (p9copy's make_vsock_guid) — TODO when the PC 9P path is wired; Mac 9P uses the region. */
static GUID hv_service_guid(int channel) {
    GUID g = { 0xa5b0cafe, 0x0000, 0x4000, { 0x80,0x00,0x00,0x00,0x00,0x00,0x00,0x01 } };
    g.Data2 = (unsigned short)channel;
    return g;
}

#endif

/* ================================================================================
 * Handles.
 * ================================================================================ */
struct AsbListener {
    int       channel;
    /* PC */
    SOCKET    sock;
    /* Mac */
    const AsbShmRegionDesc *region;
    const AsbShmRegionLayout *file_layout;
};
struct AsbConn {
    int       channel;
    int       is_ivshmem;
    DWORD     send_timeout_ms;
#ifdef _WIN32
    HANDLE    wait_timer;
#endif
    /* PC */
    SOCKET    sock;
    /* Mac: pointers into the BAR for this slot */
    volatile uint32_t *state;
    volatile uint64_t *owner_id;        /* slot identity (off 8); guest-sole, host reads */
    volatile uint64_t *host_token;      /* off 16; host-sole, guest reads (per-arm handshake nonce) */
    volatile uint64_t *guest_ack;       /* off 24; guest-sole on ch1-7 (echo of accepted host_token) */
    volatile uint64_t *guest_hb;        /* off 40; guest-sole liveness beacon (bumped by the ticker thread) */
    uint64_t my_owner_id;               /* the owner_id WE stamped for this acceptance (C5 close self-check) */
    uint64_t my_host_token;             /* the host_token of the arm WE accepted (C4 data-path disconnect) */
    AsbRing  *g2h; uint8_t *g2h_data;   /* guest writes (send) */
    AsbRing  *h2g; uint8_t *h2g_data;   /* guest reads  (recv) */
    uint32_t g2h_cap, h2g_cap;
};

/* ================================================================================
 * ivshmem helpers.
 * ================================================================================ */
static AsbShmRegionDesc *find_region(int channel) {
    uint32_t i;
    if (!g_dir) return NULL;
    for (i = 0; i < g_dir->n_regions && i < 16; i++)
        if (g_dir->regions[i].channel_id == (uint32_t)channel) return &g_dir->regions[i];
    return NULL;
}

/* Resolve slot index -> the AsbConn ring pointers (host has laid out g2h then h2g, each hdr+cap). */
static void bind_slot(AsbConn *c, const AsbShmRegionDesc *r, uint32_t slot_index, const AsbShmRegionLayout *layout) {
    uint8_t *slot = g_bar + r->offset + (uint64_t)slot_index * r->slot_stride;
    c->state      = (volatile uint32_t *)slot;
    c->owner_id   = (volatile uint64_t *)(slot + ASB_SLOT_OWNER_OFFSET);
    c->host_token = (volatile uint64_t *)(slot + ASB_SLOT_HOST_TOKEN_OFFSET);
    c->guest_ack  = (volatile uint64_t *)(slot + ASB_SLOT_GUEST_ACK_OFFSET);
    c->guest_hb   = (volatile uint64_t *)(slot + ASB_SLOT_GUEST_HB_OFFSET);
    c->g2h      = (AsbRing *)(slot + ASB_SLOT_HDR);
    c->g2h_data = (uint8_t *)c->g2h + ASB_RING_HDR;
    if (layout) { c->g2h_cap = layout->g2h_cap; c->h2g_cap = layout->h2g_cap; }
    c->h2g      = (AsbRing *)(c->g2h_data + (layout ? c->g2h_cap : c->g2h->cap));
    c->h2g_data = (uint8_t *)c->h2g + ASB_RING_HDR;
}

/* owner_id for a fresh acceptance: (pid<<32)|monotonic-seq. The guest is the only writer; the host
 * only ever READS owner_id. */
static uint64_t next_owner_id(void) {
    return ((uint64_t)g_guest_pid << 32) | (uint32_t)InterlockedIncrement(&g_accept_seq);
}

/* Beacon ticker: every ASB_HB_TICK_MS, bump guest_hb for every registered live conn. The increment is a
 * plain load/add/store (single writer per word) — never an ldxr/stxr/casal atomic, which faults on the
 * ivshmem BAR under QEMU+HVF. Runs for the life of the process. */
#ifdef _WIN32
static DWORD WINAPI hb_thread_proc(LPVOID arg) {
#else
static void *hb_thread_proc(void *arg) {
#endif
    (void)arg;
    while (g_hb_cs_inited) {   /* always true post-init; a condition (not for(;;)) keeps the
                                 return reachable so the VDD's /WX build has no C4702. */
        int i;
        Sleep(ASB_HB_TICK_MS);
        EnterCriticalSection(&g_hb_cs);
        for (i = 0; i < g_hb_count; i++) {
            struct AsbConn *c = g_hb_conns[i];
            if (c && c->guest_hb && *c->owner_id == c->my_owner_id &&
                *c->host_token == c->my_host_token && *c->state == ASB_SLOT_ESTABLISHED)
                (*c->guest_hb)++;
        }
        MemoryBarrier();
        LeaveCriticalSection(&g_hb_cs);
    }
    return 0;
}
static void hb_register(struct AsbConn *c) {
    if (!g_hb_cs_inited || !c) return;
    EnterCriticalSection(&g_hb_cs);
    if (g_hb_count < ASB_HB_MAX_CONNS) g_hb_conns[g_hb_count++] = c;
    LeaveCriticalSection(&g_hb_cs);
}
static void hb_unregister(struct AsbConn *c) {
    int i;
    if (!g_hb_cs_inited || !c) return;
    EnterCriticalSection(&g_hb_cs);
    for (i = 0; i < g_hb_count; i++)
        if (g_hb_conns[i] == c) { g_hb_conns[i] = g_hb_conns[--g_hb_count]; break; }
    LeaveCriticalSection(&g_hb_cs);
}

/* No guest startup slot-reclaim. With strict single-writer state the guest never writes `state`
 * on ch1-7, so it cannot reclaim. Host-crash recovery is 100% host-side: the Mac host's
 * connectChannel reclaims a dead host generation's residue via the host_gen word — see
 * asb_ivshmem_transport.m. */

/* SPSC ring: write up to len bytes; returns bytes written (0 if full). Single producer. */
static int ring_write(AsbRing *r, uint8_t *data, uint32_t expected_cap, const void *buf, int len) {
    uint64_t head, tail; uint32_t cap, used, freeb, n, first;
    MemoryBarrier();
    head = r->head; tail = r->tail; cap = r->cap;
    if (expected_cap && (cap != expected_cap || tail - head > expected_cap || len < 0)) return -1;
    used = (uint32_t)(tail - head); freeb = cap - used;
    n = (uint32_t)len < freeb ? (uint32_t)len : freeb;
    if (n == 0) return 0;
    first = cap - (uint32_t)(tail & (cap - 1));            /* bytes until wrap */
    if (first >= n) {
        memcpy(data + (tail & (cap - 1)), buf, n);
    } else {
        memcpy(data + (tail & (cap - 1)), buf, first);
        memcpy(data, (const uint8_t *)buf + first, n - first);
    }
    MemoryBarrier();
    r->tail = tail + n;
    return (int)n;
}

/* SPSC ring: read up to len bytes; returns bytes read (0 if empty). Single consumer. */
static int ring_read(AsbRing *r, uint8_t *data, uint32_t expected_cap, void *buf, int len) {
    uint64_t head, tail; uint32_t cap, used, n, first;
    MemoryBarrier();
    head = r->head; tail = r->tail; cap = r->cap;
    if (expected_cap && (cap != expected_cap || tail - head > expected_cap || len < 0)) return -1;
    used = (uint32_t)(tail - head);
    n = (uint32_t)len < used ? (uint32_t)len : used;
    if (n == 0) return 0;
    /* ACQUIRE. ring_write publishes `tail` with a release barrier AFTER its data memcpy, so the data is
     * globally visible before the new tail. We must mirror that: order our `tail` load (above) BEFORE
     * reading the data below. Without this, on weak memory (ARM64 guest + host) the data read can be
     * speculated ahead of the tail load and return bytes the producer hasn't written yet — silent
     * corruption that only opens while the producer is actively writing (large transfers; SSH then
     * fails with a MAC/padding error). The barrier at the top of this function is NOT sufficient: it
     * precedes the tail load instead of separating the tail load from the data read. */
    MemoryBarrier();
    first = cap - (uint32_t)(head & (cap - 1));
    if (first >= n) {
        memcpy(buf, data + (head & (cap - 1)), n);
    } else {
        memcpy(buf, data + (head & (cap - 1)), first);
        memcpy((uint8_t *)buf + first, data, n - first);
    }
    MemoryBarrier();
    r->head = head + n;
    return (int)n;
}

/* ================================================================================
 * init / backend selection.
 * ================================================================================ */
#ifdef _WIN32
static int open_ivshmem(void) {
    HDEVINFO di; SP_DEVICE_INTERFACE_DATA ifd; SP_DEVICE_INTERFACE_DETAIL_DATA *det;
    DWORD need = 0; HANDLE h; APPSANDBOX_SHM_MAP m; DWORD br = 0;
    di = SetupDiGetClassDevs(&GUID_DEVINTERFACE_APPSANDBOX_SHM, NULL, NULL,
                             DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (di == INVALID_HANDLE_VALUE) return -1;
    ifd.cbSize = sizeof(ifd);
    if (!SetupDiEnumDeviceInterfaces(di, NULL, &GUID_DEVINTERFACE_APPSANDBOX_SHM, 0, &ifd)) return -1;
    SetupDiGetDeviceInterfaceDetail(di, &ifd, NULL, 0, &need, NULL);
    det = (SP_DEVICE_INTERFACE_DETAIL_DATA *)malloc(need);
    if (!det) return -1;
    det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA);
    if (!SetupDiGetDeviceInterfaceDetail(di, &ifd, det, need, NULL, NULL)) { free(det); return -1; }
    h = CreateFile(det->DevicePath, GENERIC_READ | GENERIC_WRITE,
                   FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    free(det);
    if (h == INVALID_HANDLE_VALUE) return -1;
    ZeroMemory(&m, sizeof(m));
    if (!DeviceIoControl(h, IOCTL_APPSANDBOX_SHM_MAP, NULL, 0, &m, sizeof(m), &br, NULL)) return -1;
    g_bar = (uint8_t *)(uintptr_t)m.userVa;
    g_bar_size = m.size;
    g_dir = (AsbShmDirectory *)g_bar;
    if (g_dir->magic != ASB_SHM_DIR_MAGIC) return -1;   /* host hasn't laid out the directory */
    return 0;
}

#else
static int open_ivshmem(void) {
    DIR *devices = opendir("/sys/bus/pci/devices");
    if (!devices) return -1;
    struct dirent *entry;
    while ((entry = readdir(devices))) {
        if (entry->d_name[0] == '.') continue;
        char path[512];
        unsigned vendor=0, device=0;
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor", entry->d_name);
        FILE *file=fopen(path,"r");
        if (!file) continue;
        int ok=fscanf(file,"%x",&vendor); fclose(file);
        if (ok != 1 || vendor != 0x1af4) continue;
        snprintf(path,sizeof(path),"/sys/bus/pci/devices/%s/device",entry->d_name);
        file=fopen(path,"r");
        if (!file) continue;
        ok=fscanf(file,"%x",&device); fclose(file);
        if (ok != 1 || device != 0x1110) continue;
        snprintf(path,sizeof(path),"/sys/bus/pci/devices/%s/resource2_wc",entry->d_name);
        int fd=open(path,O_RDWR|O_CLOEXEC|O_SYNC);
        if (fd < 0) continue;
        struct stat st;
        if (fstat(fd,&st) || st.st_size < 0 || (uint64_t)st.st_size < ASB_SHM_BAR_SIZE) { close(fd); continue; }
        void *map=mmap(NULL,ASB_SHM_BAR_SIZE,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        close(fd);
        if (map == MAP_FAILED) continue;
        AsbShmDirectory snapshot;
        memcpy(&snapshot,map,sizeof(snapshot));
        if (!asb_shm_validate_directory(&snapshot,ASB_SHM_BAR_SIZE)) {
            munmap(map,ASB_SHM_BAR_SIZE);
            continue;
        }
        g_bar=map; g_bar_size=ASB_SHM_BAR_SIZE; g_dir=(AsbShmDirectory *)map;
        closedir(devices);
        return 0;
    }
    closedir(devices);
    return -1;
}
#endif

static int initialize_transport(void) {
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);   /* needed by PC backend + the ssh/9p TCP relays either way */
#endif
    if (open_ivshmem() == 0) {
        g_is_ivshmem = 1;
        g_guest_pid  = (uint32_t)GetCurrentProcessId();
        g_accept_seq = (LONG)(GetTickCount64() & 0x3FFFFFFF);   /* nonzero seed: owner_id unique across PID reuse */
        /* Start the liveness-beacon ticker (one per process). It idles harmlessly until a conn registers. */
#ifdef _WIN32
        InitializeCriticalSection(&g_hb_cs);
        g_hb_cs_inited = 1;
        { HANDLE t = CreateThread(NULL, 0, hb_thread_proc, NULL, 0, NULL); if (t) CloseHandle(t); }
#else
        pthread_t t;
        if (pthread_mutex_init(&g_hb_cs, NULL) != 0) goto failed;
        g_hb_cs_inited = 1;
        if (pthread_create(&t, NULL, hb_thread_proc, NULL) != 0) {
            g_hb_cs_inited = 0;
            pthread_mutex_destroy(&g_hb_cs);
            goto failed;
        }
        pthread_detach(t);
#endif
        return 0;
    }
    g_is_ivshmem = 0;                   /* default: AF_HYPERV */
    return 0;
#ifndef _WIN32
failed:
    munmap(g_bar, g_bar_size);
    g_bar = NULL;
    g_dir = NULL;
    g_bar_size = 0;
    g_is_ivshmem = 0;
    return -1;
#endif
}

#ifdef _WIN32
int asb_transport_init(void) {
    static int inited = 0;
    if (inited) return 0;
    inited = 1;
    return initialize_transport();
}
#else
static pthread_once_t transport_once = PTHREAD_ONCE_INIT;
static int transport_result = -1;

static void initialize_transport_once(void) {
    transport_result = initialize_transport();
}

int asb_transport_init(void) {
    return pthread_once(&transport_once, initialize_transport_once) == 0 ? transport_result : -1;
}
#endif

int asb_transport_is_ivshmem(void) { return g_is_ivshmem; }

/* ================================================================================
 * Stream API.
 * ================================================================================ */
AsbListener *asb_listen(int channel) {
    AsbListener *l = (AsbListener *)calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->channel = channel;
    l->sock = INVALID_SOCKET;
    if (g_is_ivshmem) {
        if (channel == ASB_CH_FILES) {
            AsbShmDirectory snapshot;
            if (g_bar_size < sizeof(snapshot)) { free(l); return NULL; }
            memcpy(&snapshot, g_dir, sizeof(snapshot));
            l->file_layout = asb_shm_region_for_channel(ASB_CH_FILES, asb_shm_validate_directory(&snapshot, g_bar_size));
            if (l->file_layout) l->region = &l->file_layout->region;
        } else l->region = find_region(channel);
        if (!l->region) { free(l); return NULL; }
        return l;   /* no startup reclaim: host-side host_gen residue reclaim handles host-crash recovery */
    }
    {   /* PC: socket + bind(GUID) + listen. Retry bind 10x/500ms — matches the channel
           EXEs' original behaviour (the service GUID can be briefly held after a respawn). */
#ifdef _WIN32
        SOCKADDR_HV addr; int tries; int bound = 0;
        l->sock = socket(AF_HYPERV, SOCK_STREAM, 1);
        if (l->sock == INVALID_SOCKET) { free(l); return NULL; }
        memset(&addr, 0, sizeof(addr));
        addr.Family = AF_HYPERV; addr.VmId = HV_GUID_WILDCARD; addr.ServiceId = hv_service_guid(channel);
        for (tries = 0; tries < 10; tries++) {
            if (bind(l->sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) { bound = 1; break; }
            Sleep(500);
        }
        if (!bound || listen(l->sock, 4) != 0) {
            closesocket(l->sock); free(l); return NULL;
        }
#else
        struct sockaddr_vm addr = {.svm_family=AF_VSOCK,.svm_cid=VMADDR_CID_ANY,.svm_port=(unsigned)channel};
        l->sock = socket(AF_VSOCK,SOCK_STREAM|SOCK_CLOEXEC,0);
        if (l->sock < 0 || bind(l->sock,(struct sockaddr *)&addr,sizeof(addr)) || listen(l->sock,4)) {
            if (l->sock >= 0) close(l->sock);
            free(l); return NULL;
        }
#endif
        return l;
    }
}

AsbConn *asb_accept(AsbListener *l, int timeout_ms) {
    if (!l) return NULL;
    if (g_is_ivshmem) {
        /* CAS-FREE accept (strict single-writer state). The HOST owns `state`; the guest signals
           acceptance by echoing host_token into guest_ack (guest-sole), then WAITS for the host to
           publish ESTABLISHED. The guest NEVER writes `state`, so there is no two-writer clobber and no
           hardware atomic is needed (atomics fault on the ivshmem BAR under QEMU+HVF). */
        ULONGLONG started = GetTickCount64();
        for (;;) {
            uint32_t s;
            for (s = 0; s < l->region->n_slots; s++) {
                AsbConn tmp; uint32_t st; uint64_t tok, ack;
                memset(&tmp, 0, sizeof(tmp));
                bind_slot(&tmp, l->region, s, l->file_layout);
                MemoryBarrier();
                st = *tmp.state; tok = *tmp.host_token; ack = *tmp.guest_ack;
                if (st == ASB_SLOT_CONNECTING && tok != 0 && ack != tok) {   /* a FRESH offer we have not acked */
                    ULONGLONG accepted = GetTickCount64();
                    uint64_t oid = next_owner_id();
                    *tmp.owner_id  = oid;  MemoryBarrier();   /* (a) publish identity (guest-sole) */
                    *tmp.guest_ack = tok;  MemoryBarrier();   /* (b) accept THIS arm (guest-sole) */
                    for (;;) {                                /* wait for the host to publish ESTABLISHED */
                        uint32_t st2; uint64_t tok2;
                        MemoryBarrier();
                        st2 = *tmp.state; tok2 = *tmp.host_token;
                        if (*tmp.owner_id != oid) break;
                        if (st2 == ASB_SLOT_ESTABLISHED && tok2 == tok) {
                            AsbConn *c = (AsbConn *)calloc(1, sizeof(*c));
                            if (!c) {
                                if (*tmp.owner_id == oid && *tmp.host_token == tok) {
                                    *tmp.owner_id = next_owner_id(); MemoryBarrier();
                                }
                                return NULL;
                            }
                            *c = tmp; c->channel = l->channel; c->is_ivshmem = 1;
                            c->my_owner_id = oid; c->my_host_token = tok;
#ifdef _WIN32
                            if (c->channel == ASB_CH_INPUT || c->channel == ASB_CH_9P)
                                c->wait_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                                      TIMER_MODIFY_STATE | SYNCHRONIZE);
#endif
                            MemoryBarrier();
                            hb_register(c);   /* begin beating this slot's liveness word */
                            return c;
                        }
                        /* host re-armed (new token), released (FREE), or reclaimed (CLOSED/CLOSING) under
                           us: abandon — we never wrote `state`, so there is nothing to undo. */
                        if (tok2 != tok || st2 == ASB_SLOT_FREE ||
                            st2 == ASB_SLOT_CLOSED || st2 == ASB_SLOT_CLOSING) break;
                        if (GetTickCount64() - accepted >= ACCEPT_EST_WAIT_MS) break;
                        Sleep(1);
                    }
                }
            }
            if (timeout_ms >= 0 && GetTickCount64() - started >= (ULONGLONG)timeout_ms) return NULL;
            Sleep(1);
        }
    }
    {   /* PC: select + accept */
        fd_set fds; struct timeval tv; SOCKET cs;
        FD_ZERO(&fds); FD_SET(l->sock, &fds);
        tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
        if (select(ASB_SELECT_NFDS(l->sock), &fds, NULL, NULL, timeout_ms < 0 ? NULL : &tv) <= 0) return NULL;
        cs = accept(l->sock, NULL, NULL);
        if (cs == INVALID_SOCKET) return NULL;
        { AsbConn *c = (AsbConn *)calloc(1, sizeof(*c)); if (!c) { closesocket(cs); return NULL; } c->channel = l->channel; c->sock = cs; return c; }
    }
}

AsbConn *asb_connect(int channel) {   /* guest connects out (9P) */
    if (g_is_ivshmem) {
        if (channel == ASB_CH_FILES) return NULL;
        AsbListener *listener = asb_listen(channel);
        AsbConn *connection;
        if (!listener) return NULL;
        connection = asb_accept(listener, 5000);
        asb_close_listener(listener);
        return connection;
    }
    {   /* PC: socket + connect (VmId=parent for guest->host) — 9P template TODO from p9copy.c */
        return NULL;
    }
}

unsigned long long asb_conn_socket_u64(AsbConn *c) {
    if (!c || c->is_ivshmem) return ~0ull;   /* INVALID_SOCKET — no PC socket */
    return (unsigned long long)c->sock;
}

int asb_send(AsbConn *c, const void *buf, int len) {
    if (!c) return -1;
    if (c->is_ivshmem) {
        int off = 0;
        ULONGLONG progress = c->send_timeout_ms ? GetTickCount64() : 0;
        while (off < len) {
            int n;
            if (c->send_timeout_ms && GetTickCount64() - progress >= c->send_timeout_ms)
                return off ? off : -1;
            MemoryBarrier();
            if (*c->state != ASB_SLOT_ESTABLISHED ||
                *c->owner_id != c->my_owner_id ||
                (c->my_host_token != 0 && *c->host_token != c->my_host_token)) return off ? off : -1;
            n = ring_write(c->g2h, c->g2h_data, c->g2h_cap, (const uint8_t *)buf + off, len - off);
            if (n < 0) return off ? off : -1;
            if (n > 0) {
                off += n;
            } else {
                Sleep(0);
            }
        }
        return off;
    }
    {   /* PC: loop until all bytes are sent (a single send() can return < len on a
           stream socket) — preserves the original send_all() behaviour. */
        int off = 0;
        ULONGLONG started = c->send_timeout_ms ? GetTickCount64() : 0;
        while (off < len) {
            if (c->send_timeout_ms && GetTickCount64() - started >= c->send_timeout_ms)
                return off ? off : -1;
            int n = send(c->sock, (const char *)buf + off, len - off, 0);
            if (n <= 0) return off ? off : n;
            off += n;
        }
        return off;
    }
}

#ifdef _WIN32
static void wait_for_ring(AsbConn *c, unsigned microseconds) {
    if (c->wait_timer) {
        LARGE_INTEGER due;
        due.QuadPart = -10LL * microseconds;
        if (SetWaitableTimer(c->wait_timer, &due, 0, NULL, NULL, FALSE) &&
            WaitForSingleObject(c->wait_timer, INFINITE) != WAIT_FAILED)
            return;
    }
    Sleep(1);
}
#endif

int asb_recv(AsbConn *c, void *buf, int len) {
    if (!c) return -1;
    if (c->is_ivshmem) {
        int spins = 0;
        for (;;) {
            int n;
            MemoryBarrier();
            if (*c->owner_id != c->my_owner_id ||
                (c->my_host_token != 0 && *c->host_token != c->my_host_token)) return 0;
            n = ring_read(c->h2g, c->h2g_data, c->h2g_cap, buf, len);
            if (n < 0) return -1;
            if (n > 0) return n;             /* drain any buffered data before reporting EOF */
            MemoryBarrier();
            /* Connector closed or re-armed the slot (left ESTABLISHED, or new host_token) -> EOF (C4). */
            if (*c->state != ASB_SLOT_ESTABLISHED) return 0;
#ifdef _WIN32
            if (c->channel == ASB_CH_INPUT) {
                if (spins < 32) { spins++; wait_for_ring(c, 1000); }
                else Sleep(1);
                continue;
            }
#endif
            /* Empty ring: spin-yield briefly so an actively-streaming producer keeps full
               throughput / low latency, then fall back to Sleep(1) once the ring stays
               empty — so an idle receiver (e.g. input/clipboard blocking while the host
               viewer is open) does not peg a CPU core. The spin window resets per call, so
               a steady transfer (ring rarely empties) is unaffected. ivshmem-only; the PC
               recv() path below is byte-for-byte unchanged (Windows-to-Windows untouched). */
            if (spins < 2000) { spins++; Sleep(0); }
            else Sleep(1);
        }
    }
    return recv(c->sock, (char *)buf, len, 0);
}

int asb_poll(AsbConn *c, int timeout_ms) {
    if (!c) return -1;
    if (c->is_ivshmem) {
        ULONGLONG started = GetTickCount64();
        for (;;) {
            MemoryBarrier();
            if (*c->owner_id != c->my_owner_id ||
                *c->host_token != c->my_host_token) return -1;
            if (c->h2g->tail != c->h2g->head) return 1;       /* inbound bytes available */
            if (*c->state != ASB_SLOT_ESTABLISHED) return -1;
            if (timeout_ms >= 0 && GetTickCount64() - started >= (ULONGLONG)timeout_ms) return 0;
#ifdef _WIN32
            if (c->channel == ASB_CH_9P) {
                wait_for_ring(c, 250);
                continue;
            }
#endif
            Sleep(1);
        }
    }
    {   /* PC: select on the socket */
        fd_set f; struct timeval tv;
        FD_ZERO(&f); FD_SET(c->sock, &f);
        tv.tv_sec = timeout_ms / 1000; tv.tv_usec = (timeout_ms % 1000) * 1000;
        return select(ASB_SELECT_NFDS(c->sock), &f, NULL, NULL, timeout_ms < 0 ? NULL : &tv);
    }
}

void asb_set_timeout(AsbConn *c, int recv_ms, int send_ms) {
    if (!c) return;
    c->send_timeout_ms = send_ms > 0 ? (DWORD)send_ms : 0;
    if (c->is_ivshmem) {
        return;
    }
#ifdef _WIN32
    setsockopt(c->sock, SOL_SOCKET, SO_RCVTIMEO, (char *)&recv_ms, sizeof(recv_ms));
    setsockopt(c->sock, SOL_SOCKET, SO_SNDTIMEO, (char *)&send_ms, sizeof(send_ms));
#else
    struct timeval receive={recv_ms/1000,(recv_ms%1000)*1000};
    struct timeval transmit={send_ms/1000,(send_ms%1000)*1000};
    setsockopt(c->sock,SOL_SOCKET,SO_RCVTIMEO,&receive,sizeof(receive));
    setsockopt(c->sock,SOL_SOCKET,SO_SNDTIMEO,&transmit,sizeof(transmit));
#endif
}

void asb_close(AsbConn *c) {
    if (!c) return;
    hb_unregister(c);   /* stop beating before we tear the slot down (no-op if never registered) */
    if (c->is_ivshmem) {
        MemoryBarrier();
        if (c->owner_id && c->state && *c->state == ASB_SLOT_ESTABLISHED &&
            *c->owner_id == c->my_owner_id && *c->host_token == c->my_host_token) {
            *c->owner_id = next_owner_id(); MemoryBarrier();
        }
    }
    else if (c->sock != INVALID_SOCKET) closesocket(c->sock);
#ifdef _WIN32
    if (c->wait_timer) CloseHandle(c->wait_timer);
#endif
    free(c);
}

void asb_close_listener(AsbListener *l) {
    if (!l) return;
    if (!g_is_ivshmem && l->sock != INVALID_SOCKET) closesocket(l->sock);
    free(l);
}

void asb_abandon(AsbConn *c) {
    /* Free the wrapper only; leave the slot/socket untouched (the new owner controls it now). */
    if (!c) return;
    hb_unregister(c);   /* this wrapper is dead; the new owner registers its own conn */
#ifdef _WIN32
    if (c->wait_timer) CloseHandle(c->wait_timer);
#endif
    free(c);
}

void asb_stream_reset(AsbConn *c) {
    /* No-op under strict single-writer state. A host reattach is a genuine re-accept: the host arms a
       new host_token and ZEROES both rings before the guest's asb_accept (which captures a fresh
       owner_id + host_token). The guest must NOT write `state` on ch1-7, and the ring is already at
       offset 0 from the host's arm, so there is nothing to reset here. The VDD's bSentFullFrame=FALSE
       on the new connection already emits one full frame (correct on a real reattach, not a bounce). */
    (void)c;
}

/* ---- newline-framed helpers (== recv_line/send_line in agent.c) ---- */
int asb_recv_line(AsbConn *c, char *buf, int buf_size) {
    int pos = 0;
    while (pos < buf_size - 1) {
        char ch; int n = asb_recv(c, &ch, 1);
        if (n <= 0) return n;
        if (ch == '\n') break;
        if (ch != '\r') buf[pos++] = ch;
    }
    buf[pos] = '\0';
    return pos;
}
int asb_send_line(AsbConn *c, const char *msg) {
    int len = (int)strlen(msg), n = asb_send(c, msg, len);
    if (n > 0) n = asb_send(c, "\n", 1);
    return n;
}

/* ---- VDD frame channel (ch2): guest writes BGRA into the frame region; host polls produced_seq ----
 * Layout: AsbFrameRegion header (1 page) + n_buffers frame buffers. Double-buffer so the guest writes
 * buffer N+1 while the host reads N. The guest declares the format (width/height) in the header. */
#define ASB_FRAME_MAGIC 0x52465341u   /* 'ASFR' — matches VDD_FRAME_MAGIC */
struct AsbFrame {
    AsbFrameRegion *fr;
    uint8_t        *base;
    uint32_t        n_buffers;
    uint64_t        buf_stride;
    int             back;             /* buffer index currently handed out for writing */
};

AsbFrame *asb_frame_open(int width, int height, int n_buffers) {
    AsbShmRegionDesc *r;
    AsbFrame *f;
    uint64_t hdr_sz, buf_stride;
    if (!g_is_ivshmem) return NULL;                 /* PC keeps the ch2 hvsocket (VDD's existing path) */
    r = find_region(ASB_CH_DISPLAY);
    if (!r || !(r->flags & ASB_REGION_FRAME)) return NULL;
    if (n_buffers < 2) n_buffers = 2;
    buf_stride = (uint64_t)width * (uint64_t)height * 4ull;
    buf_stride = (buf_stride + 4095ull) & ~4095ull; /* page-align each buffer */
    hdr_sz = 4096ull;
    if (hdr_sz + (uint64_t)n_buffers * buf_stride > r->size) {
        n_buffers = (int)((r->size - hdr_sz) / buf_stride);
        if (n_buffers < 1) return NULL;
    }
    f = (AsbFrame *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->base = g_bar + r->offset;
    f->fr   = (AsbFrameRegion *)f->base;
    f->n_buffers = (uint32_t)n_buffers;
    f->buf_stride = buf_stride;
    f->back = 0;
    f->fr->n_buffers = (uint32_t)n_buffers;
    f->fr->width = (uint32_t)width; f->fr->height = (uint32_t)height;
    f->fr->stride = (uint32_t)width * 4u; f->fr->format = 0; /* BGRA8 */
    f->fr->buffers_offset = hdr_sz; f->fr->buffer_stride = buf_stride;
    f->fr->consumed_seq = 0; f->fr->active_buffer = 0; f->fr->dirty_rect_count = 0;
    /* Cursor area right after the buffers, if it fits. */
    {
        uint64_t cur_off = hdr_sz + (uint64_t)n_buffers * buf_stride;
        if (cur_off + ASB_CURSOR_AREA <= r->size) {
            AsbCursor *cur = (AsbCursor *)(f->base + cur_off);
            memset(cur, 0, sizeof(*cur));
            cur->magic = ASB_CURSOR_MAGIC;
            f->fr->cursor_offset = cur_off;
        } else {
            f->fr->cursor_offset = 0;
        }
    }
    MemoryBarrier();
    f->fr->produced_seq = 0;
    f->fr->magic = ASB_FRAME_MAGIC;                 /* publish header last */
    MemoryBarrier();
    return f;
}

void *asb_frame_back_buffer(AsbFrame *f) {
    if (!f) return NULL;
    f->back = (int)((f->fr->active_buffer + 1) % f->n_buffers);   /* the buffer the host isn't reading */
    return f->base + f->fr->buffers_offset + (uint64_t)f->back * f->buf_stride;
}

void asb_frame_publish(AsbFrame *f) {
    if (!f) return;
    MemoryBarrier();
    f->fr->active_buffer = (uint32_t)f->back;
    MemoryBarrier();
    f->fr->produced_seq++;                          /* host polls this */
    MemoryBarrier();
}

void asb_frame_close(AsbFrame *f) { free(f); }

void *asb_frame_cursor(AsbFrame *f) {
    if (!f || !f->fr->cursor_offset) return NULL;
    return f->base + f->fr->cursor_offset;
}

/* ================================================================================
 * Raw region access for simple one-directional ring channels (e.g. input).
 * ================================================================================ */
void *asb_transport_region_base(int channel_id) {
    AsbShmRegionDesc *r;
    if (!g_is_ivshmem || !g_bar) return NULL;
    r = find_region(channel_id);
    if (!r) return NULL;
    return g_bar + r->offset;
}

int asb_ring_drain(void *region_base, void *buf, int len) {
    AsbRing *r = (AsbRing *)region_base;
    if (!region_base) return 0;
    return ring_read(r, (uint8_t *)region_base + sizeof(AsbRing), 0, buf, len);
}

#ifndef _WIN32
#include <sys/un.h>
#include <poll.h>

struct AsbPosixBridge {
    AsbConn *conn;
    int fd;
};

struct AsbPosixListener {
    int channel, fd;
    AsbListener *listener;
    struct sockaddr_un address;
    struct AsbPosixListener *next;
};

static pthread_mutex_t posix_listeners_lock = PTHREAD_MUTEX_INITIALIZER;
static struct AsbPosixListener *posix_listeners;
static char posix_directory[] = "/tmp/asb-ivshmem-XXXXXX";

static void posix_transport_cleanup(void) {
    for (struct AsbPosixListener *listener = posix_listeners; listener; listener = listener->next)
        unlink(listener->address.sun_path);
    if (posix_listeners) rmdir(posix_directory);
}

static void *posix_bridge_thread(void *opaque) {
    struct AsbPosixBridge *bridge=opaque;
    AsbConn *conn=bridge->conn;
    int fd=bridge->fd;
    free(bridge);
    int flags=fcntl(fd,F_GETFL);
    if (flags<0 || fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0) goto done;
    asb_set_timeout(conn,0,10);
    uint8_t inbound[65536],outbound[65536];
    int in_size=0,in_offset=0,out_size=0,out_offset=0;
    for (;;) {
        int progress=0;
        if (in_offset==in_size) {
            in_offset=in_size=0;
            int ready=asb_poll(conn,0);
            if (ready<0) break;
            if (ready>0) {
                in_size=asb_recv(conn,inbound,sizeof(inbound));
                if (in_size<=0) break;
                progress=1;
            }
        }
        if (in_offset<in_size) {
            ssize_t n=send(fd,inbound+in_offset,(size_t)(in_size-in_offset),MSG_NOSIGNAL);
            if (n>0) { in_offset+=(int)n; progress=1; }
            else if (!n || (errno!=EAGAIN && errno!=EINTR)) break;
        }
        if (out_offset==out_size) {
            out_offset=out_size=0;
            ssize_t n=recv(fd,outbound,sizeof(outbound),0);
            if (n>0) { out_size=(int)n; progress=1; }
            else if (!n || (errno!=EAGAIN && errno!=EINTR)) break;
        }
        if (out_offset<out_size) {
            int n=asb_send(conn,outbound+out_offset,out_size-out_offset);
            if (n>0) { out_offset+=n; progress=1; }
            else if (asb_poll(conn,0)<0) break;
        }
        if (!progress) {
            struct pollfd wait={.fd=fd,.events=(out_offset==out_size?POLLIN:0)|
                (in_offset<in_size?POLLOUT:0)};
            if (poll(&wait,1,1)<0 && errno!=EINTR) break;
            if (wait.revents&(POLLERR|POLLNVAL)) break;
        }
    }
done:
    shutdown(fd,SHUT_RDWR);
    close(fd);
    asb_close(conn);
    return NULL;
}

static void *posix_listener_thread(void *opaque) {
    struct AsbPosixListener *listener=opaque;
    for (;;) {
        AsbConn *conn=asb_accept(listener->listener,1000);
        if (!conn) continue;
        int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
        if (fd<0 || connect(fd,(struct sockaddr *)&listener->address,sizeof(listener->address))) {
            if (fd>=0) close(fd);
            asb_close(conn);
            continue;
        }
        struct AsbPosixBridge *bridge=malloc(sizeof(*bridge));
        pthread_t thread;
        if (!bridge) { close(fd); asb_close(conn); continue; }
        bridge->conn=conn; bridge->fd=fd;
        if (pthread_create(&thread,NULL,posix_bridge_thread,bridge)) {
            free(bridge); close(fd); asb_close(conn); continue;
        }
        pthread_detach(thread);
    }
    return NULL;
}

int asb_posix_listen(int channel) {
    if (asb_transport_init() != 0) return -1;
    if (!asb_transport_is_ivshmem()) {
        AsbListener *listener=asb_listen(channel);
        if (!listener) return -1;
        int fd=listener->sock;
        free(listener);
        return fd;
    }
    pthread_mutex_lock(&posix_listeners_lock);
    int result=-1;
    for (struct AsbPosixListener *l=posix_listeners;l;l=l->next) {
        if (l->channel==channel) { result=fcntl(l->fd,F_DUPFD_CLOEXEC,5); goto done; }
    }
    if (!posix_listeners && !mkdtemp(posix_directory)) goto done;
    struct AsbPosixListener *l=calloc(1,sizeof(*l));
    if (!l) goto done;
    l->fd=-1;
    l->channel=channel;
    l->listener=asb_listen(channel);
    l->address.sun_family=AF_UNIX;
    int length=snprintf(l->address.sun_path,sizeof(l->address.sun_path),"%s/%u",posix_directory,(unsigned)channel);
    if (!l->listener || length<0 || (size_t)length>=sizeof(l->address.sun_path)) goto fail;
    l->fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);
    if (l->fd<0 || bind(l->fd,(struct sockaddr *)&l->address,sizeof(l->address)) || listen(l->fd,4)) goto fail;
    pthread_t thread;
    result=fcntl(l->fd,F_DUPFD_CLOEXEC,5);
    if (result<0 || pthread_create(&thread,NULL,posix_listener_thread,l)) {
        if (result>=0) close(result);
        result=-1;
        goto fail;
    }
    pthread_detach(thread);
    if (!posix_listeners) atexit(posix_transport_cleanup);
    l->next=posix_listeners;
    posix_listeners=l;
    goto done;
fail:
    if (l->fd>=0) close(l->fd);
    if (l->address.sun_path[0]) unlink(l->address.sun_path);
    asb_close_listener(l->listener);
    free(l);
    if (!posix_listeners) {
        rmdir(posix_directory);
        memcpy(posix_directory,"/tmp/asb-ivshmem-XXXXXX",sizeof(posix_directory));
    }
done:
    pthread_mutex_unlock(&posix_listeners_lock);
    return result;
}
#endif
