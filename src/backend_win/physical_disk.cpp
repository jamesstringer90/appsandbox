/* Windows USB storage only. Keep a metadata handle across the transfer and
   reopen the original device interface for restoration, never a disk number. */
#define NOMINMAX
#include "physical_disk.h"
#include <winioctl.h>
#include <wbemidl.h>
#include <wrl/client.h>
#include <bcrypt.h>
#include <wtsapi32.h>
#include <string>
#include <vector>
#include <memory>
#pragma comment(lib, "wbemuuid.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "wtsapi32.lib")
using Microsoft::WRL::ComPtr;

namespace
{
struct Close {
    void operator()(HANDLE h) const
    {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using Handle = std::unique_ptr<void, Close>;
HRESULT last() { return HRESULT_FROM_WIN32(GetLastError()); }

// A modal prompt on this thread would prevent the guard from noticing VM
// shutdown or retrying restoration until someone dismissed the prompt.
void warn(const wchar_t *message)
{
    wchar_t title[] = L"AppSandbox USB disk";
    DWORD response;
    WTSSendMessageW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, title, sizeof(title) - sizeof(wchar_t),
                    const_cast<wchar_t *>(message), (DWORD)(wcslen(message) * sizeof(wchar_t)),
                    MB_OK | MB_ICONWARNING, 60, &response, FALSE);
}
struct Com {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Com()
    {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};
struct Value : VARIANT {
    Value() { VariantInit(this); }
    ~Value() { VariantClear(this); }
};
std::wstring property(IWbemClassObject *obj, const wchar_t *key)
{
    Value v, text;
    if (FAILED(obj->Get(key, 0, &v, nullptr, nullptr)) || FAILED(VariantChangeType(&text, &v, 0, VT_BSTR)) ||
        !text.bstrVal)
        return L"";
    return text.bstrVal;
}
bool flag(IWbemClassObject *obj, const wchar_t *key, BOOL &value)
{
    Value v;
    if (FAILED(obj->Get(key, 0, &v, nullptr, nullptr)) || v.vt != VT_BOOL) return false;
    value = v.boolVal != VARIANT_FALSE;
    return true;
}
bool ioctl(HANDLE h, DWORD code, void *out = nullptr, DWORD size = 0)
{
    DWORD used;
    return DeviceIoControl(h, code, nullptr, 0, out, size, &used, nullptr) != FALSE;
}

std::wstring mutexName(const wchar_t *id) { return std::wstring(L"Global\\AppSandbox.USB.") + id; }

bool identity(const std::wstring &value, wchar_t *id)
{
    BYTE hash[32];
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    NTSTATUS status = BCryptHash(alg, nullptr, 0, (PUCHAR)value.data(),
                                 (ULONG)(value.size() * sizeof(wchar_t)), hash, sizeof(hash));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (status < 0) return false;
    for (unsigned i = 0; i < sizeof(hash); ++i)
        swprintf_s(id + 2 * i, 3, L"%02x", hash[i]);
    return true;
}

std::wstring letters(DWORD number)
{
    std::wstring result;
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t drive[] = L"\\\\.\\A:";
        drive[4] += (wchar_t)i;
        if (GetDriveTypeW((std::wstring(drive + 4) + L"\\").c_str()) == DRIVE_REMOTE) continue;
        Handle h(
            CreateFileW(drive, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        STORAGE_DEVICE_NUMBER n = {};
        if (ioctl(h.get(), IOCTL_STORAGE_GET_DEVICE_NUMBER, &n, sizeof(n)) &&
            n.DeviceType == FILE_DEVICE_DISK && n.DeviceNumber == number)
            result += std::wstring(L"  ") + (drive + 4);
    }
    return result;
}

HRESULT enumerate(std::vector<PhysicalDisk> &disks)
{
    Com com;
    if (FAILED(com.hr) && com.hr != RPC_E_CHANGED_MODE) return com.hr;
    ComPtr<IWbemLocator> locator;
    ComPtr<IWbemServices> services;
    ComPtr<IEnumWbemClassObject> rows;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&locator));
    if (FAILED(hr)) return hr;
    BSTR ns = SysAllocString(L"ROOT\\Microsoft\\Windows\\Storage");
    hr = locator->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &services);
    SysFreeString(ns);
    if (FAILED(hr)) return hr;
    hr = CoSetProxyBlanket(services.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
                           RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (FAILED(hr)) return hr;
    BSTR lang = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT * FROM MSFT_Disk WHERE BusType = 7");
    hr = services->ExecQuery(lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr,
                             &rows);
    SysFreeString(query);
    SysFreeString(lang);
    if (FAILED(hr)) return hr;
    for (;;) {
        ComPtr<IWbemClassObject> row;
        ULONG count = 0;
        hr = rows->Next(15000, 1, row.GetAddressOf(), &count);
        if (FAILED(hr)) return hr;
        if (!count) return hr == WBEM_S_FALSE ? S_OK : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        auto obj = row.Get();
        PhysicalDisk disk = {};
        BOOL boot, system, clustered;
        if (!flag(obj, L"IsBoot", boot) || boot || !flag(obj, L"IsSystem", system) || system ||
            !flag(obj, L"IsClustered", clustered) || clustered || !flag(obj, L"IsOffline", disk.offline) ||
            !flag(obj, L"IsReadOnly", disk.protected_media))
            continue;
        auto number = property(obj, L"Number"), size = property(obj, L"Size");
        auto uid = property(obj, L"UniqueId"), serial = property(obj, L"SerialNumber");
        if (number.empty() || !wcstoull(size.c_str(), nullptr, 10) ||
            uid.find_first_not_of(L" \t0") == std::wstring::npos)
            continue;
        auto device = property(obj, L"Path");
        if (device.compare(0, 4, L"\\\\?\\") || device.size() >= MAX_PATH ||
            device.find(L'"') != std::wstring::npos)
            continue;
        wcscpy_s(disk.path, device.c_str());
        disk.number = wcstoul(number.c_str(), nullptr, 10);
        auto &s = disk.selection;
        if (!identity(uid + L"\n" + serial + L"\n" + size + L"\n" + property(obj, L"Guid") + L"\n" +
                          property(obj, L"Signature"),
                      s.id))
            return E_FAIL;
        auto model = property(obj, L"FriendlyName");
        for (auto &ch : model)
            if (ch < 32) ch = L' ';
        swprintf_s(s.label, L"%.64s - %.1f GiB - USB%.52s  [%.*s]", model.c_str(),
                   wcstoull(size.c_str(), nullptr, 10) / 1073741824.0, letters(disk.number).c_str(), 8, s.id);
        Handle mutex(OpenMutexW(SYNCHRONIZE, FALSE, mutexName(s.id).c_str()));
        disk.busy = !!mutex;
        disks.push_back(disk);
    }
}

HRESULT resolve(const wchar_t *id, PhysicalDisk &disk)
{
    std::vector<PhysicalDisk> disks;
    HRESULT hr = enumerate(disks);
    if (FAILED(hr)) return hr;
    int matches = 0;
    for (const auto &candidate : disks)
        if (!wcscmp(candidate.selection.id, id)) {
            disk = candidate;
            ++matches;
        }
    if (!matches) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    if (matches != 1) return HRESULT_FROM_WIN32(ERROR_DUP_NAME);
    if (disk.offline) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    return S_OK;
}

// A volume can span multiple disks. In that case the storage device number
// alone cannot identify all affected disks. Never split such a volume.
HRESULT volumeOnDisk(HANDLE volume, DWORD number)
{
    VOLUME_DISK_EXTENTS single = {};
    auto extents = &single;
    std::vector<BYTE> buffer;
    if (!ioctl(volume, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, extents, sizeof(single))) {
        DWORD error = GetLastError();
        if (error != ERROR_MORE_DATA) {
            STORAGE_DEVICE_NUMBER n = {};
            if (ioctl(volume, IOCTL_STORAGE_GET_DEVICE_NUMBER, &n, sizeof(n)))
                return n.DeviceType == FILE_DEVICE_DISK && n.DeviceNumber == number ? S_OK : S_FALSE;
            // Optical drives and empty card readers may have no disk extents.
            if (error == ERROR_NOT_READY || error == ERROR_NO_MEDIA_IN_DRIVE ||
                error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED)
                return S_FALSE;
            return HRESULT_FROM_WIN32(error);
        }
        if (!single.NumberOfDiskExtents || single.NumberOfDiskExtents > 65536) return E_UNEXPECTED;
        buffer.resize(offsetof(VOLUME_DISK_EXTENTS, Extents) +
                      single.NumberOfDiskExtents * sizeof(DISK_EXTENT));
        extents = reinterpret_cast<VOLUME_DISK_EXTENTS *>(buffer.data());
        if (!ioctl(volume, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, extents, (DWORD)buffer.size()))
            return last();
        if (extents->NumberOfDiskExtents > single.NumberOfDiskExtents) return E_UNEXPECTED;
    }
    BOOL matches = FALSE, other = FALSE;
    for (DWORD i = 0; i < extents->NumberOfDiskExtents; ++i) {
        if (extents->Extents[i].DiskNumber == number)
            matches = TRUE;
        else
            other = TRUE;
    }
    if (!matches) return S_FALSE;
    return other ? HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED) : S_OK;
}

/* Lock every mounted volume on the device, including volumes without drive
   letters. Never force a dismount or close another application's files. */
HRESULT lockVolumes(DWORD number, std::vector<Handle> &locks)
{
    wchar_t volume[MAX_PATH];
    HANDLE find = FindFirstVolumeW(volume, MAX_PATH);
    if (find == INVALID_HANDLE_VALUE) return last();
    struct End {
        HANDLE h;
        ~End() { FindVolumeClose(h); }
    } end{find};
    do {
        volume[wcslen(volume) - 1] = 0;
        Handle h(
            CreateFileW(volume, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (h.get() == INVALID_HANDLE_VALUE) return last();
        HRESULT hr = volumeOnDisk(h.get(), number);
        if (FAILED(hr)) return hr;
        if (hr == S_FALSE) continue;
        h.reset(CreateFileW(volume, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr));
        if (h.get() == INVALID_HANDLE_VALUE) return last();
        if (volumeOnDisk(h.get(), number) != S_OK) return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
        if (!ioctl(h.get(), FSCTL_LOCK_VOLUME)) return HRESULT_FROM_WIN32(ERROR_BUSY);
        locks.push_back(std::move(h));
    } while (FindNextVolumeW(find, volume, MAX_PATH));
    return GetLastError() == ERROR_NO_MORE_FILES ? S_OK : last();
}

HRESULT attributes(HANDLE h, ULONGLONG mask, ULONGLONG bits)
{
    SET_DISK_ATTRIBUTES a = {};
    a.Version = sizeof(a);
    a.Persist = FALSE; // A host reboot clears temporary ownership even if the guard was killed.
    a.AttributesMask = mask;
    a.Attributes = bits;
    DWORD bytes;
    if (!DeviceIoControl(h, IOCTL_DISK_SET_DISK_ATTRIBUTES, &a, sizeof(a), nullptr, 0, &bytes, nullptr))
        return last();
    ioctl(h, IOCTL_DISK_UPDATE_PROPERTIES);
    GET_DISK_ATTRIBUTES actual = {};
    if (!ioctl(h, IOCTL_DISK_GET_DISK_ATTRIBUTES, &actual, sizeof(actual))) return last();
    return (actual.Attributes & mask) == (bits & mask) ? S_OK : E_ACCESSDENIED;
}

// Some removable devices reject SET_DISK_ATTRIBUTES even when the requested
// state is already in effect. An unsuccessful handoff must not leave the
// helper retrying "online" forever on an already-online disk.
HRESULT restoreOnline(HANDLE h)
{
    GET_DISK_ATTRIBUTES current = {};
    if (!ioctl(h, IOCTL_DISK_GET_DISK_ATTRIBUTES, &current, sizeof(current))) return last();
    if (!(current.Attributes & DISK_ATTRIBUTE_OFFLINE)) return S_OK;
    return attributes(h, DISK_ATTRIBUTE_OFFLINE, 0);
}

HRESULT checkDisk(HANDLE handle, DWORD expected)
{
    STORAGE_DEVICE_NUMBER n = {};
    if (!ioctl(handle, IOCTL_STORAGE_GET_DEVICE_NUMBER, &n, sizeof(n))) return last();
    return n.DeviceType == FILE_DEVICE_DISK && n.DeviceNumber == expected
               ? S_OK
               : HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
}

// HCS PassThru expects a PhysicalDrive name. The storage interface used for
// access grants can be accepted by HcsGrantVmAccess but rejected on SCSI Add.
// Validate the alias on every attempt, keeping both metadata handles open
// through the synchronous HCS operation. Never use the alias for restoration.
HRESULT attachOfflineDisk(void *system, HANDLE pin, DWORD number, unsigned lun)
{
    HRESULT hr = checkDisk(pin, number);
    if (FAILED(hr)) return hr;
    wchar_t drive[64];
    swprintf_s(drive, L"\\\\.\\PhysicalDrive%lu", number);
    Handle alias(CreateFileW(drive, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr));
    if (alias.get() == INVALID_HANDLE_VALUE) return last();
    hr = checkDisk(alias.get(), number);
    if (FAILED(hr)) return hr;
    GET_DISK_ATTRIBUTES state = {};
    if (!ioctl(alias.get(), IOCTL_DISK_GET_DISK_ATTRIBUTES, &state, sizeof(state))) return last();
    if (!(state.Attributes & DISK_ATTRIBUTE_OFFLINE)) return HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
    if (state.Attributes & DISK_ATTRIBUTE_READ_ONLY) return HRESULT_FROM_WIN32(ERROR_WRITE_PROTECT);
    hr = checkDisk(pin, number);
    if (FAILED(hr)) return hr;
    return physical_hcs_change(system, drive, lun);
}
} // namespace

BOOL physical_valid_id(const wchar_t *id)
{
    return id && wcslen(id) == 64 && wcsspn(id, L"0123456789abcdef") == 64;
}

HRESULT physical_list(PhysicalDisk *out, int capacity, int *count)
try {
    *count = 0;
    std::vector<PhysicalDisk> disks;
    HRESULT hr = enumerate(disks);
    if (FAILED(hr)) return hr;
    if ((int)disks.size() > capacity) return HRESULT_FROM_WIN32(ERROR_MORE_DATA);
    for (auto &d : disks) {
        for (auto &other : disks)
            if (&other != &d && !wcscmp(d.selection.id, other.selection.id)) d.busy = TRUE;
        out[(*count)++] = d;
    }
    return S_OK;
} catch (...) {
    return E_OUTOFMEMORY;
}

// Publish the original label even when taking a disk offline hides its
// letters or partition identity. Kernel objects disappear with the guard.
struct ActiveDisk {
    LONG attached;
    PhysicalSelection disk;
};
static void slotName(const GUID *runtime, unsigned slot, wchar_t (&key)[128])
{
    wchar_t guid[40];
    StringFromGUID2(*runtime, guid, 40);
    swprintf_s(key, L"Local\\AppSandbox.Disk.%s.%u", guid, slot);
}
static void detachName(const GUID *runtime, const wchar_t *id, wchar_t (&key)[160])
{
    wchar_t guid[40];
    StringFromGUID2(*runtime, guid, 40);
    swprintf_s(key, L"Local\\AppSandbox.Detach.%s.%s", guid, id);
}
BOOL physical_active(const GUID *runtime, unsigned slot, PhysicalSelection *disk)
{
    wchar_t key[128];
    slotName(runtime, slot, key);
    Handle map(OpenFileMappingW(FILE_MAP_READ, FALSE, key));
    if (!map) return FALSE;
    auto view =
        static_cast<const ActiveDisk *>(MapViewOfFile(map.get(), FILE_MAP_READ, 0, 0, sizeof(ActiveDisk)));
    if (!view) return FALSE;
    BOOL active = ReadAcquire(&view->attached) != 0;
    if (active) *disk = view->disk;
    UnmapViewOfFile(view);
    if (!active) return FALSE;
    disk->id[64] = disk->label[159] = 0;
    return physical_valid_id(disk->id);
}
HRESULT physical_detach(const GUID *runtime, const wchar_t *id)
{
    if (!physical_valid_id(id)) return E_INVALIDARG;
    wchar_t key[160];
    detachName(runtime, id, key);
    Handle event(OpenEventW(EVENT_MODIFY_STATE, FALSE, key));
    if (!event || !SetEvent(event.get())) return last();
    return S_OK;
}

// The guard never keeps the VM alive. Close the HCS handle between polls so
// termination on last handle close still works if the main process crashes.
HRESULT physical_guard(int argc, wchar_t **argv)
try {
    if (argc != 7 || !physical_valid_id(argv[4]) || wcscmp(argv[5], L"rw")) return E_INVALIDARG;
    GUID runtime, nonce;
    if (FAILED(CLSIDFromString(argv[3], &runtime)) || FAILED(CLSIDFromString(argv[6], &nonce)))
        return E_INVALIDARG;
    const wchar_t *name = argv[2];
    Handle ready(
        OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(L"Local\\ASB.Ready.") + argv[6]).c_str()));
    if (!ready) return last();
    const auto ownerKey = mutexName(argv[4]);
    Handle owner(CreateMutexW(nullptr, FALSE, ownerKey.c_str()));
    if (!owner) return last();
    if (GetLastError() == ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(ERROR_BUSY);
    Handle slot;
    unsigned lun;
    for (lun = 4; lun < 4 + ASB_USB_SLOTS; ++lun) {
        auto key = std::wstring(L"Global\\ASB.SCSI.") + argv[3] + L"." + std::to_wstring(lun);
        Handle candidate(CreateMutexW(nullptr, FALSE, key.c_str()));
        if (!candidate) return last();
        if (GetLastError() == ERROR_ALREADY_EXISTS) continue;
        slot = std::move(candidate);
        break;
    }
    if (lun == 4 + ASB_USB_SLOTS) return HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES);
    if (!physical_hcs_init()) return E_FAIL;
    PhysicalDisk d, check;
    HRESULT hr = resolve(argv[4], d);
    if (FAILED(hr)) return hr;
    wchar_t key[128], signal[160];
    slotName(&runtime, lun - 4, key);
    detachName(&runtime, argv[4], signal);
    Handle detach(CreateEventW(nullptr, FALSE, FALSE, signal));
    if (!detach || GetLastError() == ERROR_ALREADY_EXISTS) return E_ACCESSDENIED;
    Handle map(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(ActiveDisk), key));
    if (!map || GetLastError() == ERROR_ALREADY_EXISTS) return E_ACCESSDENIED;
    auto view = static_cast<ActiveDisk *>(MapViewOfFile(map.get(), FILE_MAP_WRITE, 0, 0, sizeof(ActiveDisk)));
    if (!view) return last();
    std::unique_ptr<ActiveDisk, decltype(&UnmapViewOfFile)> unmap(view, UnmapViewOfFile);
    view->disk = d.selection;
    Handle disk(CreateFileW(d.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, 0, nullptr));
    if (disk.get() == INVALID_HANDLE_VALUE) return last();
    hr = resolve(argv[4], check);
    if (FAILED(hr) || check.number != d.number || _wcsicmp(check.path, d.path))
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    // HCS needs exclusive data access. Keep only a metadata handle so removal
    // invalidates our reference even if Windows reuses the device number.
    Handle pin(
        CreateFileW(d.path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (pin.get() == INVALID_HANDLE_VALUE) return last();
    if (FAILED(checkDisk(pin.get(), d.number)) || FAILED(checkDisk(disk.get(), d.number)))
        return HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED);
    GET_DISK_ATTRIBUTES original = {};
    if (!ioctl(disk.get(), IOCTL_DISK_GET_DISK_ATTRIBUTES, &original, sizeof(original))) return last();
    if (original.Attributes & DISK_ATTRIBUTE_OFFLINE) return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    if (check.protected_media || (original.Attributes & DISK_ATTRIBUTE_READ_ONLY))
        return HRESULT_FROM_WIN32(ERROR_WRITE_PROTECT);
    const ULONGLONG mask = DISK_ATTRIBUTE_OFFLINE;
    std::vector<Handle> locks;
    hr = lockVolumes(d.number, locks);
    if (FAILED(hr)) return hr;
    void *system = nullptr;
    hr = physical_hcs_open(name, &runtime, &system);
    if (hr != S_OK) return hr == S_FALSE ? HRESULT_FROM_WIN32(ERROR_NOT_FOUND) : hr;
    hr = physical_access(name, d.path, TRUE);
    if (FAILED(hr)) {
        physical_hcs_close(system);
        return hr;
    }
    hr = attributes(disk.get(), mask, mask);
    locks.clear();
    if (SUCCEEDED(hr)) {
        disk.reset();
        for (unsigned attempt = 0; attempt < 10; ++attempt) {
            hr = attachOfflineDisk(system, pin.get(), d.number, lun);
            if (hr != HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION)) break;
            Sleep(100);
        }
    }
    physical_hcs_close(system);
    if (SUCCEEDED(hr)) {
        InterlockedExchange(&view->attached, TRUE);
        SetEvent(ready.get());
        ready.reset();
        for (;;) {
            bool requested = WaitForSingleObject(detach.get(), 750) == WAIT_OBJECT_0;
            HRESULT state = physical_hcs_open(name, &runtime, &system);
            if (state == S_FALSE) break;
            HRESULT removed = E_PENDING;
            if (state == S_OK) {
                if (requested) removed = physical_hcs_change(system, nullptr, lun);
                physical_hcs_close(system);
            }
            if (SUCCEEDED(removed)) break;
            if (requested)
                warn(L"Windows could not disconnect the disk. It stays offline on the host. "
                     L"Shut down the VM to return it.");
            // On a transient HCS failure, leave the disk offline and retry.
        }
    }
    InterlockedExchange(&view->attached, FALSE);
    HRESULT revoke = physical_access(name, d.path, FALSE);
    for (unsigned attempt = 0;; ++attempt) {
        HRESULT restore = checkDisk(pin.get(), d.number);
        if (SUCCEEDED(restore)) {
            if (!disk) {
                HANDLE reopened =
                    CreateFileW(d.path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
                if (reopened == INVALID_HANDLE_VALUE)
                    restore = last();
                else
                    disk.reset(reopened);
            }
            if (SUCCEEDED(restore)) restore = checkDisk(disk.get(), d.number);
            if (SUCCEEDED(restore)) restore = checkDisk(pin.get(), d.number);
            if (SUCCEEDED(restore)) restore = restoreOnline(disk.get());
        }
        if (SUCCEEDED(restore)) {
            if (FAILED(revoke))
                warn(L"Windows could not revoke VM access to the USB disk. Check the log and reconnect the "
                     L"device.");
            return hr;
        }
        disk.reset();
        if (restore == HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED) ||
            restore == HRESULT_FROM_WIN32(ERROR_NO_SUCH_DEVICE) ||
            restore == HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE))
            return restore;
        if (attempt == 20)
            warn(L"Windows could not restore the USB disk. AppSandbox will retry. "
                 L"After the VM stops, reconnect the disk or restart Windows if necessary.");
        Sleep(1000);
    }
} catch (...) {
    return E_OUTOFMEMORY;
}

HRESULT physical_launch(const wchar_t *name, const GUID *runtime, const PhysicalSelection *disk)
try {
    if (!physical_valid_id(disk->id) || wcspbrk(name, L"\"\\/") || IsEqualGUID(*runtime, GUID_NULL))
        return E_INVALIDARG;
    wchar_t exe[MAX_PATH], rid[40], token[40], cmd[1200];
    GUID nonce;
    if (FAILED(CoCreateGuid(&nonce))) return E_FAIL;
    StringFromGUID2(*runtime, rid, 40);
    StringFromGUID2(nonce, token, 40);
    DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!len || len >= MAX_PATH || _wcsicmp(wcsrchr(exe, L'\\') + 1, L"AppSandbox.exe"))
        return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
    Handle event(CreateEventW(nullptr, TRUE, FALSE, (std::wstring(L"Local\\ASB.Ready.") + token).c_str()));
    if (!event) return last();
    swprintf_s(cmd, L"\"%s\" --disk-guard \"%s\" %s %s rw %s", exe, name, rid, disk->id, token);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return last();
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess);
    HANDLE waits[] = {event.get(), process.get()};
    DWORD result = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (result == WAIT_OBJECT_0) return S_OK;
    DWORD code;
    if (result != WAIT_OBJECT_0 + 1 || !GetExitCodeProcess(process.get(), &code)) return last();
    return FAILED((HRESULT)code) ? (HRESULT)code : E_FAIL;
} catch (...) {
    return E_OUTOFMEMORY;
}
