#pragma once
#include "api_json.h"
#include "asb_types.h"
#include "api_operations.h"
#include <stdint.h>
#include "input_router.h"

typedef struct {
    uint32_t type;
    int x,y,width,height,button,delta,scan,down,extended;
    InputPacket pad;
    wchar_t *text;
} AsbApiInputAction;

#define ASB_INPUT_BARRIER_TIMEOUT_MS 10000
#define ASB_INPUT_WAIT_POLL_MS 50
#define ASB_INPUT_CLICK_MS 40
#define ASB_INPUT_CHARACTER_MS 20
#define ASB_INPUT_BARRIER_CHARS 32
#define ASB_INPUT_DIMENSION_MIN 2
#define ASB_API_CLICK 100u
#define ASB_API_TEXT 101u
typedef struct {
    int count;
    uint32_t devices;
    AsbApiInputAction actions[ASB_INPUT_ACTIONS_MAX];
} AsbApiInputBatch;
void asb_api_free_input(AsbApiInputBatch *);
typedef struct {
    uint32_t (*send)(void *,const InputPacket *);
    uint32_t (*text)(void *,uint32_t);
    uint32_t (*barrier)(void *,int);
    void (*sleep)(unsigned);
} AsbApiInputOps;
typedef struct {
    uint64_t id;
    const char *name,*identity,*vendor,*model,*purpose;
    uint32_t flags,x,y;
    int64_t generation,work_id;
    const AsbGamepadStatus *gamepads;
    int open,focused;
} AsbApiInputStatus;
char *asb_api_input_json(const AsbApiInputStatus *,int handled,int native);
uint32_t asb_api_perform_input(const AsbApiInputBatch *,void *,const AsbApiInputOps *);

#define ASB_API_VERSION "v1"
#define ASB_API_BODY_MAX 65535
#define ASB_API_DEFAULT_PORT 51152
#define ASB_API_EVENT_RING_CAPACITY 256
#define ASB_API_NETBIOS_NAME_MAX 15
#define ASB_API_HOSTNAME_MAX 63
#define ASB_API_NAME_CAPACITY 256
#define ASB_API_HOST_PATH_CAPACITY 260
#define ASB_API_USER_CAPACITY 128
#define ASB_API_PASSWORD_CAPACITY 256
#define ASB_API_GPU_ID_CAPACITY 512
#define ASB_API_ADAPTER_CAPACITY 256
#define ASB_API_SNAPSHOT_NAME_CAPACITY 128
#define ASB_API_SSH_ID_CAPACITY 24
#define ASB_API_DEFAULT_HDD_GB 64
#define ASB_API_DEFAULT_CPU_CORES 4
#define ASB_API_NETWORK_NAT 1
#define ASB_API_DEFAULT_NETWORK_MODE ASB_API_NETWORK_NAT

static inline unsigned asb_api_default_ram_mb(uint64_t host_ram_mb)
{
    uint64_t ram=host_ram_mb/2;
    if (ram>ASB_API_DEFAULT_RAM_MAX_MB) ram=ASB_API_DEFAULT_RAM_MAX_MB;
    if (ram<ASB_API_MIN_RAM_MB) ram=ASB_API_MIN_RAM_MB;
    return (unsigned)(ram-ram%2);
}

static inline const char *asb_api_validate_ram_mb(int ram_mb)
{
    if (ram_mb<ASB_API_MIN_RAM_MB) return "RAM must be at least " ASB_STRING(ASB_API_MIN_RAM_MB) " MB.";
    if (ram_mb%2) return "RAM must be 2 MB-aligned (an even number of MB).";
    return NULL;
}

static inline const char *asb_api_validate_hdd_gb(int hdd_gb,int linux_guest)
{
    if (linux_guest) return hdd_gb<ASB_API_MIN_LINUX_HDD_GB?"Disk size must be at least " ASB_STRING(ASB_API_MIN_LINUX_HDD_GB) " GB.":NULL;
    return hdd_gb<ASB_API_MIN_HDD_GB?"Disk size must be at least " ASB_STRING(ASB_API_MIN_HDD_GB) " GB.":NULL;
}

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
} AsbApiGuestOs;

static inline const AsbApiGuestOs *asb_api_guest_os(const wchar_t *os_type)
{
    static const AsbApiGuestOs types[]={
        {L"windows11",L"Windows",L"Windows 11","Windows"},
        {L"ubuntu2604lts",L"Linux",L"Ubuntu 26.04 LTS","Linux"},
        {L"macos27",L"macOS",L"macOS 27","macOS"}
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

int asb_api_path_property(const wchar_t *pattern,const wchar_t *key);
int asb_api_integer(const ApiJson *json,int object,const wchar_t *key,int *value,int fallback,int required);
uint32_t asb_api_document_error(const ApiJson *json);
uint32_t asb_api_parse_request(const ApiJson *catalog,const char *method,const char *path,const wchar_t *body,ApiJson *out,AsbApiInputBatch **input);
char *asb_api_error_json(const char *code,const char *message);
typedef struct { int status;const char *code,*message; } AsbApiOperationError;
AsbApiOperationError asb_api_operation_error(uint32_t error,int input_operation);
int asb_api_read_start(const ApiJson *json,int *snapshot,int *branch,wchar_t name[ASB_API_SNAPSHOT_NAME_CAPACITY],int *open_display);
const wchar_t *asb_api_headless_route(const char *method,const wchar_t *path,uint64_t *session_id);
int asb_api_snapshot_route(const char *method,const wchar_t *path,int *snapshot,int *branch);
void asb_api_write_version(ApiJsonBuffer *b,const char *version,int windows_host,int metal);
uint32_t asb_api_guest_support(int windows_host,const wchar_t *os_type,int is_template);
