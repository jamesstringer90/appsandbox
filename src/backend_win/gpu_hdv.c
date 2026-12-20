#include "gpu_hdv.h"
#include "gpu_broker.h"
#include <objbase.h>
#include <wchar.h>
#include "../../tools/transport/hdv-gpu.h"

#define ASB_MSIX_TABLE 0x800u
#define ASB_MSIX_PENDING 0x810u
#define ASB_MSIX_ENABLE 0x80000000u
#define ASB_MSIX_MASK 0x40000000u
#define ASB_HDV_MMIO_PAGE 4096u
#define ASB_HDV_PREFETCHABLE64 0xcu
#define ASB_HDV_REPLY_PAGES (ASB_HDV_GPU_REPLY_BYTES / ASB_HDV_MMIO_PAGE)

typedef HRESULT (WINAPI *InitializeHostFn)(HCS_SYSTEM, HDV_HOST *);
typedef HRESULT (WINAPI *TeardownHostFn)(HDV_HOST);
typedef HRESULT (WINAPI *CreateDeviceFn)(HDV_HOST, HDV_DEVICE_TYPE, const GUID *, const GUID *,
                                        const void *, void *, HDV_DEVICE *);
typedef HRESULT (WINAPI *MapRangeFn)(HDV_DEVICE, HDV_PCI_BAR_SELECTOR, UINT64, UINT64,
                                    HDV_MMIO_MAPPING_FLAGS, HANDLE, UINT64);
typedef HRESULT (WINAPI *UnmapRangeFn)(HDV_DEVICE, HDV_PCI_BAR_SELECTOR, UINT64);
typedef HRESULT (WINAPI *DeliverInterruptFn)(HDV_DEVICE, UINT64, UINT32);
typedef HRESULT (WINAPI *RegisterDoorbellFn)(HDV_DEVICE, HDV_PCI_BAR_SELECTOR, UINT64, UINT64, UINT64, HANDLE);
typedef HRESULT (WINAPI *UnregisterDoorbellFn)(HDV_DEVICE, HDV_PCI_BAR_SELECTOR, UINT64, UINT64, UINT64);

static const GUID gpu_class = {0xb2186962,0xb637,0x47ea,{0x89,0x6f,0x69,0x87,0xdf,0xe5,0xd6,0x64}};
static const UINT64 doorbell_flags =
    (UINT32)HDV_DOORBELL_FLAG_TRIGGER_ANY_VALUE | (UINT32)HDV_DOORBELL_FLAG_TRIGGER_SIZE_DWORD;

struct AsbGpuHdv {
    HCS_SYSTEM vm;
#ifdef ASB_VULKAN_WORKER
    CO_MTA_USAGE_COOKIE mta;
    AsbGpuBroker *worker;
    AsbGpuHdv *next;
    LUID adapter;
#endif
    HDV_HOST host;
    HDV_DEVICE device;
    HMODULE module;
    HANDLE aperture, doorbell, interrupt, interrupt_wait;
    DeliverInterruptFn deliver_interrupt;
    GUID instance;
    HDV_PCI_PNP_ID identity;
    UINT64 aperture_mask, aperture_pages, read_only_pages;
    UINT64 dedicated_bytes, ram_bytes;
    BOOL attach_requested, mapped_metadata, mapped_data, mapped_replies, mapped_requests, registered;
    volatile LONG command, doorbell_bar, aperture_low, aperture_high, control_bar;
    SRWLOCK msi_lock, mapping_lock;
    UINT32 msi_control, vector[4];
    UINT64 pending;
    TeardownHostFn teardown_host;
    MapRangeFn map_range;
    UnmapRangeFn unmap_range;
    RegisterDoorbellFn register_doorbell;
    UnregisterDoorbellFn unregister_doorbell;
};

static HRESULT CALLBACK gpu_initialize(void *context)
{
    AsbGpuHdv *gpu = context;
    AcquireSRWLockExclusive(&gpu->msi_lock);
    gpu->msi_control = 0;
    ZeroMemory(gpu->vector, sizeof(gpu->vector));
    gpu->vector[3] = 1;
    gpu->pending = 0;
    ReleaseSRWLockExclusive(&gpu->msi_lock);
    InterlockedExchange(&gpu->command, 0);
    InterlockedExchange(&gpu->doorbell_bar, 0);
    InterlockedExchange(&gpu->aperture_low, ASB_HDV_PREFETCHABLE64);
    InterlockedExchange(&gpu->aperture_high, 0);
    InterlockedExchange(&gpu->control_bar, 0);
    return S_OK;
}

static HRESULT CALLBACK gpu_configure(void *context, UINT32 count, const LPCWSTR *values)
{
    (void)context;
    (void)values;
    return count ? E_INVALIDARG : S_OK;
}

static HRESULT CALLBACK gpu_details(void *context, HDV_PCI_PNP_ID *identity, UINT32 count, UINT32 *bars)
{
    AsbGpuHdv *gpu = context;
    if (count < HDV_PCI_BAR_COUNT)
        return E_INVALIDARG;
    *identity = gpu->identity;
    ZeroMemory(bars, HDV_PCI_BAR_COUNT * sizeof(*bars));
    bars[HDV_PCI_BAR0] = ~(ASB_HDV_MMIO_PAGE - 1u);
    bars[HDV_PCI_BAR2] = (UINT32)gpu->aperture_mask | ASB_HDV_PREFETCHABLE64;
    bars[HDV_PCI_BAR3] = (UINT32)(gpu->aperture_mask >> 32);
    bars[HDV_PCI_BAR4] = ~(ASB_HDV_GPU_CONTROL_BYTES - 1u);
    return S_OK;
}

static void unmap_bars(AsbGpuHdv *gpu)
{

    if (gpu->registered && SUCCEEDED(gpu->unregister_doorbell(gpu->device, HDV_PCI_BAR0, 0, 0, doorbell_flags)))
        gpu->registered = FALSE;
    if (gpu->mapped_requests && SUCCEEDED(gpu->unmap_range(gpu->device, HDV_PCI_BAR4, ASB_HDV_REPLY_PAGES)))
        gpu->mapped_requests = FALSE;
    if (gpu->mapped_replies && SUCCEEDED(gpu->unmap_range(gpu->device, HDV_PCI_BAR4, 0)))
        gpu->mapped_replies = FALSE;
    if (gpu->mapped_data && SUCCEEDED(gpu->unmap_range(gpu->device, HDV_PCI_BAR2, gpu->read_only_pages)))
        gpu->mapped_data = FALSE;
    if (gpu->mapped_metadata && SUCCEEDED(gpu->unmap_range(gpu->device, HDV_PCI_BAR2, 0)))
        gpu->mapped_metadata = FALSE;
}

static void CALLBACK gpu_stop(void *context)
{
    AsbGpuHdv *gpu = context;
    AcquireSRWLockExclusive(&gpu->msi_lock);
    gpu->msi_control = 0;
    ReleaseSRWLockExclusive(&gpu->msi_lock);
    AcquireSRWLockExclusive(&gpu->mapping_lock);
    unmap_bars(gpu);
    ReleaseSRWLockExclusive(&gpu->mapping_lock);
}

static void CALLBACK gpu_teardown(void *context)
{
    AsbGpuHdv *gpu = context;
    gpu->mapped_requests = gpu->mapped_replies = FALSE;
    gpu->registered = gpu->mapped_data = gpu->mapped_metadata = FALSE;
}

static HRESULT CALLBACK gpu_start(void *context)
{
    AsbGpuHdv *gpu = context;
    InterlockedExchange(&gpu->command, 0);
    return S_OK;
}

static HRESULT map_bars(AsbGpuHdv *gpu)
{
    HRESULT hr;
    if (gpu->registered)
        return S_OK;
    if (gpu->mapped_data || gpu->mapped_metadata || gpu->mapped_requests || gpu->mapped_replies)
        return E_NOT_VALID_STATE;

    hr = gpu->map_range(gpu->device, HDV_PCI_BAR2, 0, gpu->read_only_pages,
                        HdvMmioMappingFlagNone, gpu->aperture, 0);
    if (FAILED(hr))
        return hr;
    gpu->mapped_metadata = TRUE;
    hr = gpu->map_range(gpu->device, HDV_PCI_BAR2, gpu->read_only_pages,
                        gpu->aperture_pages - gpu->read_only_pages,
                        HdvMmioMappingFlagWriteable, gpu->aperture, gpu->read_only_pages);
    if (SUCCEEDED(hr)) {
        gpu->mapped_data = TRUE;
        hr = gpu->map_range(gpu->device, HDV_PCI_BAR4, 0, ASB_HDV_REPLY_PAGES,
                            HdvMmioMappingFlagNone, gpu->aperture, gpu->aperture_pages);
    }
    if (SUCCEEDED(hr)) {
        gpu->mapped_replies = TRUE;
        hr = gpu->map_range(gpu->device, HDV_PCI_BAR4, ASB_HDV_REPLY_PAGES,
                            ASB_HDV_GPU_CONTROL_BYTES / ASB_HDV_MMIO_PAGE - ASB_HDV_REPLY_PAGES,
                            HdvMmioMappingFlagWriteable, gpu->aperture, gpu->aperture_pages + ASB_HDV_REPLY_PAGES);
    }
    if (SUCCEEDED(hr)) {
        gpu->mapped_requests = TRUE;
        hr = gpu->register_doorbell(gpu->device, HDV_PCI_BAR0, 0, 0, doorbell_flags, gpu->doorbell);
        gpu->registered = SUCCEEDED(hr);
    }
    if (FAILED(hr))
        unmap_bars(gpu);
    return hr;
}

static HRESULT CALLBACK gpu_read_config(void *context, UINT32 offset, UINT32 *value)
{
    AsbGpuHdv *gpu = context;
    const HDV_PCI_PNP_ID *id = &gpu->identity;
    if ((offset & 3) || offset >= ASB_HDV_MMIO_PAGE)
        return E_INVALIDARG;
    switch (offset) {
    case 0x00:
        *value = ((UINT32)id->DeviceID << 16) | id->VendorID;
        break;
    case 0x04:
        *value = (UINT32)InterlockedCompareExchange(&gpu->command, 0, 0) | 0x00100000u;
        break;
    case 0x34:
        *value = 0x40;
        break;
    case 0x40:
        AcquireSRWLockShared(&gpu->msi_lock);
        *value = 0x11u | gpu->msi_control;
        ReleaseSRWLockShared(&gpu->msi_lock);
        break;
    case 0x44:
        *value = ASB_MSIX_TABLE;
        break;
    case 0x48:
        *value = ASB_MSIX_PENDING;
        break;
    case 0x08:
        *value = ((UINT32)id->BaseClass << 24) | ((UINT32)id->SubClass << 16) |
                 ((UINT32)id->ProgIf << 8) | id->RevisionID;
        break;
    case 0x10:
        *value = (UINT32)InterlockedCompareExchange(&gpu->doorbell_bar, 0, 0);
        break;
    case 0x18:
        *value = (UINT32)InterlockedCompareExchange(&gpu->aperture_low, 0, 0);
        break;
    case 0x1c:
        *value = (UINT32)InterlockedCompareExchange(&gpu->aperture_high, 0, 0);
        break;
    case 0x20:
        *value = (UINT32)InterlockedCompareExchange(&gpu->control_bar, 0, 0);
        break;
    case 0x2c:
        *value = ((UINT32)id->SubSystemID << 16) | id->SubVendorID;
        break;
    default:
        *value = 0;
        break;
    }
    return S_OK;
}

static HRESULT CALLBACK gpu_write_config(void *context, UINT32 offset, UINT32 value)
{
    AsbGpuHdv *gpu = context;
    if ((offset & 3) || offset >= ASB_HDV_MMIO_PAGE)
        return E_INVALIDARG;
    switch (offset) {
    case 0x04:
        InterlockedExchange(&gpu->command, (LONG)(value & 0x406u));
        break;
    case 0x40: {
        HRESULT hr = S_OK;
        AcquireSRWLockExclusive(&gpu->mapping_lock);
        if (value & ASB_MSIX_ENABLE)
            hr = map_bars(gpu);
        else
            unmap_bars(gpu);
        ReleaseSRWLockExclusive(&gpu->mapping_lock);
        if (FAILED(hr))
            return hr;
        AcquireSRWLockExclusive(&gpu->msi_lock);
        gpu->msi_control = value & (ASB_MSIX_ENABLE | ASB_MSIX_MASK);
        if (gpu->pending && gpu->msi_control == ASB_MSIX_ENABLE)
            SetEvent(gpu->interrupt);
        ReleaseSRWLockExclusive(&gpu->msi_lock);
        break;
    }
    case 0x10:
        InterlockedExchange(&gpu->doorbell_bar, (LONG)((value & ~(ASB_HDV_MMIO_PAGE - 1u))));
        break;
    case 0x18:
        InterlockedExchange(&gpu->aperture_low, (LONG)((value & (UINT32)gpu->aperture_mask) | ASB_HDV_PREFETCHABLE64));
        break;
    case 0x1c:
        InterlockedExchange(&gpu->aperture_high, (LONG)(value & (UINT32)(gpu->aperture_mask >> 32)));
        break;
    case 0x20:
        InterlockedExchange(&gpu->control_bar, (LONG)((value & ~(ASB_HDV_GPU_CONTROL_BYTES - 1u))));
        break;
    }
    return S_OK;
}

static HRESULT CALLBACK gpu_read_memory(void *context, HDV_PCI_BAR_SELECTOR bar, UINT64 offset,
                                        UINT64 length, BYTE *value)
{
    AsbGpuHdv *gpu = context;
    UINT64 capacity;
    if (bar == HDV_PCI_BAR0)
        capacity = ASB_HDV_MMIO_PAGE;
    else if (bar == HDV_PCI_BAR2)
        capacity = 0 - gpu->aperture_mask;
    else if (bar == HDV_PCI_BAR4)
        capacity = ASB_HDV_GPU_CONTROL_BYTES;
    else
        return E_INVALIDARG;
    if (offset > capacity || length > capacity - offset)
        return E_INVALIDARG;
    FillMemory(value, (SIZE_T)length, bar == HDV_PCI_BAR0 ? 0 : 0xff);
    if (bar == HDV_PCI_BAR0) {
        AcquireSRWLockShared(&gpu->msi_lock);
        if (offset >= ASB_MSIX_TABLE && offset + length <= ASB_MSIX_TABLE + sizeof(gpu->vector))
            memcpy(value, (BYTE *)gpu->vector + (offset - ASB_MSIX_TABLE), (SIZE_T)length);
        if (offset >= ASB_MSIX_PENDING && offset + length <= ASB_MSIX_PENDING + sizeof(gpu->pending))
            memcpy(value, (BYTE *)&gpu->pending + (offset - ASB_MSIX_PENDING), (SIZE_T)length);
        ReleaseSRWLockShared(&gpu->msi_lock);
    }
    return S_OK;
}

static HRESULT CALLBACK gpu_write_memory(void *context, HDV_PCI_BAR_SELECTOR bar, UINT64 offset,
                                         UINT64 length, const BYTE *value)
{
    AsbGpuHdv *gpu = context;
    UINT64 capacity;
    if (bar == HDV_PCI_BAR0)
        capacity = ASB_HDV_MMIO_PAGE;
    else if (bar == HDV_PCI_BAR2)
        capacity = 0 - gpu->aperture_mask;
    else if (bar == HDV_PCI_BAR4)
        capacity = ASB_HDV_GPU_CONTROL_BYTES;
    else
        return E_INVALIDARG;
    if (offset > capacity || length > capacity - offset)
        return E_INVALIDARG;
    if (bar == HDV_PCI_BAR0 && offset >= ASB_MSIX_TABLE &&
        offset + length <= ASB_MSIX_TABLE + sizeof(gpu->vector)) {
        AcquireSRWLockExclusive(&gpu->msi_lock);
        memcpy((BYTE *)gpu->vector + (offset - ASB_MSIX_TABLE), value, (SIZE_T)length);
        gpu->vector[0] &= ~3u;
        gpu->vector[3] &= 1u;
        if (gpu->pending && !gpu->vector[3])
            SetEvent(gpu->interrupt);
        ReleaseSRWLockExclusive(&gpu->msi_lock);
    }
    if (bar == HDV_PCI_BAR0 && offset == 0 && length == sizeof(UINT32))
        return SetEvent(gpu->doorbell) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

static const HDV_PCI_DEVICE_INTERFACE gpu_interface = {
    HdvPciDeviceInterfaceVersion1, gpu_initialize, gpu_teardown, gpu_configure, gpu_details,
    gpu_start, gpu_stop, gpu_read_config, gpu_write_config, gpu_read_memory, gpu_write_memory
};

static HRESULT modify_device(const AsbGpuHdv *gpu, BOOL add)
{
    wchar_t request[512], instance_id[40], class_id[40];
    if (!StringFromGUID2(&gpu->instance, instance_id, ARRAYSIZE(instance_id)) ||
        !StringFromGUID2(&gpu_class, class_id, ARRAYSIZE(class_id)))
        return E_UNEXPECTED;
    instance_id[37] = class_id[37] = L'\0';
    if (add) {
        if (swprintf_s(request, ARRAYSIZE(request),
                L"{\"ResourcePath\":\"VirtualMachine/Devices/FlexibleIov/%s\",\"RequestType\":\"Add\","
                L"\"Settings\":{\"EmulatorId\":\"%s\",\"HostingModel\":\"External\"}}",
                instance_id + 1, class_id + 1) < 0)
            return E_UNEXPECTED;
    } else if (swprintf_s(request, ARRAYSIZE(request),
                L"{\"ResourcePath\":\"VirtualMachine/Devices/FlexibleIov/%s\",\"RequestType\":\"Remove\"}",
                instance_id + 1) < 0) {
        return E_UNEXPECTED;
    }
    return hcs_modify_vm(gpu->vm, request);
}

static void free_gpu(AsbGpuHdv *gpu)
{
#ifdef ASB_VULKAN_WORKER
    asb_gpu_broker_close(gpu->worker);
    if (gpu->mta) CoDecrementMTAUsage(gpu->mta);
#endif
    if (gpu->interrupt) CloseHandle(gpu->interrupt);
    if (gpu->doorbell) CloseHandle(gpu->doorbell);
    if (gpu->aperture) CloseHandle(gpu->aperture);
    if (gpu->module) FreeLibrary(gpu->module);
    HeapFree(GetProcessHeap(), 0, gpu);
}

#ifdef ASB_VULKAN_WORKER
static SRWLOCK display_lock = SRWLOCK_INIT;
static AsbGpuHdv *reservations;

AsbGpuBroker *asb_gpu_hdv_display(VmInstance *vm, LUID *adapter)
{
    AsbGpuBroker *broker = NULL;
    AcquireSRWLockShared(&display_lock);
    if (vm->hdv_gpu && vm->hdv_gpu->worker) {
        broker = vm->hdv_gpu->worker;
        asb_gpu_broker_retain(broker);
        *adapter = vm->hdv_gpu->adapter;
    }
    ReleaseSRWLockShared(&display_lock);
    return broker;
}

static void CALLBACK interrupt_ready(void *context, BOOLEAN timed_out)
{
    AsbGpuHdv *gpu = context;
    UINT64 address;
    UINT32 data;
    if (timed_out)
        return;
    AcquireSRWLockExclusive(&gpu->msi_lock);
    if (gpu->msi_control != ASB_MSIX_ENABLE || gpu->vector[3]) {
        gpu->pending = 1;
        ReleaseSRWLockExclusive(&gpu->msi_lock);
        return;
    }
    address = ((UINT64)gpu->vector[1] << 32) | gpu->vector[0];
    data = gpu->vector[2];
    gpu->pending = 0;
    ReleaseSRWLockExclusive(&gpu->msi_lock);
    if (address)
        gpu->deliver_interrupt(gpu->device, address, data);
}

static HRESULT start_worker(AsbGpuHdv *gpu)
{
    const LUID adapter = {0};
    UINT64 local_bytes = 0;
    UINT32 slots;
    const UINT64 bytes = asb_gpu_pool_bytes(gpu->dedicated_bytes, gpu->ram_bytes, &slots);
    if (!bytes || bytes > SIZE_MAX - ASB_HDV_GPU_CONTROL_BYTES) return E_INVALIDARG;
    const UINT64 size = bytes + ASB_HDV_GPU_CONTROL_BYTES;
    AsbSurfacePoolHeader *header;
    AsbHdvGpuControl *control;
    UINT32 read_only_bytes;
    HRESULT hr;

    UINT64 bar_size = 1;
    while (bar_size < bytes) bar_size <<= 1;
    gpu->aperture_mask = 0 - bar_size;
    gpu->aperture_pages = bytes / ASB_HDV_MMIO_PAGE;
    gpu->aperture = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL);
    if (!gpu->aperture)
        return HRESULT_FROM_WIN32(GetLastError());
    gpu->doorbell = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!gpu->doorbell)
        return HRESULT_FROM_WIN32(GetLastError());
    gpu->interrupt = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!gpu->interrupt)
        return HRESULT_FROM_WIN32(GetLastError());
    header = MapViewOfFile(gpu->aperture, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, (SIZE_T)size);
    if (!header)
        return HRESULT_FROM_WIN32(GetLastError());
    header->magic = ASB_SURFACE_POOL_MAGIC;
    GUID epoch;
    hr = CoCreateGuid(&epoch);
    if (FAILED(hr)) {
        UnmapViewOfFile(header);
        return hr;
    }
    memcpy(&header->epoch, &epoch, sizeof(header->epoch));
    header->bytes = bytes;
    header->version = ASB_STANDARD_SURFACE_VERSION;
    header->slots = slots;
    header->process_magic = ASB_PROCESS_POOL_MAGIC;
    header->process_slots = ASB_PROCESS_POOL_SLOTS;
    header->features = ASB_SURFACE_POOL_REQUIRED_FEATURES | ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION |
                       ASB_SURFACE_POOL_FEATURE_NATIVE_TEXTURE |
                       ASB_SURFACE_POOL_FEATURE_ALPHA8_SHARED | ASB_SURFACE_POOL_FEATURE_SHARED_VIDEO;
    if (!asb_surface_pool_layout(header->slots, &header->process_offset, &read_only_bytes)) {
        UnmapViewOfFile(header);
        return E_INVALIDARG;
    }
    gpu->read_only_pages = read_only_bytes / ASB_HDV_MMIO_PAGE;
    control = (AsbHdvGpuControl *)((BYTE *)header + bytes);
    header->features |= ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET;
    control->budget.magic = ASB_GPU_BUDGET_MAGIC;
    control->budget.epoch = header->epoch;
    control->budget.capacity = gpu->dedicated_bytes;
    control->budget.shared_capacity = gpu->ram_bytes;
    control->status = (UINT32)E_PENDING;
    hr = asb_gpu_broker_open_hdv(adapter, gpu->aperture, bytes, gpu->doorbell, gpu->interrupt, &local_bytes, &gpu->worker);
    if (SUCCEEDED(hr)) {
        hr = (HRESULT)control->status;
        memcpy(&gpu->adapter, &control->adapter_luid, sizeof(gpu->adapter));
        if (SUCCEEDED(hr) && (control->version != ASB_HDV_GPU_VERSION || control->epoch != header->epoch))
            hr = HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    }
    UnmapViewOfFile(header);
    if (SUCCEEDED(hr)) {
        AcquireSRWLockExclusive(&display_lock);
        for (AsbGpuHdv *current = reservations; current; current = current->next) {
            if (current->adapter.LowPart != gpu->adapter.LowPart || current->adapter.HighPart != gpu->adapter.HighPart)
                continue;
            UINT64 used = (UINT64)asb_gpu_broker_accepted_memory_mb(current->worker) << 20;
            local_bytes = used < local_bytes ? local_bytes - used : 0;
        }
        if (gpu->dedicated_bytes > local_bytes) hr = E_OUTOFMEMORY;
        else {
            gpu->next = reservations;
            reservations = gpu;
        }
        ReleaseSRWLockExclusive(&display_lock);
    }
    return hr;
}

static HRESULT register_device(AsbGpuHdv *gpu)
{
    InitializeHostFn initialize;
    CreateDeviceFn create;
    HRESULT hr;
    gpu->module = LoadLibraryExW(L"vmdevicehost.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!gpu->module) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        return hr;
    }
    initialize = (InitializeHostFn)GetProcAddress(gpu->module, "HdvInitializeDeviceHost");
    create = (CreateDeviceFn)GetProcAddress(gpu->module, "HdvCreateDeviceInstance");
    gpu->teardown_host = (TeardownHostFn)GetProcAddress(gpu->module, "HdvTeardownDeviceHost");
    gpu->map_range = (MapRangeFn)GetProcAddress(gpu->module, "HdvCreateSectionBackedMmioRange");
    gpu->unmap_range = (UnmapRangeFn)GetProcAddress(gpu->module, "HdvDestroySectionBackedMmioRange");
    gpu->deliver_interrupt = (DeliverInterruptFn)GetProcAddress(gpu->module, "HdvDeliverGuestInterrupt");
    gpu->register_doorbell = (RegisterDoorbellFn)GetProcAddress(gpu->module, "HdvRegisterDoorbell");
    gpu->unregister_doorbell = (UnregisterDoorbellFn)GetProcAddress(gpu->module, "HdvUnregisterDoorbell");
    if (!initialize || !create || !gpu->teardown_host || !gpu->map_range || !gpu->unmap_range ||
        !gpu->deliver_interrupt || !gpu->register_doorbell || !gpu->unregister_doorbell) {
        hr = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        return hr;
    }
    hr = start_worker(gpu);
    if (FAILED(hr))
        return hr;
    hr = CoIncrementMTAUsage(&gpu->mta);
    if (FAILED(hr)) return hr;
    hr = initialize(gpu->vm, &gpu->host);
    if (FAILED(hr))
        return hr;
    hr = create(gpu->host, HdvDeviceTypePCI, &gpu_class, &gpu->instance, &gpu_interface, gpu, &gpu->device);
    if (FAILED(hr))
        return hr;
    if (!RegisterWaitForSingleObject(&gpu->interrupt_wait, gpu->interrupt, interrupt_ready, gpu, INFINITE, WT_EXECUTEDEFAULT))
        return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}
#endif

int asb_gpu_hdv_memory_ceiling_mb(UINT64 *local_mb)
{
    if (local_mb) *local_mb = 0;
#ifdef ASB_VULKAN_WORKER
    MEMORYSTATUSEX memory = { sizeof(memory) };
    wchar_t path[MAX_PATH];
    UINT length = GetSystemDirectoryW(path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path) || !GlobalMemoryStatusEx(&memory)) return 0;
    const wchar_t *const modules[] = { L"\\vulkan-1.dll", L"\\vmdevicehost.dll" };
    for (UINT i = 0; i < ARRAYSIZE(modules); ++i) {
        if (wcscpy_s(path + length, ARRAYSIZE(path) - length, modules[i]) ||
            GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return 0;
    }
    int limit = asb_gpu_maximum_memory_mb(memory.ullTotalPhys);
    UINT64 local = asb_gpu_broker_local_memory() >> 20;
    if (local_mb) *local_mb = local;
    UINT64 host_mb = memory.ullTotalPhys >> 20;
    if (local < host_mb) host_mb = local;
    return host_mb < (UINT64)limit ? (int)host_mb : limit;
#else
    return 0;
#endif
}

ASB_API DWORD asb_gpu_hdv_accepted_memory_mb(VmInstance *vm)
{
#ifdef ASB_VULKAN_WORKER
    DWORD accepted = 0;
    AcquireSRWLockShared(&display_lock);
    if (vm && vm->running && vm->hdv_gpu)
        accepted = asb_gpu_broker_accepted_memory_mb(vm->hdv_gpu->worker);
    ReleaseSRWLockShared(&display_lock);
    return accepted;
#else
    (void)vm;
    return 0;
#endif
}

HRESULT asb_gpu_hdv_open(HCS_SYSTEM vm, UINT64 id, DWORD ram_mb, DWORD gpu_memory_mb, AsbGpuHdv **result)
{
    if (!vm || !id || !result || *result)
        return E_INVALIDARG;
#ifdef ASB_VULKAN_WORKER
    const HDV_PCI_PNP_ID identity = {ASB_HDV_GPU_VENDOR_ID, ASB_HDV_GPU_DEVICE_ID, 1, 0, 2, 3,
                                      ASB_HDV_GPU_VENDOR_ID, ASB_HDV_GPU_DEVICE_ID};
    AsbGpuHdv *gpu = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*gpu));
    if (!gpu)
        return E_OUTOFMEMORY;
    gpu->instance = gpu_class;
    memcpy(gpu->instance.Data4, &id, sizeof(id));
    gpu->dedicated_bytes = (UINT64)gpu_memory_mb << 20;
    gpu->ram_bytes = (UINT64)ram_mb << 20;
    gpu->vm = vm;
    gpu->identity = identity;
    *result = gpu;
    return register_device(gpu);
#else
    (void)ram_mb;
    (void)gpu_memory_mb;
    return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
#endif
}

HRESULT asb_gpu_hdv_attach(AsbGpuHdv *gpu)
{
    if (!gpu || !gpu->device || gpu->attach_requested)
        return E_NOT_VALID_STATE;
    gpu->attach_requested = TRUE;
    return modify_device(gpu, TRUE);
}

HRESULT asb_gpu_hdv_close(AsbGpuHdv **instance)
{
    AsbGpuHdv *gpu = instance ? *instance : NULL;
    HRESULT hr;
    if (!gpu)
        return S_OK;
    if (gpu->interrupt_wait) {
        if (!UnregisterWaitEx(gpu->interrupt_wait, INVALID_HANDLE_VALUE))
            return HRESULT_FROM_WIN32(GetLastError());
        gpu->interrupt_wait = NULL;
    }
    if (gpu->attach_requested && SUCCEEDED(modify_device(gpu, FALSE)))
        gpu->attach_requested = FALSE;
    if (gpu->host) {
        hr = gpu->teardown_host(gpu->host);
        if (FAILED(hr))
            return hr;
    }
#ifdef ASB_VULKAN_WORKER
    AcquireSRWLockExclusive(&display_lock);
    AsbGpuHdv **link = &reservations;
    while (*link && *link != gpu) link = &(*link)->next;
    if (*link) *link = gpu->next;
#endif
    *instance = NULL;
#ifdef ASB_VULKAN_WORKER
    ReleaseSRWLockExclusive(&display_lock);
#endif
    free_gpu(gpu);
    return S_OK;
}
