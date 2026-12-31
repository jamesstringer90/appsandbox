#pragma once
#include "api_json.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "input_router.h"

typedef struct {
    uint32_t type;
    int x,y,width,height,button,delta,scan,down,extended;
    InputPacket pad;
    wchar_t *text;
} AsbApiInputAction;

#define ASB_API_CLICK 100u
#define ASB_API_TEXT 101u
uint32_t asb_api_parse_input(const ApiJson *,AsbApiInputAction actions[128],int *count,int allow_unicode);
typedef struct {
    uint32_t (*send)(void *,const InputPacket *);
    uint32_t (*text)(void *,uint32_t);
    uint32_t (*barrier)(void *,int);
    void (*sleep)(unsigned);
    int session_unicode;
} AsbApiInputOps;
uint32_t asb_api_input_devices(const AsbApiInputAction *,int);
int asb_api_gamepads_json(const AsbGamepadStatus *,char *,size_t);
uint32_t asb_api_perform_input(const AsbApiInputAction *,int,void *,const AsbApiInputOps *);

#define ASB_API_BODY_MAX 65535
#define ASB_API_DEFAULT_PORT 51152
#define ASB_API_MIN_RAM_MB 4096
#define ASB_API_DEFAULT_RAM_MAX_MB 12288
#define ASB_API_MIN_HDD_GB 64
#define ASB_API_MIN_LINUX_HDD_GB 40
#define ASB_API_DEFAULT_HDD_GB 64
#define ASB_API_DEFAULT_CPU_CORES 4
#define ASB_API_DEFAULT_NETWORK_MODE 1

static inline unsigned asb_api_default_ram_mb(uint64_t host_ram_mb)
{
    uint64_t ram=host_ram_mb/2;
    if (ram>ASB_API_DEFAULT_RAM_MAX_MB) ram=ASB_API_DEFAULT_RAM_MAX_MB;
    if (ram<ASB_API_MIN_RAM_MB) ram=ASB_API_MIN_RAM_MB;
    return (unsigned)(ram-ram%2);
}

static inline const char *asb_api_validate_ram_mb(int ram_mb)
{
    if (ram_mb<ASB_API_MIN_RAM_MB) return "RAM must be at least 4096 MB.";
    if (ram_mb%2) return "RAM must be 2 MB-aligned (an even number of MB).";
    return NULL;
}

static inline const char *asb_api_validate_hdd_gb(int hdd_gb,int linux_guest)
{
    if (linux_guest) return hdd_gb<ASB_API_MIN_LINUX_HDD_GB?"Disk size must be at least 40 GB.":NULL;
    return hdd_gb<ASB_API_MIN_HDD_GB?"Disk size must be at least 64 GB.":NULL;
}

#define ASB_GRID_FULLSCREEN_CONFLICT "Use grid_fullscreen or leave Swarm Manager before making an individual viewer fullscreen."

static inline const char *asb_api_validate_display_options(int has_monitor,int has_fullscreen,int has_hdr)
{
    if (!has_monitor && !has_fullscreen && !has_hdr)
        return "provide fullscreen, hdrEnabled or automaticallyDisableExtraDisplays as booleans";
    if (has_monitor && has_hdr)
        return "send hdrEnabled and automaticallyDisableExtraDisplays in separate requests";
    return NULL;
}

typedef struct {
    const wchar_t *id,*backend,*name;
    const char *backend_utf8;
    int linux_guest, mac_only;
} AsbApiGuestOs;

static inline const AsbApiGuestOs *asb_api_guest_os(const wchar_t *os_type)
{
    static const AsbApiGuestOs types[]={
        {L"windows11",L"Windows",L"Windows 11","Windows",0,0},
        {L"ubuntu2604lts",L"Linux",L"Ubuntu 26.04 LTS","Linux",1,0},
        {L"omarchy",L"Omarchy",L"Omarchy 4.6.x","Omarchy",1,0},
        {L"macos27",L"macOS",L"macOS 27","macOS",0,1}
    };
    if (!os_type) return NULL;
    for (unsigned i=0;i<sizeof(types)/sizeof(*types);++i) {
        const wchar_t *aliases[]={types[i].id,types[i].backend};
        for (unsigned j=0;j<2;++j) {
            const wchar_t *a=os_type,*b=aliases[j];
            for (;;) {
                wchar_t left=*a++,right=*b++;
                if (left>=L'A' && left<=L'Z') left+=L'a'-L'A';
                if (right>=L'A' && right<=L'Z') right+=L'a'-L'A';
                if (left!=right) break;
                if (!left) return &types[i];
            }
        }
    }
    return NULL;
}

static inline const AsbApiGuestOs *asb_api_guest_os_utf8(const char *os_type)
{
    wchar_t wide[32];unsigned i=0;
    if (!os_type) return NULL;
    for (;i<31 && os_type[i];++i) {
        if ((unsigned char)os_type[i]>127) return NULL;
        wide[i]=(unsigned char)os_type[i];
    }
    if (os_type[i]) return NULL;
    wide[i]=0;return asb_api_guest_os(wide);
}

static inline int asb_api_is_linux(const wchar_t *os_type)
{
    const AsbApiGuestOs *guest=asb_api_guest_os(os_type);
    return guest && guest->linux_guest;
}

static inline int asb_api_is_linux_utf8(const char *os_type)
{
    const AsbApiGuestOs *guest=asb_api_guest_os_utf8(os_type);
    return guest && guest->linux_guest;
}

static inline const wchar_t *asb_api_guest_os_type(const wchar_t *os_type)
{
    const AsbApiGuestOs *guest=asb_api_guest_os(os_type);
    return guest?guest->id:os_type;
}

static inline const wchar_t *asb_api_guest_os_name(const wchar_t *os_type)
{
    const AsbApiGuestOs *guest=asb_api_guest_os(os_type);
    return guest?guest->name:os_type;
}

static inline const char *asb_image_progress_step(const char *step, int *kbps, int *eta)
{
    int rate, seconds;
#ifdef _WIN32
    int fields = sscanf_s(step, "Downloading image:%d:%d", &rate, &seconds);
#else
    int fields = sscanf(step, "Downloading image:%d:%d", &rate, &seconds);
#endif
    *kbps = fields == 2 ? rate : 0;
    *eta = fields == 2 ? seconds : 0;
    return fields == 2 ? "Downloading image" : step;
}

#ifdef _WIN32
#define ASB_STAGE_TEXT(s) L##s
#define ASB_STAGE_MATCH(s) (wcscmp(step, L##s) == 0)
static inline const wchar_t *asb_api_image_stage(int building, const wchar_t *step)
#else
#define ASB_STAGE_TEXT(s) s
#define ASB_STAGE_MATCH(s) (strcmp(step, s) == 0)
static inline const char *asb_api_image_stage(int building, const char *step)
#endif
{
    if (building) {
        if (ASB_STAGE_MATCH("Downloading image") || ASB_STAGE_MATCH("Download resuming")) return ASB_STAGE_TEXT("downloading");
        if (ASB_STAGE_MATCH("Download queued")) return ASB_STAGE_TEXT("queued");
        if (ASB_STAGE_MATCH("Download reconnecting")) return ASB_STAGE_TEXT("reconnecting");
        if (ASB_STAGE_MATCH("Verifying image")) return ASB_STAGE_TEXT("verifying");
        if (ASB_STAGE_MATCH("Checking image")) return ASB_STAGE_TEXT("checking");
    }
    return ASB_STAGE_TEXT("");
}
#undef ASB_STAGE_MATCH
#undef ASB_STAGE_TEXT

int asb_api_validate_body(const wchar_t *body);
void asb_api_log_endpoints(unsigned port);
static inline int asb_api_parse_port(const wchar_t *value)
{
    unsigned port=0;
    if (!value || !*value) return 0;
    for (;*value;++value) {
        if (*value<L'0' || *value>L'9') return 0;
        port=port*10+(unsigned)(*value-L'0');
        if (port>65535) return 0;
    }
    return (int)port;
}

int asb_api_validate_grid(const wchar_t *settings,const wchar_t *state);
int asb_api_validate_request(const char *method,const char *path,const wchar_t *body);
char *asb_api_error_json(const char *code,const char *message);
struct AsbSshInfo;
char *asb_api_ssh_list_json(const struct AsbSshInfo *sessions,int count);
typedef struct { int status;const char *code,*message; } AsbApiOperationError;
AsbApiOperationError asb_api_operation_error(uint32_t error,int input_operation);
int asb_api_validate_start(const wchar_t *body);
int asb_api_validate_start_options(int snapshot,int branch,int named_branch);
const wchar_t *asb_api_headless_route(const char *method,const wchar_t *path,uint64_t *session_id);
int asb_api_snapshot_route(const char *method,const wchar_t *path,int *snapshot,int *branch);
const char *asb_api_capabilities_json(int windows_host);
uint32_t asb_api_guest_support(int windows_host,const wchar_t *os_type,int is_template);
const char *asb_api_vm_fields_json(void);
