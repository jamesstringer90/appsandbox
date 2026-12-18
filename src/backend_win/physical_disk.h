#pragma once
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASB_USB_SLOTS 4
#define ASB_USB_LIMIT 32
typedef struct {
    wchar_t id[65]; /* SHA-256 of storage identity, never a disk number */
    wchar_t label[160];
    BOOL automatic;
} PhysicalSelection;

typedef struct {
    PhysicalSelection selection;
    DWORD number;
    wchar_t path[MAX_PATH];
    BOOL offline, busy, protected_media;
} PhysicalDisk;

#ifdef ASB_BUILDING_DLL
#define DISK_API __declspec(dllexport)
#else
#define DISK_API __declspec(dllimport)
#endif

DISK_API HRESULT physical_list(PhysicalDisk *out, int capacity, int *count);
DISK_API BOOL physical_active(const GUID *runtime, unsigned slot, PhysicalSelection *disk);
DISK_API HRESULT physical_detach(const GUID *runtime, const wchar_t *id);
DISK_API HRESULT physical_guard(int argc, wchar_t **argv);
DISK_API BOOL physical_valid_id(const wchar_t *id);
DISK_API HRESULT physical_select(UINT64 vm_id, const wchar_t *id, BOOL remove, BOOL automatic, BOOL running,
                                 const PhysicalDisk *choices, int count);
HRESULT physical_launch(const wchar_t *name, const GUID *runtime, const PhysicalSelection *disk);

/* Implemented beside the other dynamically loaded HCS calls. */
HRESULT physical_hcs_open(const wchar_t *name, const GUID *runtime, void **system);
HRESULT physical_access(const wchar_t *name, const wchar_t *path, BOOL grant);
HRESULT physical_hcs_change(void *system, const wchar_t *path, unsigned slot);
void physical_hcs_close(void *system);
BOOL physical_hcs_init(void);
#ifdef __cplusplus
}
#endif
