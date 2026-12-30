#include "usb_device.h"
#include <setupapi.h>
#include <newdev.h>
#include <initguid.h>
#include <devpkey.h>
#include <devguid.h>
#include <winioctl.h>
#include <shlwapi.h>
#include <usbioctl.h>
#include <winusb.h>
#include <stdlib.h>
#include <stdio.h>

#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "winusb.lib")

static const GUID vmredir = { 0x92ec86e3, 0x6f40, 0x4be2, { 0x9f, 0xfc, 0xe3, 0xa0, 0x54, 0x20, 0x73, 0xec } };
static const DEVPROPKEY redirected = {
    { 0xa5b0cafe, 0x0c03, 0x4000, { 0x80, 0, 0, 0, 0, 0, 0, 3 } }, 2
};
static SRWLOCK binding_lock = SRWLOCK_INIT;
static HostUsbDevice *active;
static UsbRestore *restores;
static HCMNOTIFICATION arrivals;
static PTP_WORK recovery;

struct HostUsbDevice {
    HostUsbDevice *next;
    UsbSelection selection;
    HANDLE file;
    HANDLE changed;
    volatile LONG removed;
    UINT32 speed;
    HCMNOTIFICATION notification;
    WINUSB_INTERFACE_HANDLE handles[ASB_USB_INTERFACES];
    WINUSB_INTERFACE_HANDLE primary;
    UsbIso *streams[ASB_USB_ENDPOINTS];
    AsbUsbConfig config;
    BYTE descriptor[18];
    BYTE *configuration;
};

static BOOL property(HDEVINFO set, SP_DEVINFO_DATA *node, const DEVPROPKEY *key,
                     wchar_t *value, DWORD capacity)
{
    DEVPROPTYPE type;
    DWORD size;
    return SetupDiGetDevicePropertyW(set, node, key, &type, (BYTE *)value,
        capacity * sizeof(*value), &size, 0) && type == DEVPROP_TYPE_STRING &&
        size >= sizeof(*value) && !value[size / sizeof(*value) - 1];
}

static BOOL claimed(HDEVINFO set, SP_DEVINFO_DATA *node)
{
    DEVPROPTYPE type;
    DWORD size;
    return !SetupDiGetDevicePropertyW(set, node, &redirected, &type, NULL, 0, &size, 0) &&
           GetLastError() == ERROR_INSUFFICIENT_BUFFER;
}

typedef struct {
    wchar_t path[MAX_PATH];
    HANDLE file;
} UsbVolume;

typedef struct {
    DWORD *disks;
    UsbVolume *volumes;
    UINT disk_count, volume_count;
    HRESULT status;
} UsbStorage;

static BOOL add_disk(DEVINST node, UsbStorage *storage)
{
    wchar_t id[MAX_DEVICE_ID_LEN], path[1024];
    if (CM_Get_Device_IDW(node, id, ARRAYSIZE(id), 0) != CR_SUCCESS ||
        CM_Get_Device_Interface_ListW((GUID *)&GUID_DEVINTERFACE_DISK, id, path, ARRAYSIZE(path),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !path[0]) return FALSE;
    HANDLE disk = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (disk == INVALID_HANDLE_VALUE) return FALSE;
    STORAGE_DEVICE_NUMBER number;
    DWORD bytes;
    BOOL ok = DeviceIoControl(disk, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &number, sizeof(number), &bytes, NULL);
    CloseHandle(disk);
    if (!ok || bytes < sizeof(number) || number.DeviceType != FILE_DEVICE_DISK) return FALSE;
    DWORD *disks = realloc(storage->disks, (storage->disk_count + 1) * sizeof(*disks));
    if (!disks) return FALSE;
    storage->disks = disks;
    disks[storage->disk_count++] = number.DeviceNumber;
    return TRUE;
}

static HRESULT volume_match(HANDLE file, const UsbStorage *storage)
{
    VOLUME_DISK_EXTENTS first, *extents = &first;
    DWORD bytes;
    if (!DeviceIoControl(file, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0,
                         &first, sizeof(first), &bytes, NULL)) {
        if (GetLastError() != ERROR_MORE_DATA || bytes < sizeof(first.NumberOfDiskExtents)) return E_FAIL;
        size_t size = offsetof(VOLUME_DISK_EXTENTS, Extents) + sizeof(DISK_EXTENT) * first.NumberOfDiskExtents;
        if (size <= sizeof(first) || size > MAXDWORD || !(extents = malloc(size))) return E_FAIL;
        if (!DeviceIoControl(file, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0,
                             extents, (DWORD)size, &bytes, NULL)) {
            free(extents);
            return E_FAIL;
        }
    }
    HRESULT result = E_FAIL;
    if (bytes >= sizeof(first) && extents->NumberOfDiskExtents &&
        extents->NumberOfDiskExtents <= (bytes - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT)) {
        DWORD matched = 0;
        for (DWORD i = 0; i < extents->NumberOfDiskExtents; i++) {
            for (UINT j = 0; j < storage->disk_count; j++) {
                if (extents->Extents[i].DiskNumber == storage->disks[j]) {
                    matched++;
                    break;
                }
            }
        }
        if (!matched) result = S_FALSE;
        else if (matched == extents->NumberOfDiskExtents) result = S_OK;
    }
    if (extents != &first) free(extents);
    return result;
}

static BOOL lock_volumes(UsbStorage *storage)
{
    if (!storage->disk_count) return FALSE;
    DWORD bytes;
    BOOL ok = FALSE;
    wchar_t volume[MAX_PATH];
    HANDLE find = FindFirstVolumeW(volume, ARRAYSIZE(volume));
    if (find == INVALID_HANDLE_VALUE) return FALSE;
    do {
        if (GetDriveTypeW(volume) == DRIVE_CDROM) continue;
        volume[wcslen(volume) - 1] = 0;
        HANDLE file = CreateFileW(volume, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (file == INVALID_HANDLE_VALUE) goto done;
        HRESULT match = volume_match(file, storage);
        CloseHandle(file);
        if (FAILED(match)) goto done;
        if (match == S_FALSE) continue;
        UsbVolume *volumes = realloc(storage->volumes, (storage->volume_count + 1) * sizeof(*volumes));
        if (!volumes) goto done;
        storage->volumes = volumes;
        file = CreateFileW(volume, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, 0, NULL);
        if (file == INVALID_HANDLE_VALUE) goto done;
        UsbVolume *locked = &volumes[storage->volume_count++];
        locked->file = file;
        wcscpy_s(locked->path, ARRAYSIZE(locked->path), volume);
        if (!DeviceIoControl(file, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &bytes, NULL) ||
            volume_match(file, storage) != S_OK) goto done;
    } while (FindNextVolumeW(find, volume, ARRAYSIZE(volume)));
    ok = GetLastError() == ERROR_NO_MORE_FILES;
done:
    FindVolumeClose(find);
    return ok;
}

static BOOL offline_volumes(UsbStorage *storage)
{
    DWORD bytes;
    for (UINT i = 0; i < storage->volume_count; ++i) {
        UsbVolume *volume = &storage->volumes[i];
        if (!DeviceIoControl(volume->file, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &bytes, NULL) ||
            !DeviceIoControl(volume->file, IOCTL_VOLUME_OFFLINE, NULL, 0, NULL, 0, &bytes, NULL)) return FALSE;
        CloseHandle(volume->file);
        volume->file = NULL;
    }
    return TRUE;
}

static void release_volumes(UsbStorage *storage, BOOL rollback)
{
    for (UINT i = 0; i < storage->volume_count; ++i) {
        UsbVolume *volume = &storage->volumes[i];
        if (volume->file) CloseHandle(volume->file);
        else if (rollback) {
            DWORD bytes;
            HANDLE file = CreateFileW(volume->path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      NULL, OPEN_EXISTING, 0, NULL);
            if (file == INVALID_HANDLE_VALUE ||
                !DeviceIoControl(file, IOCTL_VOLUME_ONLINE, NULL, 0, NULL, 0, &bytes, NULL))
                ui_log(L"Could not bring the USB volume back online (error %lu).", GetLastError());
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        }
    }
    free(storage->volumes);
    free(storage->disks);
}

static BOOL excluded(DEVINST node, UsbStorage *storage, DEVINST *disk)
{
    GUID cls;
    DEVPROPTYPE type;
    ULONG size = sizeof(cls);
    if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_ClassGuid, &type, (BYTE *)&cls, &size, 0) == CR_SUCCESS &&
        type == DEVPROP_TYPE_GUID) {
        if (IsEqualGUID(&cls, &GUID_DEVCLASS_NET)) return TRUE;
        if (IsEqualGUID(&cls, &GUID_DEVCLASS_DISKDRIVE)) {
            *disk = *disk ? MAXDWORD : node;
            if (storage && SUCCEEDED(storage->status))
                storage->status = add_disk(node, storage) ? S_OK : HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE);
        }
    }

    wchar_t ids[1024];
    size = sizeof(ids);
    if (CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_CompatibleIds, &type, (BYTE *)ids, &size, 0) == CR_SUCCESS &&
        type == DEVPROP_TYPE_STRING_LIST && size >= sizeof(wchar_t) && !ids[size / sizeof(wchar_t) - 1]) {
        for (const wchar_t *id = ids; id < ids + size / sizeof(wchar_t) && *id; id += wcslen(id) + 1) {
            unsigned code, sub, protocol;
            if (!_wcsnicmp(id, L"USB\\MS_COMP_RNDIS", 17)) return TRUE;
            if (swscanf_s(id, L"USB\\Class_%2x&SubClass_%2x&Prot_%2x", &code, &sub, &protocol) == 3) {
                if (asb_usb_excluded(code, sub, protocol)) return TRUE;
                if (code == 8 && storage && storage->status == S_FALSE) storage->status = S_OK;
            }
        }
    }

    DEVINST child;
    if (CM_Get_Child(&child, node, 0) == CR_SUCCESS) {
        do {
            if (excluded(child, storage, disk)) return TRUE;
        } while (CM_Get_Sibling(&child, child, 0) == CR_SUCCESS);
    }
    return FALSE;
}

static UINT64 arrival_time(DEVINST node)
{
    UINT64 value;
    DEVPROPTYPE type;
    ULONG size = sizeof(value);
    return CM_Get_DevNode_PropertyW(node, &DEVPKEY_Device_LastArrivalDate, &type,
        (BYTE *)&value, &size, 0) == CR_SUCCESS && type == DEVPROP_TYPE_FILETIME ? value : 0;
}

static BOOL supported(HDEVINFO set, SP_DEVINFO_DATA *node, UsbSelection *selection, UsbStorage *storage)
{
    DWORD flags = 0;
    ULONG hubs = 0;
    DEVINST disk = 0;
    wchar_t name[192], description[192];
    if (!SetupDiGetDeviceInstanceIdW(set, node, selection->id, ARRAYSIZE(selection->id), NULL) ||
        wcslen(selection->id) <= 22 || _wcsnicmp(selection->id, L"USB\\VID_", 8) ||
        _wcsnicmp(selection->id + 12, L"&PID_", 5) || selection->id[21] != L'\\' ||
        claimed(set, node) ||
        !SetupDiGetDeviceRegistryPropertyW(set, node, SPDRP_CAPABILITIES, NULL, (BYTE *)&flags,
                                           sizeof(flags), NULL) ||
        !(flags & CM_DEVCAP_REMOVABLE) ||
        CM_Get_Device_Interface_List_SizeW(&hubs, (GUID *)&GUID_DEVINTERFACE_USB_HUB, selection->id,
                                          CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS ||
        hubs > 1 || excluded(node->DevInst, storage, &disk)) return FALSE;

    BOOL named = property(set, node, &DEVPKEY_Device_BusReportedDeviceDesc, name, ARRAYSIZE(name)) ||
                 property(set, node, &DEVPKEY_Device_FriendlyName, name, ARRAYSIZE(name));
    if (property(set, node, &DEVPKEY_Device_DeviceDesc, description, ARRAYSIZE(description)) &&
        (!named || StrStrIW(description, name))) wcscpy_s(name, ARRAYSIZE(name), description);
    else if (!named) wcscpy_s(name, ARRAYSIZE(name), L"USB device");
    if (disk && disk != MAXDWORD) {
        DEVPROPTYPE type;
        ULONG size = sizeof(description);
        if (CM_Get_DevNode_PropertyW(disk, &DEVPKEY_Device_FriendlyName, &type, (BYTE *)description, &size, 0) == CR_SUCCESS &&
            type == DEVPROP_TYPE_STRING && size >= 2 * sizeof(wchar_t) && !description[size / sizeof(wchar_t) - 1] && *description) {
            const wchar_t suffix[] = L" USB Device";
            size_t length = wcslen(description), tail = ARRAYSIZE(suffix) - 1;
            if (length > tail && !_wcsicmp(description + length - tail, suffix)) description[length - tail] = 0;
            wcscpy_s(name, ARRAYSIZE(name), description);
        }
    }

    UINT64 arrived = arrival_time(node->DevInst), instance;
    if (!arrived || FAILED(HashData((BYTE *)selection->id, (DWORD)(wcslen(selection->id) * sizeof(wchar_t)),
                                    (BYTE *)&instance, sizeof(instance)))) return FALSE;
    selection->storage = disk != 0;
    selection->restore_failed = FALSE;
    selection->key = (UsbStorageKey){0};
    selection->state = USB_STORAGE_CONNECTED;
    swprintf_s(selection->device_id, ARRAYSIZE(selection->device_id), L"usb-%016llx", arrived ^ instance);
    swprintf_s(selection->name, ARRAYSIZE(selection->name), L"%s (%.4s:%.4s)",
               name, selection->id + 8, selection->id + 17);
    return TRUE;
}

ASB_API UINT usb_device_list(UsbSelection *items, UINT capacity, const wchar_t *device_id)
{
    if (!usb_device_ready()) return 0;
    HDEVINFO set = SetupDiGetClassDevsW(NULL, L"USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (set == INVALID_HANDLE_VALUE) return 0;
    SP_DEVINFO_DATA node = { sizeof(node) };
    UINT count = 0;
    for (DWORD i = 0; count < capacity && SetupDiEnumDeviceInfo(set, i, &node); i++)
        if (supported(set, &node, &items[count], NULL) &&
            (!device_id || !wcscmp(device_id, items[count].device_id))) count++;
    SetupDiDestroyDeviceInfoList(set);
    return count;
}

static BOOL driver_list(HDEVINFO set, SP_DEVINFO_DATA *node, const wchar_t *inf)
{
    SP_DEVINSTALL_PARAMS_W params = { sizeof(params) };
    size_t length = wcslen(inf);
    if (length <= 4 || _wcsicmp(inf + length - 4, L".inf") || wcspbrk(inf, L"\\/:") ||
        !SetupDiGetDeviceInstallParamsW(set, node, &params) ||
        !GetWindowsDirectoryW(params.DriverPath, ARRAYSIZE(params.DriverPath)) ||
        wcscat_s(params.DriverPath, ARRAYSIZE(params.DriverPath), L"\\INF\\") ||
        wcscat_s(params.DriverPath, ARRAYSIZE(params.DriverPath), inf)) return FALSE;
    params.Flags |= DI_ENUMSINGLEINF | DI_QUIETINSTALL;
    params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    return SetupDiSetDeviceInstallParamsW(set, node, &params) &&
           SetupDiBuildDriverInfoList(set, node, node ? SPDIT_COMPATDRIVER : SPDIT_CLASSDRIVER);
}

static BOOL original_driver(HDEVINFO set, SP_DEVINFO_DATA *node, const wchar_t *inf)
{
    wchar_t current[MAX_PATH];
    if (!property(set, node, &DEVPKEY_Device_DriverInfPath, current, ARRAYSIZE(current)))
        return !*inf && GetLastError() == ERROR_NOT_FOUND;
    if (_wcsicmp(inf, current)) return FALSE;
    return _wcsicmp(inf, L"winusb.inf") ||
           (property(set, node, &DEVPKEY_Device_MatchingDeviceId, current, ARRAYSIZE(current)) &&
            _wcsicmp(current, L"USB\\MS_COMP_VMREDIR"));
}

static HRESULT restore(HDEVINFO set, SP_DEVINFO_DATA *node)
{
    wchar_t inf[MAX_PATH];
    if (!property(set, node, &redirected, inf, ARRAYSIZE(inf)))
        return GetLastError() == ERROR_NOT_FOUND ? S_FALSE : HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (!original_driver(set, node, inf)) {
        SP_DRVINFO_DATA_W driver = { sizeof(driver) };
        DWORD flags = DIIDFLAG_NOFINISHINSTALLUI;
        BOOL reboot = FALSE;
        if (!*inf) flags |= DIIDFLAG_INSTALLNULLDRIVER;
        else if (!driver_list(set, node, inf) ||
                 !SetupDiEnumDriverInfoW(set, node, SPDIT_COMPATDRIVER, 0, &driver))
            return HRESULT_FROM_WIN32(ERROR_NO_COMPAT_DRIVERS);
        if (!DiInstallDevice(NULL, set, node, *inf ? &driver : NULL, flags, &reboot))
            return HRESULT_FROM_WIN32(GetLastError());
        if (reboot) return HRESULT_FROM_WIN32(ERROR_SUCCESS_REBOOT_REQUIRED);
        if (!original_driver(set, node, inf)) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    if (!SetupDiSetDevicePropertyW(set, node, &redirected, DEVPROP_TYPE_EMPTY, NULL, 0, 0))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

static HostUsbDevice **binding(const wchar_t *id)
{
    HostUsbDevice **link = &active;
    while (*link && _wcsicmp((*link)->selection.id, id)) link = &(*link)->next;
    return link;
}

static BOOL reserve_binding(HostUsbDevice *d)
{
    AcquireSRWLockExclusive(&binding_lock);
    BOOL available = !*binding(d->selection.id);
    if (available) {
        d->next = active;
        active = d;
    }
    ReleaseSRWLockExclusive(&binding_lock);
    return available;
}

static void finish_restore(const wchar_t *id)
{
    UsbRestore **link = &restores;
    while (*link && _wcsicmp((*link)->id, id)) link = &(*link)->next;
    if (*link) {
        UsbRestore *item = *link;
        *link = item->next;
        item->id[0] = 0;
        item->next = NULL;
    }
}

BOOL usb_restore_pending(UsbRestore *item, BOOL retry)
{
    AcquireSRWLockShared(&binding_lock);
    BOOL pending = item->id[0] != 0;
    if (pending && retry && recovery) SubmitThreadpoolWork(recovery);
    ReleaseSRWLockShared(&binding_lock);
    return pending;
}

void usb_restore_forget(UsbRestore *item)
{
    AcquireSRWLockExclusive(&binding_lock);
    if (*item->id) finish_restore(item->id);
    ReleaseSRWLockExclusive(&binding_lock);
}

static void release_binding(HostUsbDevice *d, HRESULT result, UsbRestore *watch, BOOL recovering)
{
    AcquireSRWLockExclusive(&binding_lock);
    HostUsbDevice **link = binding(d->selection.id);
    if (*link == d) *link = d->next;
    if (watch || (recovering && SUCCEEDED(result))) finish_restore(d->selection.id);
    if (FAILED(result)) {
        if (watch) {
            wcscpy_s(watch->id, ARRAYSIZE(watch->id), d->selection.id);
            watch->next = restores;
            restores = watch;
        }
        if (!recovering && recovery) SubmitThreadpoolWork(recovery);
    }
    ReleaseSRWLockExclusive(&binding_lock);
    if (FAILED(result)) {
        DEVINST node;
        if (CM_Locate_DevNodeW(&node, d->selection.id, CM_LOCATE_DEVNODE_NORMAL) == CR_NO_SUCH_DEVNODE) {
            AcquireSRWLockExclusive(&binding_lock);
            if (!*binding(d->selection.id)) finish_restore(d->selection.id);
            ReleaseSRWLockExclusive(&binding_lock);
        }
    }
}

static void CALLBACK recover(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
    UNREFERENCED_PARAMETER(instance);
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(work);
    HDEVINFO set = SetupDiGetClassDevsW(NULL, L"USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (set == INVALID_HANDLE_VALUE) return;
    HostUsbDevice pending = {0};
    SP_DEVINFO_DATA node = { sizeof(node) };
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &node); i++) {
        if (!claimed(set, &node) ||
            !SetupDiGetDeviceInstanceIdW(set, &node, pending.selection.id, ARRAYSIZE(pending.selection.id), NULL) ||
            !reserve_binding(&pending)) continue;
        HRESULT hr = restore(set, &node);
        release_binding(&pending, hr, NULL, TRUE);
        if (FAILED(hr)) ui_log(L"Could not restore the host USB driver (0x%08X).", hr);
    }
    SetupDiDestroyDeviceInfoList(set);
}

static DWORD CALLBACK device_changed(HCMNOTIFICATION registration, void *context, CM_NOTIFY_ACTION action,
                                     PCM_NOTIFY_EVENT_DATA data, DWORD size)
{
    UNREFERENCED_PARAMETER(registration);
    UNREFERENCED_PARAMETER(size);
    const wchar_t *id = data->u.DeviceInstance.InstanceId;
    if (_wcsnicmp(id, L"USB\\VID_", 8)) return ERROR_SUCCESS;
    if (action == CM_NOTIFY_ACTION_DEVICEINSTANCESTARTED) SubmitThreadpoolWork(context);
    if (action == CM_NOTIFY_ACTION_DEVICEINSTANCEREMOVED) {
        AcquireSRWLockExclusive(&binding_lock);
        if (!*binding(id)) finish_restore(id);
        ReleaseSRWLockExclusive(&binding_lock);
    }
    return ERROR_SUCCESS;
}

void usb_device_init(void)
{
    CM_NOTIFY_FILTER filter = { sizeof(filter) };
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINSTANCE;
    filter.Flags = CM_NOTIFY_FILTER_FLAG_ALL_DEVICE_INSTANCES;
    recovery = CreateThreadpoolWork(recover, NULL, NULL);
    if (!recovery) {
        ui_log(L"Could not initialize USB driver recovery. USB forwarding is unavailable.");
        return;
    }
    if (CM_Register_Notification(&filter, recovery, device_changed, &arrivals) != CR_SUCCESS) {
        arrivals = NULL;
        ui_log(L"Could not monitor USB device arrivals. USB forwarding is unavailable.");
    }
    SubmitThreadpoolWork(recovery);
}

BOOL usb_device_ready(void)
{
    return arrivals != NULL;
}

void usb_device_cleanup(void)
{
    if (arrivals) CM_Unregister_Notification(arrivals);
    arrivals = NULL;
    AcquireSRWLockExclusive(&binding_lock);
    PTP_WORK work = recovery;
    recovery = NULL;
    ReleaseSRWLockExclusive(&binding_lock);
    if (work) {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    }
}

static uint64_t device_arrival(void *context)
{
    return arrival_time(*(DEVINST *)context);
}

static HRESULT hub_port(const UsbSelection *selection, const BYTE *descriptor, UINT32 *speed)
{
    DEVINST node, hub;
    wchar_t id[MAX_DEVICE_ID_LEN], path[1024];
    USB_NODE_CONNECTION_INFORMATION_EX port = { 0 };
    ULONG size = sizeof(port.ConnectionIndex);
    if (CM_Locate_DevNodeW(&node, (PWSTR)selection->id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
        CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_ADDRESS, NULL, &port.ConnectionIndex, &size, 0) != CR_SUCCESS ||
        CM_Get_Parent(&hub, node, 0) != CR_SUCCESS || CM_Get_Device_IDW(hub, id, ARRAYSIZE(id), 0) != CR_SUCCESS ||
        CM_Get_Device_Interface_ListW((GUID *)&GUID_DEVINTERFACE_USB_HUB, id, path, ARRAYSIZE(path),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !path[0])
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    DWORD done;
    BOOL ok = DeviceIoControl(file, IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
                              &port, sizeof(port), &port, sizeof(port), &done, NULL);
    HRESULT hr = ok ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    wchar_t hardware[22];
    swprintf_s(hardware, ARRAYSIZE(hardware), L"USB\\VID_%04X&PID_%04X",
               port.DeviceDescriptor.idVendor, port.DeviceDescriptor.idProduct);
    if (ok && (done < sizeof(port) || port.ConnectionStatus != DeviceConnected || port.DeviceIsHub ||
        _wcsnicmp(selection->id, hardware, ARRAYSIZE(hardware) - 1) ||
        (descriptor && memcmp(&port.DeviceDescriptor, descriptor, sizeof(port.DeviceDescriptor)) != 0)))
        hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    if (SUCCEEDED(hr) && speed) {
        *speed = port.Speed == UsbLowSpeed ? 2 : port.Speed == UsbFullSpeed ? 1 :
                 port.DeviceDescriptor.bcdUSB >= 0x300 ? 4 : 3;
    } else if (SUCCEEDED(hr)) {
        UINT64 before = arrival_time(node);
        USB_CYCLE_PORT_PARAMS cycle = { port.ConnectionIndex };
        if (!DeviceIoControl(file, IOCTL_USB_HUB_CYCLE_PORT, &cycle, sizeof(cycle),
                             &cycle, sizeof(cycle), &done, NULL))
            hr = HRESULT_FROM_WIN32(GetLastError());
        else if (cycle.StatusReturned || !asb_usb_wait_for_arrival(before, asb_usb_now_ms() + 3000, device_arrival, &node))
            hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    }
    CloseHandle(file);
    return hr;
}

static HRESULT redirect(HostUsbDevice *d, BOOL *marked)
{
    const UsbSelection *selection = &d->selection;
    UsbStorage storage = { .status = S_FALSE };
    HDEVINFO set = SetupDiCreateDeviceInfoList(NULL, NULL);
    if (set == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    SP_DEVINFO_DATA node = { sizeof(node) };
    SP_DRVINFO_DATA_W driver = { sizeof(driver) };
    UsbSelection current;
    HRESULT hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    BOOL reboot = FALSE;
    if (!driver_list(set, NULL, L"winusb.inf")) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        goto done;
    }

    for (DWORD i = 0;; i++) {
        if (!SetupDiEnumDriverInfoW(set, NULL, SPDIT_CLASSDRIVER, i, &driver)) break;
        union { SP_DRVINFO_DETAIL_DATA_W detail; BYTE bytes[4096]; } info;
        info.detail.cbSize = sizeof(info.detail);
        if (!SetupDiGetDriverInfoDetailW(set, NULL, &driver, &info.detail, sizeof(info), NULL)) continue;
        if (_wcsicmp(info.detail.HardwareID, L"USB\\MS_COMP_VMREDIR")) continue;
        if (!SetupDiSetSelectedDriverW(set, NULL, &driver) ||
            !SetupDiOpenDeviceInfoW(set, selection->id, NULL, DIOD_INHERIT_CLASSDRVS, &node) ||
            !SetupDiGetSelectedDriverW(set, &node, &driver)) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        if (!supported(set, &node, &current, &storage) || wcscmp(current.name, selection->name) ||
            wcscmp(current.device_id, selection->device_id)) {
            hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
            break;
        }
        if (FAILED(storage.status) || (storage.status == S_OK && !lock_volumes(&storage))) {
            hr = HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE);
            break;
        }
        wchar_t inf[MAX_PATH] = { 0 };
        if (!property(set, &node, &DEVPKEY_Device_DriverInfPath, inf, ARRAYSIZE(inf)) &&
            GetLastError() != ERROR_NOT_FOUND) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }
        ULONG status, problem;
        if (CM_Get_DevNode_Status(&status, &problem, node.DevInst, 0) != CR_SUCCESS ||
            problem == CM_PROB_DISABLED) {
            hr = HRESULT_FROM_WIN32(ERROR_NOT_READY);
            break;
        }
        if (!SetupDiSetDevicePropertyW(set, &node, &redirected, DEVPROP_TYPE_STRING,
            (BYTE *)inf, (DWORD)((wcslen(inf) + 1) * sizeof(wchar_t)), 0)) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            break;
        }

        *marked = TRUE;
        d->selection.storage = storage.status == S_OK;
        if (!offline_volumes(&storage)) hr = HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE);
        else if (!DiInstallDevice(NULL, set, &node, &driver, DIIDFLAG_NOFINISHINSTALLUI, &reboot))
            hr = HRESULT_FROM_WIN32(GetLastError());
        else if (!reboot) hr = S_OK;
        else hr = !d->selection.storage ? hub_port(selection, NULL, NULL) : HRESULT_FROM_WIN32(ERROR_DEVICE_IN_USE);
        break;
    }
done:
    release_volumes(&storage, FAILED(hr));
    SetupDiDestroyDeviceInfoList(set);
    return hr;
}

static void mark_removed(HostUsbDevice *device)
{
    InterlockedExchange(&device->removed, TRUE);
    SetEvent(device->changed);
}

const UsbSelection *usb_device_selection(const HostUsbDevice *device)
{
    return &device->selection;
}

BOOL usb_device_removed(HostUsbDevice *device)
{
    return device && InterlockedCompareExchange(&device->removed, 0, 0);
}

static DWORD CALLBACK notify(HCMNOTIFICATION registration, void *context, CM_NOTIFY_ACTION action,
                              PCM_NOTIFY_EVENT_DATA data, DWORD size)
{
    UNREFERENCED_PARAMETER(registration);
    UNREFERENCED_PARAMETER(data);
    UNREFERENCED_PARAMETER(size);
    if (action == CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE || action == CM_NOTIFY_ACTION_DEVICEREMOVEPENDING)
        mark_removed(context);
    return ERROR_SUCCESS;
}

static HRESULT open_interfaces(HostUsbDevice *d)
{
    wchar_t path[1024];
    for (int attempt = 0; attempt < 50; attempt++) {
        if (CM_Get_Device_Interface_ListW((GUID *)&vmredir, d->selection.id, path,
            ARRAYSIZE(path), CM_GET_DEVICE_INTERFACE_LIST_PRESENT) == CR_SUCCESS && path[0]) {
            d->file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
            if (d->file != INVALID_HANDLE_VALUE) break;
        }
        Sleep(40);
    }
    if (d->file == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    CM_NOTIFY_FILTER filter = { sizeof(filter) };
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    filter.u.DeviceHandle.hTarget = d->file;
    if (CM_Register_Notification(&filter, d, notify, &d->notification) != CR_SUCCESS)
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    if (!WinUsb_Initialize(d->file, &d->primary)) return HRESULT_FROM_WIN32(GetLastError());
    ULONG len;
    BYTE header[9], descriptor[18];
    if (!WinUsb_GetDescriptor(d->primary, 1, 0, 0, descriptor, sizeof(descriptor), &len) ||
        len != sizeof(descriptor) || !descriptor[17] ||
        !WinUsb_GetDescriptor(d->primary, 2, 0, 0, header, sizeof(header), &len) || len != sizeof(header))
        return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if (d->descriptor[0] && memcmp(d->descriptor, descriptor, sizeof(descriptor)))
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    memcpy(d->descriptor, descriptor, sizeof(descriptor));
    HRESULT hr = hub_port(&d->selection, d->descriptor, &d->speed);
    if (FAILED(hr)) return hr;
    ULONG length = header[2] | ((ULONG)header[3] << 8);
    if (length < sizeof(header)) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    d->configuration = malloc(length);
    if (!d->configuration) return E_OUTOFMEMORY;
    if (!WinUsb_GetDescriptor(d->primary, 2, 0, 0, d->configuration, length, &len) ||
        len != length || memcmp(header, d->configuration, sizeof(header)) ||
        !asb_usb_parse_config(&d->config, d->descriptor, d->configuration, len))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    for (UINT i = 0; i < header[4]; i++) {
        WINUSB_INTERFACE_HANDLE handle = d->primary;
        USB_INTERFACE_DESCRIPTOR iface;
        if (i && !WinUsb_GetAssociatedInterface(d->primary, (UCHAR)(i - 1), &handle))
            return HRESULT_FROM_WIN32(GetLastError());
        if (!WinUsb_QueryInterfaceSettings(handle, 0, &iface) || !d->config.interfaces[iface.bInterfaceNumber] ||
            d->handles[iface.bInterfaceNumber]) {
            if (i) WinUsb_Free(handle);
            return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        }
        d->handles[iface.bInterfaceNumber] = handle;
    }
    return S_OK;
}

static void close_interfaces(HostUsbDevice *d)
{
    if (d->notification) CM_Unregister_Notification(d->notification);
    for (int i = 0; i < ARRAYSIZE(d->handles); i++)
        if (d->handles[i] && d->handles[i] != d->primary) WinUsb_Free(d->handles[i]);
    if (d->primary) WinUsb_Free(d->primary);
    if (d->file != INVALID_HANDLE_VALUE) CloseHandle(d->file);
    free(d->configuration);
    d->configuration = NULL;
    ZeroMemory(&d->config, sizeof(d->config));
    d->file = INVALID_HANDLE_VALUE;
    d->notification = NULL;
    d->primary = NULL;
    ZeroMemory(d->handles, sizeof(d->handles));
}

static BOOL transfer_pipe(HostUsbDevice *d, UCHAR address, BYTE *data, ULONG size, ULONG *bytes, OVERLAPPED *io)
{
    WINUSB_INTERFACE_HANDLE target = d->handles[d->config.owner[asb_usb_endpoint(address)]];
    return (address & 0x80) ? WinUsb_ReadPipe(target, address, data, size, bytes, io)
                            : WinUsb_WritePipe(target, address, data, size, bytes, io);
}

static uint32_t gip_packet(void *context, uint8_t address, uint8_t *data, unsigned size, unsigned timeout, unsigned *actual)
{
    HostUsbDevice *d = context;
    ULONG bytes = 0;
    OVERLAPPED io = { .hEvent = CreateEventW(NULL, TRUE, FALSE, NULL) };
    if (!io.hEvent) return GetLastError();
    DWORD error = transfer_pipe(d, address, data, size, &bytes, &io) ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_IO_PENDING) {
        if (WaitForSingleObject(io.hEvent, timeout) != WAIT_OBJECT_0) CancelIoEx(d->file, &io);
        error = GetOverlappedResult(d->file, &io, &bytes, TRUE) ? ERROR_SUCCESS : GetLastError();
    }
    CloseHandle(io.hEvent);
    *actual = bytes;
    return error;
}

static HRESULT reset_gip(HostUsbDevice *d)
{
    DEVINST node;
    if (CM_Locate_DevNodeW(&node, d->selection.id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    UINT64 before = arrival_time(node);
    DWORD error = asb_usb_restart_gip(&d->config, gip_packet, d);
    if (error) return HRESULT_FROM_WIN32(error);
    close_interfaces(d);
    if (!asb_usb_wait_for_arrival(before, asb_usb_now_ms() + ASB_USB_GIP_RECONNECT_MS, device_arrival, &node))
        return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    InterlockedExchange(&d->removed, FALSE);
    return S_OK;
}

static HRESULT handoff(HostUsbDevice *d)
{
    if (!d->config.gip_out || usb_device_removed(d)) return S_FALSE;
    HRESULT hr = reset_gip(d);
    if (hr != HRESULT_FROM_WIN32(ERROR_TIMEOUT) || d->selection.storage) return hr;
    hr = hub_port(&d->selection, d->descriptor, NULL);
    if (FAILED(hr)) return hr;
    InterlockedExchange(&d->removed, FALSE);
    hr = open_interfaces(d);
    if (FAILED(hr)) return hr;
    if (!d->config.gip_out) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    return reset_gip(d);
}

static HRESULT release_device(HostUsbDevice *d, BOOL marked, UsbRestore *watch)
{
    if (d->file != INVALID_HANDLE_VALUE) close_interfaces(d);
    HRESULT hr = S_OK;
    if (marked) {
        HDEVINFO set = SetupDiCreateDeviceInfoList(NULL, NULL);
        SP_DEVINFO_DATA node = { sizeof(node) };
        hr = HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
        if (set != INVALID_HANDLE_VALUE) {
            if (SetupDiOpenDeviceInfoW(set, d->selection.id, NULL, 0, &node)) hr = restore(set, &node);
            SetupDiDestroyDeviceInfoList(set);
        }
        if (FAILED(hr)) ui_log(L"Could not restore the host USB driver (0x%08X).", hr);
    }
    release_binding(d, hr, watch, FALSE);
    free(d);
    return hr;
}

HRESULT usb_device_open(const UsbSelection *selection, HANDLE removed, HostUsbDevice **out, UINT32 *speed)
{
    if (!usb_device_ready()) return E_NOTIMPL;
    HostUsbDevice *d = calloc(1, sizeof(*d));
    if (!d) return E_OUTOFMEMORY;
    d->file = INVALID_HANDLE_VALUE;
    d->selection = *selection;
    d->changed = removed;
    if (!reserve_binding(d)) {
        free(d);
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    }

    BOOL marked = FALSE;
    HRESULT hr = redirect(d, &marked);
    if (SUCCEEDED(hr)) hr = open_interfaces(d);
    if (SUCCEEDED(hr)) {
        hr = handoff(d);
        if (hr == S_OK) hr = open_interfaces(d);
    }
    if (FAILED(hr)) {
        release_device(d, marked, NULL);
        return hr;
    }
    d->selection.storage |= d->config.storage;
    if (d->selection.storage) {
        static LONG serial;
        const BYTE *descriptor = d->config.descriptor;
        d->selection.key = (UsbStorageKey){
            (UINT32)InterlockedIncrement(&serial),
            (UINT16)(descriptor[8] | descriptor[9] << 8),
            (UINT16)(descriptor[10] | descriptor[11] << 8)
        };
    }
    *speed = d->speed;
    *out = d;
    return S_OK;
}

HRESULT usb_device_close(HostUsbDevice *d, UsbRestore *watch)
{
    if (!d) return S_OK;
    HRESULT hr = handoff(d);
    if (FAILED(hr)) ui_log(L"Could not reset the GIP device before returning it to the host (0x%08X).", hr);
    HRESULT released = release_device(d, TRUE, watch);
    return FAILED(released) ? released : FAILED(hr) ? hr : S_OK;
}

static int usb_result(HostUsbDevice *d, DWORD error)
{
    switch (error) {
    case ERROR_SUCCESS: return ASB_USB_COMPLETE;
    case ERROR_IO_PENDING: return ASB_USB_FORWARD;
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_NO_SUCH_DEVICE:
    case ERROR_INVALID_HANDLE:
        mark_removed(d);
        return ASB_USB_DISCONNECTED;
    case ERROR_GEN_FAILURE:
    case ERROR_BAD_COMMAND:
    case ERROR_NOT_SUPPORTED: return ASB_USB_STALL;
    default: return ASB_USB_ERROR;
    }
}

struct UsbIso {
    HostUsbDevice *device;
    WINUSB_ISOCH_BUFFER_HANDLE registration;
    BYTE *buffer;
    UINT32 endpoint, size, packets;
    BOOL input, streaming;
    OVERLAPPED io[USB_ISO_FRAMES];
    UINT32 active;
    USBD_ISO_PACKET_DESCRIPTOR results[USB_ISO_FRAMES][USB_ISO_PACKETS];
};

static int select_interface(void *context, const AsbUsbConfig *config, unsigned index)
{
    HostUsbDevice *d = context;
    UCHAR alternate = config->alternate[index];
    if (WinUsb_SetCurrentAlternateSetting(d->handles[index], alternate)) return TRUE;
    if (GetLastError() != ERROR_BUSY) return FALSE;
    BOOL released = FALSE;
    for (UINT32 ep = 2; ep < ASB_USB_ENDPOINTS; ++ep) {
        UsbIso *iso = d->streams[ep];
        if (!iso || !iso->registration || d->config.owner[ep] == index) continue;
        HANDLE pending[USB_ISO_FRAMES];
        DWORD count = 0;
        for (UINT32 i = 0; i < USB_ISO_FRAMES; ++i)
            if (iso->active & (1u << i)) pending[count++] = iso->io[i].hEvent;
        if (count && WaitForMultipleObjects(count, pending, TRUE, 100) != WAIT_OBJECT_0) return FALSE;
        if (!WinUsb_UnregisterIsochBuffer(iso->registration)) return FALSE;
        iso->registration = NULL;
        iso->streaming = FALSE;
        released = TRUE;
    }
    return released && WinUsb_SetCurrentAlternateSetting(d->handles[index], alternate);
}

void usb_device_reset(HostUsbDevice *d)
{
    if (d && d->config.active && asb_usb_set_configuration(&d->config, 0, select_interface, d) != ASB_USB_COMPLETE)
        mark_removed(d);
}

BOOL usb_device_endpoint(HostUsbDevice *d, UINT32 ep, UINT32 type)
{
    return asb_usb_endpoint_active(&d->config, ep, type) && d->handles[d->config.owner[ep]];
}

int usb_device_submit(HostUsbDevice *d, UINT32 ep, AsbUsbSetup setup, BYTE *data, UINT32 length,
                      OVERLAPPED *io, UINT32 *actual)
{
    ULONG bytes = 0;
    BOOL ok;
    int result = asb_usb_prepare_transfer(&d->config, ep, setup, data, length, actual, select_interface, d);
    if (result != ASB_USB_FORWARD && result != ASB_USB_CLEAR_HALT) return result;
    if (ep == 1) {
        WINUSB_INTERFACE_HANDLE target = d->primary;
        if ((setup.type & 31) == 1) target = d->handles[setup.index & 0xff];
        if ((setup.type & 31) == 2 && (setup.index & 15))
            target = d->handles[d->config.owner[asb_usb_endpoint((UCHAR)setup.index)]];
        if (result == ASB_USB_CLEAR_HALT)
            return WinUsb_ResetPipe(target, (UCHAR)setup.index) ? ASB_USB_COMPLETE : ASB_USB_STALL;
        WINUSB_SETUP_PACKET packet = { setup.type, setup.request, setup.value, setup.index, setup.length };
        ok = WinUsb_ControlTransfer(target, packet, data, length, &bytes, io);
    } else {
        ok = transfer_pipe(d, asb_usb_address(ep), data, length, &bytes, io);
    }
    if (!ok) return usb_result(d, GetLastError());
    *actual = bytes;
    return ASB_USB_COMPLETE;
}

int usb_device_complete(HostUsbDevice *d, OVERLAPPED *io, UINT32 *actual, BOOL cancel)
{
    DWORD bytes = 0;
    if (cancel) CancelIoEx(d->file, io);
    if (!GetOverlappedResult(d->file, io, &bytes, cancel)) return usb_result(d, GetLastError());
    *actual = bytes;
    return ASB_USB_COMPLETE;
}

void usb_iso_close(UsbIso *iso)
{
    if (!iso) return;
    iso->device->streams[iso->endpoint] = NULL;
    for (UINT32 i = 0; i < USB_ISO_FRAMES; ++i) {
        if (iso->active & (1u << i)) {
            UINT32 ignored;
            usb_device_complete(iso->device, &iso->io[i], &ignored, TRUE);
        }
        if (iso->io[i].hEvent) CloseHandle(iso->io[i].hEvent);
    }
    if (iso->registration) WinUsb_UnregisterIsochBuffer(iso->registration);
    if (iso->buffer) VirtualFree(iso->buffer, 0, MEM_RELEASE);
    free(iso);
}

static BOOL register_iso(UsbIso *iso)
{
    HostUsbDevice *d = iso->device;
    UCHAR address = asb_usb_address(iso->endpoint);
    return WinUsb_RegisterIsochBuffer(d->handles[d->config.owner[iso->endpoint]], address,
                                     iso->buffer, iso->size * USB_ISO_FRAMES, &iso->registration);
}

UsbIso *usb_iso_open(HostUsbDevice *d, UINT32 ep, UINT32 *packet_size, UINT32 *packets)
{
    if (!usb_device_endpoint(d, ep, 1) || d->streams[ep]) return NULL;
    UCHAR owner = d->config.owner[ep], address = asb_usb_address(ep);
    WINUSB_INTERFACE_HANDLE target = d->handles[owner];
    WINUSB_PIPE_INFORMATION_EX pipe;
    if (!WinUsb_QueryPipeEx(target, d->config.alternate[owner], d->config.pipe[ep], &pipe) ||
        pipe.PipeId != address || pipe.PipeType != UsbdPipeTypeIsochronous || !pipe.Interval ||
        !pipe.MaximumBytesPerInterval || pipe.MaximumBytesPerInterval > 49152) return NULL;
    UsbIso *iso = calloc(1, sizeof(*iso));
    if (!iso) return NULL;
    iso->device = d;
    iso->endpoint = ep;
    iso->input = ep & 1;
    iso->packets = d->speed >= 3 && pipe.Interval < 4 ? 8u >> (pipe.Interval - 1) : 1;
    iso->size = pipe.MaximumBytesPerInterval * iso->packets;
    ULONG total = iso->size * USB_ISO_FRAMES;
    iso->buffer = VirtualAlloc(NULL, total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!iso->buffer || !register_iso(iso)) {
        usb_iso_close(iso);
        return NULL;
    }
    d->streams[ep] = iso;
    *packet_size = pipe.MaximumBytesPerInterval;
    *packets = iso->packets;
    return iso;
}

BYTE *usb_iso_buffer(UsbIso *iso, UINT32 frame)
{
    return iso->buffer + frame * iso->size;
}

HANDLE usb_iso_submit(UsbIso *iso, UINT32 frame, UINT32 length)
{
    if (length > iso->size || (!iso->registration && !register_iso(iso))) return NULL;
    OVERLAPPED *io = &iso->io[frame];
    HANDLE signal = io->hEvent;
    if (!signal) signal = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!signal) return NULL;
    ULONG offset = frame * iso->size;
    BOOL continuous = iso->input || iso->packets == 1 || length == iso->size;
    if (!continuous) iso->streaming = FALSE;
    for (;;) {
        ResetEvent(signal);
        *io = (OVERLAPPED){ .hEvent = signal };
        BOOL ok;
        if (iso->input) {
            ZeroMemory(iso->results[frame], sizeof(iso->results[frame]));
            ok = WinUsb_ReadIsochPipeAsap(iso->registration, offset, iso->size, iso->streaming,
                                          iso->packets, iso->results[frame], io);
        } else {
            ok = WinUsb_WriteIsochPipeAsap(iso->registration, offset, length, iso->streaming, io);
        }
        int result = ok ? ASB_USB_COMPLETE : usb_result(iso->device, GetLastError());
        if (ok || result == ASB_USB_FORWARD) {
            iso->active |= 1u << frame;
            iso->streaming = continuous;
            if (ok) SetEvent(signal);
            return signal;
        }
        if (!iso->streaming || result == ASB_USB_DISCONNECTED) return NULL;
        iso->streaming = FALSE;
    }
}

int usb_iso_complete(UsbIso *iso, UINT32 frame, UINT32 *lengths)
{
    UINT32 ignored;
    int result = usb_device_complete(iso->device, &iso->io[frame], &ignored, FALSE);
    iso->active &= ~(1u << frame);
    if (!iso->active || result != ASB_USB_COMPLETE) iso->streaming = FALSE;
    if (result != ASB_USB_COMPLETE || !iso->input) return result;
    for (UINT32 i = 0; i < iso->packets; ++i) {
        USBD_ISO_PACKET_DESCRIPTOR *p = &iso->results[frame][i];
        lengths[i] = !p->Status && p->Length <= iso->size / iso->packets ? p->Length : UINT32_MAX;
    }
    return ASB_USB_COMPLETE;
}
