#include "backend.h"
#include "gpu-aperture.h"
#include "gpu-control.h"
#include "gpu-rpc.h"
#include "hdv-gpu.h"
#include "../transport/device-protocol.h"
#if defined(_WIN32)
#include <bcrypt.h>
#include <intrin.h>
#include <winternl.h>
#else
#include <sys/random.h>
#endif
#include <vector>
#include <cstdio>
#include <new>
#include <memory>
#include <array>
#include <bitset>
#include <algorithm>
#include <cwchar>
#include <iterator>
#include "umd-timing.h"
#pragma warning(push)
#pragma warning(disable : 4201)
#include <d3dkmthk.h>
#pragma warning(pop)

#if defined(__linux__)
static_assert(sizeof(D3DKMT_QUERYADAPTERINFO) == 24 && sizeof(D3DKMT_UMDFILENAMEINFO) == 1044);
extern "C" {
NTSTATUS APIENTRY D3DKMTCloseAdapter(const D3DKMT_CLOSEADAPTER *);
NTSTATUS APIENTRY D3DKMTCreateAllocation2(D3DKMT_CREATEALLOCATION *);
NTSTATUS APIENTRY D3DKMTCreateDevice(D3DKMT_CREATEDEVICE *);
NTSTATUS APIENTRY D3DKMTDestroyAllocation2(const D3DKMT_DESTROYALLOCATION2 *);
NTSTATUS APIENTRY D3DKMTDestroyDevice(const D3DKMT_DESTROYDEVICE *);
NTSTATUS APIENTRY D3DKMTEnumAdapters2(const D3DKMT_ENUMADAPTERS2 *);
NTSTATUS APIENTRY D3DKMTEscape(const D3DKMT_ESCAPE *);
NTSTATUS APIENTRY D3DKMTLock2(D3DKMT_LOCK2 *);
NTSTATUS APIENTRY D3DKMTQueryAdapterInfo(const D3DKMT_QUERYADAPTERINFO *);
NTSTATUS APIENTRY D3DKMTUnlock2(const D3DKMT_UNLOCK2 *);
}
#else
TRACELOGGING_DEFINE_PROVIDER(umdDiagnostics, "AppSandbox.GpuPv.Umd",
                             (0x4c3eb3b7, 0x6903, 0x4ec7, 0x9f, 0x86, 0x8f, 0xb2, 0xde, 0xba, 0x6c,
                              0x36));
#endif

namespace
{
class MetadataScope
{
  public:
    explicit MetadataScope(SRWLOCK &lock) : lock_(lock)
    {
        AcquireSRWLockExclusive(&lock_);
    }
    ~MetadataScope()
    {
        ReleaseSRWLockExclusive(&lock_);
    }

  private:
    SRWLOCK &lock_;
};
bool random_client(uint64_t *client)
{
#if defined(_WIN32)
    return BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(client), sizeof(*client),
                           BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0;
#else
    auto *destination = reinterpret_cast<uint8_t *>(client);
    size_t remaining = sizeof(*client);
    while (remaining) {
        auto count = getrandom(destination, remaining, 0);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        destination += count;
        remaining -= count;
    }
    return true;
#endif
}

bool is_asb_umd(const WCHAR *path)
{
    const auto *basename = wcsrchr(path, L'\\');
    const auto *slash = wcsrchr(path, L'/');
    if (slash && (!basename || slash > basename))
        basename = slash;
    basename = basename ? basename + 1 : path;
#if defined(_WIN32)
    return _wcsicmp(basename, L"asb_umd12.dll") == 0;
#else
    return wcscasecmp(basename, L"asb_umd12.so") == 0;
#endif
}

} // namespace

/* Private CPU-visible GPU buffers use the existing GPU aperture. A separate
 * KMT device owns their backing; the D3D runtime still owns its normal heaps,
 * queues and fences. No guest pointer crosses the worker protocol. */
struct AsbD3DPoolArena {
    enum Type : unsigned { Buffer, Rpc, LargeRpc, LargeBuffer, WriteBack, LargeWriteBack, WriteCombine, LargeWriteCombine, TypeCount };
    AsbD3DSharedBuffer backing;
    AsbD3DPoolArena *next = nullptr;
    static constexpr uint32_t largeUnits = 0x2000000 / 65536;
    std::bitset<largeUnits> used;
    bool empty() const noexcept { return used.none(); }
    bool retiring = false;
    Type type = Buffer;
};
struct AsbD3DPoolClient {
    D3DKMT_HANDLE adapter = 0, device = 0;
#if defined(_M_X64) && !defined(_M_ARM64EC)
    LUID adapterLuid{};
    bool displayNotify = false;
    HANDLE displayEvent = nullptr;
    PTP_WAIT displayWait = nullptr;
    SRWLOCK displayLock = SRWLOCK_INIT;

    void watch_display(uint64_t epoch)
    {
        MetadataScope lock(displayLock);
        if (displayWait) return;
        displayEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!displayEvent) return;
        const auto callback = [](PTP_CALLBACK_INSTANCE, void *context, PTP_WAIT wait, TP_WAIT_RESULT) {
            auto *pool = static_cast<AsbD3DPoolClient *>(context);
            {
                MetadataScope guard(pool->displayLock);
                if (!pool->displayWait) return;
                SetThreadpoolWait(wait, pool->displayEvent, nullptr);
            }
            AsbD3DBackend::start_display(pool->adapterLuid, pool->hdvClient.load());
        };
        displayWait = CreateThreadpoolWait(callback, this, nullptr);
        if (displayWait) {
            AsbGpuControlMessage message{ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION, ASB_HDV_GPU_DISPLAY_EVENT,
                epoch, hdvClient.load(), 0, 0, 0, reinterpret_cast<uintptr_t>(displayEvent), 0};
            D3DKMT_ESCAPE escape{};
            escape.hAdapter = adapter;
            escape.hDevice = device;
            escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
            escape.pPrivateDriverData = &message;
            escape.PrivateDriverDataSize = sizeof(message);
            if (D3DKMTEscape(&escape) >= 0 && message.type == ASB_GPU_CONTROL_COMPLETE && !message.status) {
                SetThreadpoolWait(displayWait, displayEvent, nullptr);
                return;
            }
            CloseThreadpoolWait(displayWait);
            displayWait = nullptr;
        }
        CloseHandle(displayEvent);
        displayEvent = nullptr;
    }
#endif
    std::atomic<uint64_t> hdvClient{0};
    std::atomic<bool> hdvRpcStaging{false};
    static constexpr uint32_t arenaBytes = 1024 * 1024, unitBytes = 65536,
                              largeArenaBytes = AsbD3DPoolArena::largeUnits * unitBytes;
    AsbD3DPoolArena *arenas[AsbD3DPoolArena::TypeCount] = {};
    SRWLOCK arenaLock = SRWLOCK_INIT;
    bool pendingType[AsbD3DPoolArena::TypeCount] = {};
    CONDITION_VARIABLE arenaChanged = CONDITION_VARIABLE_INIT;
    static HRESULT result(NTSTATUS status)
    {
        if (status >= 0)
            return S_OK;
        // Resource exhaustion is a recoverable D3D allocation failure. A raw
        // HRESULT_FROM_NT here is treated as a driver-internal error by the
        // runtime and removes an otherwise healthy graphics device.
        switch (static_cast<ULONG>(status)) {
        case 0xc0000017u: // STATUS_NO_MEMORY
        case 0xc000009au: // STATUS_INSUFFICIENT_RESOURCES
        case 0xc01e0100u: // STATUS_GRAPHICS_NO_VIDEO_MEMORY
            return E_OUTOFMEMORY;
        case 0xc00002b6u: // STATUS_DEVICE_REMOVED
            // D3D clients recognize the DXGI device-loss contract, not an NT
            // facility wrapper. A private pool device is lost with its epoch.
            return DXGI_ERROR_DEVICE_REMOVED;
        default:
            return HRESULT_FROM_NT(status);
        }
    }
    HRESULT open()
    {
        if (device)
            return S_OK;
        AsbUmdTiming timing("Pool.Open");
        D3DKMT_ADAPTERINFO adapters[64] = {};
        D3DKMT_ENUMADAPTERS2 enumeration = {};
        enumeration.NumAdapters = static_cast<UINT>(std::size(adapters));
        enumeration.pAdapters = adapters;
        HRESULT hr = result(D3DKMTEnumAdapters2(&enumeration));
        if (FAILED(hr))
            return hr;
        if (enumeration.NumAdapters > std::size(adapters))
            return E_UNEXPECTED;
        unsigned matches = 0;
        for (UINT i = 0; i < enumeration.NumAdapters; ++i) {
            D3DKMT_UMDFILENAMEINFO name = {};
            name.Version = KMTUMDVERSION_DX12;
            D3DKMT_QUERYADAPTERINFO query = {};
            query.hAdapter = adapters[i].hAdapter;
            query.Type = KMTQAITYPE_UMDRIVERNAME;
            query.pPrivateDriverData = &name;
            query.PrivateDriverDataSize = sizeof(name);
            if (D3DKMTQueryAdapterInfo(&query) >= 0 &&
                is_asb_umd(name.UmdFileName)) {
                ++matches;
                if (!adapter) {
                    adapter = adapters[i].hAdapter;
#if defined(_M_X64) && !defined(_M_ARM64EC)
                    adapterLuid = adapters[i].AdapterLuid;
#endif
                    continue;
                }
            }
            D3DKMT_CLOSEADAPTER close = {};
            close.hAdapter = adapters[i].hAdapter;
            D3DKMTCloseAdapter(&close);
        }
        // Windows can expose several KMT views of the same staged PV UMD.
        // The imported allocation's key/epoch is validated against our actual
        // pool by the worker; duplicate views are not a missing adapter.
        if (!matches || !adapter)
            return DXGI_ERROR_UNSUPPORTED;
        D3DKMT_CREATEDEVICE create = {};
        create.hAdapter = adapter;
        hr = result(D3DKMTCreateDevice(&create));
        if (SUCCEEDED(hr))
            device = create.hDevice;
        return hr;
    }
    HRESULT release_kernel(AsbD3DSharedBuffer *allocation)
    {
        HRESULT hr = S_OK;
        const auto client = hdvClient.load(std::memory_order_acquire);
        if (client && allocation->cpu) {
            hr = hdv_mapping(*allocation, client, ASB_GPU_CONTROL_SURFACE_CLOSED);
            if (allocation->rpcStorage)
                VirtualFree(allocation->rpcStorage, 0, MEM_RELEASE);
            *allocation = {};
            return hr;
        }
        if (allocation->cpu) {
            D3DKMT_UNLOCK2 unlock = {};
            unlock.hDevice = device;
            unlock.hAllocation = allocation->allocation;
            hr = result(D3DKMTUnlock2(&unlock));
        }
        if (allocation->resource || allocation->allocation) {
            D3DKMT_DESTROYALLOCATION2 destroy = {};
            destroy.hDevice = device;
            destroy.hResource = allocation->resource;
            if (!destroy.hResource) {
                destroy.phAllocationList = &allocation->allocation;
                destroy.AllocationCount = 1;
            }
            HRESULT released = result(D3DKMTDestroyAllocation2(&destroy));
            if (SUCCEEDED(hr))
                hr = released;
        }
        *allocation = {};
        return hr;
    }
    HRESULT surface_escape(AsbGpuSurfaceAdmission &message)
    {
        D3DKMT_ESCAPE escape = {};
        escape.hAdapter = adapter;
        escape.hDevice = device;
        escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
        escape.pPrivateDriverData = &message;
        escape.PrivateDriverDataSize = sizeof(message);
        return result(D3DKMTEscape(&escape));
    }
    HRESULT hdv_mapping(AsbD3DSharedBuffer &buffer, uint64_t client, uint32_t type,
                        void *local = nullptr, uint64_t object = 0)
    {
        AsbGpuSurfaceAdmission message = {};
        const bool publish = type != ASB_GPU_CONTROL_SURFACE_CLOSED && type != ASB_HDV_GPU_BIND_EXISTING;
        message.control = {ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION, type,
                           buffer.surface.epoch, client, 0, 0, 0, object, reinterpret_cast<uintptr_t>(local)};
        message.surface = buffer.surface;
        HRESULT status = surface_escape(message);
        if (FAILED(status))
            return status;
        const auto &m = message.control;
        if (m.magic != ASB_GPU_CONTROL_MAGIC || m.version != ASB_GPU_CONTROL_VERSION ||
            m.type != ASB_GPU_CONTROL_COMPLETE || m.epoch != buffer.surface.epoch ||
            m.client != client || m.sequence || m.reserved || m.object)
            return E_UNEXPECTED;
        if (m.status)
            return static_cast<HRESULT>(m.status);
        auto expected = buffer.surface;
        expected.flags &= ~ASB_SURFACE_RESERVED;
        if (memcmp(&expected, &message.surface, sizeof(expected)) || publish != bool(m.value) ||
            (local && m.value != reinterpret_cast<uintptr_t>(local)))
            return E_UNEXPECTED;
        buffer.surface = expected;
        if (publish)
            buffer.cpu = reinterpret_cast<void *>(static_cast<uintptr_t>(m.value));
        return S_OK;
    }
    HRESULT import_native_heap(const AsbStandardSurface &surface,
                               uint64_t epoch,uint64_t client,uint64_t &heap)
    {
        heap=0;
        AsbGpuSurfaceAdmission message{};
        message.control={ASB_GPU_CONTROL_MAGIC,ASB_GPU_CONTROL_VERSION,ASB_GPU_CONTROL_NATIVE_SHARE_OPEN,
                         epoch,client,0,0,0,0,0};
        message.surface=surface;
        const auto status=surface_escape(message);
        if(FAILED(status))return status;
        const auto &m=message.control;
        if(m.magic!=ASB_GPU_CONTROL_MAGIC||m.version!=ASB_GPU_CONTROL_VERSION||
            m.type!=ASB_GPU_CONTROL_COMPLETE||m.epoch!=epoch||m.client!=client||m.sequence||m.reserved||
            m.value)return E_UNEXPECTED;
        if(m.status)return !m.object?static_cast<HRESULT>(m.status):E_UNEXPECTED;
        if(std::memcmp(&message.surface,&surface,sizeof(surface)))return E_UNEXPECTED;
        heap=m.object;
        return heap?S_OK:E_UNEXPECTED;
    }
    HRESULT admit(AsbStandardSurface *surface, uint64_t epoch, uint64_t client, bool cancel = false,
                  uint64_t externalDevice = 0, bool *externalUnavailable = nullptr)
    {
        AsbGpuSurfaceAdmission message = {};
        message.control = {ASB_GPU_CONTROL_MAGIC,
                           ASB_GPU_CONTROL_VERSION,
                           cancel ? ASB_GPU_CONTROL_CANCEL_SURFACE
                                  : ASB_GPU_CONTROL_RESERVE_SURFACE,
                           epoch,
                           client,
                           0,
                           0,
                           0,
                           cancel ? 0 : externalDevice,
                           0};
        message.surface = *surface;
        HRESULT hr = surface_escape(message);
        if (FAILED(hr))
            return hr;
        const auto &m = message.control;
        if (m.magic != ASB_GPU_CONTROL_MAGIC || m.version != ASB_GPU_CONTROL_VERSION ||
            m.type != ASB_GPU_CONTROL_COMPLETE || m.epoch != epoch || m.client != client ||
            m.sequence || m.reserved || m.object || m.value)
            return E_UNEXPECTED;
        hr = static_cast<HRESULT>(m.status);
        if (FAILED(hr)) {
            if (externalUnavailable && externalDevice && (hr == E_NOTIMPL || hr == E_OUTOFMEMORY))
                *externalUnavailable = true;
            return hr;
        }
        if (!cancel) {
            auto original = message.surface;
            original.flags &= ~ASB_SURFACE_RESERVED;
            original.resource_key = 0;
            original.slot = 0;
            original.epoch = 0;
            if (memcmp(&original, surface, sizeof(original)) ||
                !(message.surface.flags & ASB_SURFACE_RESERVED) || !message.surface.resource_key ||
                !message.surface.epoch || !asb_surface_pool_layout(message.surface.slot + 1, nullptr, nullptr))
                return E_UNEXPECTED;
            *surface = message.surface;
        }
        return S_OK;
    }
    HRESULT allocate(uint64_t bytes, AsbD3DSharedBuffer *out, uint64_t epoch, uint64_t client,
                     bool padding = false, uint64_t externalDevice = 0,
                     bool *externalUnavailable = nullptr, bool writeCombine = false, void *pages = nullptr,
                     bool rpcOnly = false, bool existing = false)
    {
        if (!bytes || bytes > UINT64_MAX - (unitBytes - 1))
            return E_INVALIDARG;
        const uint64_t logicalBytes = (bytes + unitBytes - 1) & ~uint64_t(unitBytes - 1);
        if (padding && logicalBytes > UINT64_MAX - unitBytes)
            return E_INVALIDARG;
        AsbUmdTiming timing("Pool.Allocate", 0, static_cast<uint32_t>(bytes));
        HRESULT hr = open();
        if (FAILED(hr))
            return hr;
        *out = {};
        out->surface.magic = ASB_STANDARD_SURFACE_MAGIC;
        out->surface.version = ASB_STANDARD_SURFACE_VERSION;
        out->surface.kind = ASB_SURFACE_KIND_BUFFER;
        if (externalDevice)
            out->surface.flags = ASB_SURFACE_EXTERNAL_HEAP;
        if (writeCombine)
            out->surface.flags |= ASB_SURFACE_CPU_WRITE_COMBINE;
        out->logicalBytes = logicalBytes;
        out->surface.bytes = out->logicalBytes;
        if (padding)
            out->surface.bytes += unitBytes;
        hr = admit(&out->surface, epoch, client, false, externalDevice, externalUnavailable);
        if (FAILED(hr)) {
            *out = {};
            return timing.finish(hr);
        }
        auto reservation = out->surface;
        if (hdvClient.load(std::memory_order_acquire) == client) {
            if (rpcOnly && hdvRpcStaging.load(std::memory_order_acquire)) {
                out->rpcStorage = VirtualAlloc(nullptr, static_cast<SIZE_T>(out->surface.bytes),
                                               MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
                if (!out->rpcStorage)
                    hr = E_OUTOFMEMORY;
            }
            if (SUCCEEDED(hr)) {
                const auto type = out->rpcStorage ? ASB_HDV_GPU_PUBLISH_RPC :
                                  existing ? ASB_HDV_GPU_PUBLISH_EXISTING : ASB_HDV_GPU_PUBLISH_SURFACE;
                hr = hdv_mapping(*out, client, type, out->rpcStorage ? out->rpcStorage : pages, existing ? bytes : 0);
            }
            if (FAILED(hr)) {
                admit(&reservation, epoch, client, true);
                if (out->rpcStorage)
                    VirtualFree(out->rpcStorage, 0, MEM_RELEASE);
                *out = {};
                return timing.finish(hr);
            }
            return timing.finish(validate_mapping(out, writeCombine, existing));
        }
        D3DDDI_ALLOCATIONINFO2 info = {};
        info.pPrivateDriverData = &out->surface;
        info.PrivateDriverDataSize = sizeof(out->surface);
        D3DKMT_CREATEALLOCATION create = {};
        create.hDevice = device;
        create.NumAllocations = 1;
        create.pAllocationInfo2 = &info;
        create.Flags.CreateResource = 1;
        create.pPrivateDriverData = &out->surface;
        create.PrivateDriverDataSize = sizeof(out->surface);
        NTSTATUS created;
        {
            AsbUmdTiming createTiming("Pool.CreateAllocation", 0, static_cast<uint32_t>(bytes));
            created = D3DKMTCreateAllocation2(&create);
            createTiming.finish(result(created));
        }
        hr = result(created);
        if (FAILED(hr)) {
            admit(&reservation, epoch, client, true);
            *out = {};
            return timing.finish(hr);
        }
        out->resource = create.hResource;
        out->allocation = info.hAllocation;
        auto publication = reservation;
        publication.flags &= ~ASB_SURFACE_RESERVED;
        if (!out->allocation || !out->resource || !out->surface.resource_key ||
            !out->surface.epoch || (externalDevice && memcmp(&out->surface, &publication, sizeof(publication)))) {
            release(out);
            if (externalDevice)
                admit(&reservation, epoch, client, true);
            return E_UNEXPECTED;
        }
        D3DKMT_LOCK2 lock = {};
        lock.hDevice = device;
        lock.hAllocation = out->allocation;
        {
            AsbUmdTiming lockTiming("Pool.Lock", 0, static_cast<uint32_t>(bytes));
            NTSTATUS locked = D3DKMTLock2(&lock);
            lockTiming.finish(result(locked));
            hr = result(locked);
        }
        if (FAILED(hr)) {
            release(out);
            return timing.finish(hr);
        }
        out->cpu = lock.pData;
        return timing.finish(validate_mapping(out, writeCombine));
    }
    HRESULT validate_mapping(AsbD3DSharedBuffer *out, bool writeCombine, bool existing = false)
    {
#if defined(_WIN32)
        MEMORY_BASIC_INFORMATION mapping = {};
        SIZE_T mapped = out->cpu ? VirtualQuery(out->cpu, &mapping, sizeof(mapping)) : 0;
        if (!out->cpu || mapped != sizeof(mapping) ||
            (mapping.Protect & (PAGE_NOACCESS | PAGE_GUARD | PAGE_NOCACHE)) ||
            (existing ? (mapping.Protect & ~PAGE_WRITECOMBINE) != PAGE_READWRITE :
                        bool(mapping.Protect & PAGE_WRITECOMBINE) != writeCombine)) {
#else
        const auto address = reinterpret_cast<uintptr_t>(out->cpu);
        if (!address || !out->surface.bytes || out->surface.bytes > UINTPTR_MAX - address) {
#endif
            release(out);
            return DXGI_ERROR_UNSUPPORTED;
        }
        return S_OK;
    }
    static HRESULT prepare_aligned(AsbD3DBackend &backend, uint64_t hostDevice,
                            AsbD3DSharedBuffer *allocation, AsbD3DReply *reply,
                            bool anchorOnly = false, bool existing = false)
    {
        const uint64_t args[8] = {hostDevice, ASB_D3D_BUFFER_CPU_READ_WRITE, 0,
                                  allocation->logicalBytes, 0,
                                  anchorOnly ? ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR
                                             : ASB_D3D_SHARED_BUFFER_ALIGNED};
        HRESULT hr = backend.call(ASB_D3D_OPEN_SHARED_BUFFER, args, &allocation->surface,
                                  sizeof(allocation->surface), reply);
        if (FAILED(hr))
            return hr;
        const uint64_t offset = reply->values[2];
        if (!reply->values[0] || !reply->values[1] || reply->values[1] % unitBytes ||
            offset >= unitBytes || offset > allocation->surface.bytes - allocation->logicalBytes)
            return DXGI_ERROR_DEVICE_REMOVED;
        allocation->dataOffset = static_cast<uint32_t>(offset);
        if (!existing)
            allocation->cpu = static_cast<uint8_t *>(allocation->cpu) + allocation->dataOffset;
        return S_OK;
    }
    static bool claim(AsbD3DPoolArena *arena, uint32_t bytes, AsbD3DSharedBuffer *out)
    {
        const auto capacity = static_cast<uint32_t>(arena->backing.logicalBytes / unitBytes);
        if (arena->retiring)
            return false;
        const uint32_t units = (bytes + unitBytes - 1) / unitBytes;
        uint32_t run = 0;
        for (uint32_t i = 0; i < capacity; ++i) {
            run = arena->used.test(i) ? 0 : run + 1;
            if (run != units)
                continue;
            const uint32_t first = i + 1 - units;
            for (uint32_t j = first; j <= i; ++j)
                arena->used.set(j);
            *out = arena->backing;
            out->arena = arena;
            out->arenaOffset = first * unitBytes;
            out->arenaBytes = units * unitBytes;
            out->cpu = static_cast<uint8_t *>(out->cpu) + out->arenaOffset;
            return true;
        }
        return false;
    }
    HRESULT allocate_sliced(uint64_t bytes, AsbD3DSharedBuffer *out, uint64_t epoch,
                            uint64_t client, bool rpcOnly = false, AsbD3DBackend *alignedBackend = nullptr,
                            uint64_t hostDevice = 0, bool alignmentAnchor = false, bool writeCombine = false)
    {
        if (!bytes || bytes > largeArenaBytes)
            return allocate(bytes, out, epoch, client, alignedBackend != nullptr,0,nullptr,writeCombine,nullptr,rpcOnly);
        const bool large = bytes > arenaBytes / 8;
        const auto bufferType = alignedBackend
                                    ? (writeCombine ? (large ? AsbD3DPoolArena::LargeWriteCombine : AsbD3DPoolArena::WriteCombine)
                                                    : (large ? AsbD3DPoolArena::LargeWriteBack : AsbD3DPoolArena::WriteBack))
                                    : (large ? AsbD3DPoolArena::LargeBuffer : AsbD3DPoolArena::Buffer);
        const auto type = !rpcOnly ? bufferType :
            (bytes > arenaBytes / 4 ? AsbD3DPoolArena::LargeRpc : AsbD3DPoolArena::Rpc);
        uint32_t capacity = arenaBytes;
        AsbUmdTiming timing("Pool.Slice", 0, static_cast<uint32_t>(bytes));
        bool claimed = false, grow = false;
        AcquireSRWLockExclusive(&arenaLock);
        for (;;) {
            for (auto arena = arenas[type]; arena; arena = arena->next)
                if (claim(arena, static_cast<uint32_t>(bytes), out)) {
                    claimed = true;
                    break;
                }
            if (claimed || !pendingType[type])
                break;
#if defined(_WIN32)
            if (!SleepConditionVariableSRW(&arenaChanged, &arenaLock, INFINITE, 0)) {
                const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
                ReleaseSRWLockExclusive(&arenaLock);
                return timing.finish(hr);
            }
#else
            arenaChanged.wait(arenaLock);
#endif
        }
        if (!claimed) {
            while (capacity < bytes)
                capacity *= 2;
            if (rpcOnly)
                capacity = std::min<uint32_t>(capacity, ASB_GPU_RPC_MAX_FRAME);
            else if (large) {
                for (auto arena = arenas[type]; arena; arena = arena->next)
                    if (!arena->retiring && !arena->empty())
                        capacity = std::max(capacity, static_cast<uint32_t>(
                            std::min<uint64_t>(largeArenaBytes, arena->backing.logicalBytes * 2)));
            }
            pendingType[type] = true;
            grow = true;
        }
        ReleaseSRWLockExclusive(&arenaLock);
        if (grow) {
            auto candidate = std::unique_ptr<AsbD3DPoolArena>(new (std::nothrow) AsbD3DPoolArena);
            if (candidate)
                candidate->type = type;
            HRESULT hr = candidate ? allocate(capacity, &candidate->backing, epoch, client,
                                              alignedBackend != nullptr,0,nullptr,writeCombine,nullptr,rpcOnly)
                                   : E_OUTOFMEMORY;
            if (SUCCEEDED(hr) && alignedBackend) {
                AsbD3DReply reply = {};
                hr = prepare_aligned(*alignedBackend, hostDevice, &candidate->backing, &reply,
                                     alignmentAnchor);
                if (SUCCEEDED(hr))
                    candidate->backing.alignedParent = reply.values[0];
            }
            AcquireSRWLockExclusive(&arenaLock);
            pendingType[type] = false;
#if defined(_WIN32)
            WakeAllConditionVariable(&arenaChanged);
#else
            arenaChanged.notify_all();
#endif
            if (SUCCEEDED(hr) && claim(candidate.get(), static_cast<uint32_t>(bytes), out)) {
                candidate->next = arenas[type];
                arenas[type] = candidate.release();
                claimed = true;
            }
            ReleaseSRWLockExclusive(&arenaLock);
            if (candidate && candidate->backing.cpu) {
                if (candidate->backing.alignedParent) {
                    AsbD3DReply reply = {};
                    const uint64_t args[8] = {candidate->backing.alignedParent};
                    HRESULT released = alignedBackend->call(ASB_D3D_RELEASE, args, nullptr, 0, &reply);
                    if (FAILED(released))
                        hr = DXGI_ERROR_DEVICE_REMOVED;
                }
                release_kernel(&candidate->backing);
            }
            if (!claimed && FAILED(hr) && hr != E_OUTOFMEMORY)
                return timing.finish(hr);
        }
        if (!claimed)
            return timing.finish(allocate(bytes, out, epoch, client, alignedBackend != nullptr,0,nullptr,writeCombine,nullptr,rpcOnly));
        // Reuse follows the host's real retirement acknowledgment. Initialize
        // the entire slice, including alignment padding, before importing it.
        // RPC callers initialize their complete header and actual input.
        // Padding is never read or returned; no native GPU view is imported.
        if (!rpcOnly)
            memset(out->cpu, 0, out->arenaBytes);
        return timing.finish(S_OK);
    }
    HRESULT import_buffer(AsbD3DBackend &backend, uint64_t hostDevice, uint64_t type,
                          AsbD3DSharedBuffer *allocation, AsbD3DReply *reply)
    {
        const uint64_t args[8] = {hostDevice, type,
                                   allocation->dataOffset + allocation->arenaOffset,
                                   allocation->arenaBytes, allocation->alignedParent};
        return backend.call(ASB_D3D_OPEN_SHARED_BUFFER, args, &allocation->surface,
                            sizeof(allocation->surface), reply);
    }
    HRESULT retire_empty_arena(AsbD3DBackend &backend, AsbD3DPoolArena *drop, uint64_t *releasedArenaBytes)
    {
        HRESULT hr = S_OK;
        if (drop->backing.alignedParent) {
            const uint64_t args[8] = {drop->backing.alignedParent};
            AsbD3DReply reply = {};
            hr = backend.call(ASB_D3D_RELEASE, args, nullptr, 0, &reply);
        }
        // Keep the KMT allocation quarantined if native cleanup is uncertain.
        // The connection's final client retirement precedes pool destruction.
        if (FAILED(hr))
            return DXGI_ERROR_DEVICE_REMOVED;
        AcquireSRWLockExclusive(&arenaLock);
        for (auto entry = &arenas[drop->type]; *entry; entry = &(*entry)->next)
            if (*entry == drop) {
                *entry = drop->next;
                break;
            }
        ReleaseSRWLockExclusive(&arenaLock);
        const auto bytes = drop->backing.surface.bytes;
        hr = release_kernel(&drop->backing);
        if (SUCCEEDED(hr) && releasedArenaBytes)
            *releasedArenaBytes += bytes;
        delete drop;
        return hr;
    }
    HRESULT reclaim_idle_arenas(AsbD3DBackend &backend, uint64_t &releasedArenaBytes)
    {
        for (unsigned type = 0; type < AsbD3DPoolArena::TypeCount; ++type) {
            if (type == AsbD3DPoolArena::Rpc)
                continue;
            AsbD3DPoolArena *drop = nullptr;
            AcquireSRWLockExclusive(&arenaLock);
            for (auto arena = arenas[type]; arena; arena = arena->next)
                if (arena->empty() && !arena->retiring) {
                    arena->retiring = true;
                    drop = arena;
                    break;
                }
            ReleaseSRWLockExclusive(&arenaLock);
            if (!drop)
                continue;
            const HRESULT hr = retire_empty_arena(backend, drop, &releasedArenaBytes);
            if (FAILED(hr))
                return hr;
        }
        return S_OK;
    }
    HRESULT release(AsbD3DSharedBuffer *allocation, bool retired = false,
                    AsbD3DBackend *backend = nullptr, uint64_t *releasedArenaBytes = nullptr)
    {
        if (!allocation->arena)
            return release_kernel(allocation);
        auto arena = allocation->arena;
        AsbD3DPoolArena *drop = nullptr;
        AcquireSRWLockExclusive(&arenaLock);
        if (retired) {
            const uint32_t units = allocation->arenaBytes / unitBytes;
            const uint32_t first = allocation->arenaOffset / unitBytes;
            const uint64_t capacity = arena->backing.logicalBytes / unitBytes;
            if (!units || first >= capacity || units > capacity - first) {
                ReleaseSRWLockExclusive(&arenaLock);
                return E_UNEXPECTED;
            }
            for (uint32_t i = first; i < first + units; ++i) {
                if (!arena->used.test(i)) {
                    ReleaseSRWLockExclusive(&arenaLock);
                    return E_UNEXPECTED;
                }
            }
            for (uint32_t i = first; i < first + units; ++i)
                arena->used.reset(i);
            if (arena->empty())
                for (auto other = arenas[arena->type]; other; other = other->next)
                    if (other != arena && other->empty() && !other->retiring) {
                        drop = arena->type == AsbD3DPoolArena::LargeRpc &&
                            other->backing.logicalBytes < arena->backing.logicalBytes ? other : arena;
                        drop->retiring = true;
                        break;
                    }
        }
        // A failed native retirement quarantines its bits until connection
        // teardown. They must never be admitted to a different resource.
        *allocation = {};
        ReleaseSRWLockExclusive(&arenaLock);
        if (!drop)
            return S_OK;
        return backend ? retire_empty_arena(*backend, drop, releasedArenaBytes) : DXGI_ERROR_DEVICE_REMOVED;
    }
    ~AsbD3DPoolClient()
    {
#if defined(_M_X64) && !defined(_M_ARM64EC)
        if (displayWait) {
            auto wait = displayWait;
            {
                MetadataScope lock(displayLock);
                displayWait = nullptr;
                SetThreadpoolWait(wait, nullptr, nullptr);
            }
            WaitForThreadpoolWaitCallbacks(wait, TRUE);
            CloseThreadpoolWait(wait);
            CloseHandle(displayEvent);
        }
#endif
        if (!hdvClient.load(std::memory_order_acquire))
            for (auto head : arenas)
                for (auto arena = head; arena; arena = arena->next)
                    release_kernel(&arena->backing);
        if (device) {
            D3DKMT_DESTROYDEVICE destroy = {};
            destroy.hDevice = device;
            D3DKMTDestroyDevice(&destroy);
        }
        for (auto head : arenas)
            while (head) {
                auto arena = head;
                head = arena->next;
                if (arena->backing.rpcStorage)
                    VirtualFree(arena->backing.rpcStorage, 0, MEM_RELEASE);
                delete arena;
            }
        if (adapter) {
            D3DKMT_CLOSEADAPTER close = {};
            close.hAdapter = adapter;
            D3DKMTCloseAdapter(&close);
        }
    }
};

HRESULT AsbD3DBackend::pool_client(AsbD3DPoolClient **client)
{
    *client = pool_.load(std::memory_order_acquire);
    if (*client)
        return S_OK;
    MetadataScope lock(poolInitLock_);
    *client = pool_.load(std::memory_order_acquire);
    if (*client)
        return S_OK;
    auto candidate = std::unique_ptr<AsbD3DPoolClient>(new (std::nothrow) AsbD3DPoolClient);
    HRESULT status = candidate ? candidate->open() : E_OUTOFMEMORY;
    if (FAILED(status))
        return status;
    *client = candidate.release();
    pool_.store(*client, std::memory_order_release);
    return S_OK;
}
HRESULT AsbD3DBackend::create_shared_allocation(uint64_t device, uint64_t bytes, uint64_t type,
                                                AsbD3DSharedBuffer *allocation, AsbD3DReply *reply,
                                                bool alignedWriteBack, bool alignmentAnchor,
                                                bool externalHeap, bool writeCombine, void *pages, bool existing)
{
    if (!allocation || !reply || type < 2 ||
        type > ASB_D3D_BUFFER_CPU_READ_WRITE ||
        (externalHeap && (!device || type != ASB_D3D_BUFFER_CPU_READ_WRITE)))
        return E_INVALIDARG;
    alignedWriteBack = alignedWriteBack && type == ASB_D3D_BUFFER_CPU_READ_WRITE;
    if(writeCombine&&!alignedWriteBack)return E_INVALIDARG;
    if (pages && (!hdvWriteWatch_ || externalHeap || !alignedWriteBack)) return E_INVALIDARG;
    if (existing && (!pages || !hdvExistingHeap_ || writeCombine)) return E_INVALIDARG;
    HRESULT hr = connection_status();
    if (FAILED(hr))
        return hr;
    AsbD3DPoolClient *pool = nullptr;
    hr = pool_client(&pool);
    if (SUCCEEDED(hr)) {
        if (externalHeap) {
            bool unavailable = false;
            hr = pool->allocate(bytes, allocation, epoch_, client_, false, device, &unavailable,writeCombine);
            externalHeap = !unavailable;
        }
        if (!externalHeap) {
            const auto allocate = [&] {
                if (pages)
                    return pool->allocate(bytes, allocation, epoch_, client_, true, 0, nullptr, writeCombine, pages, false, existing);
                return pool->allocate_sliced(bytes, allocation, epoch_, client_, false,
                                                   alignedWriteBack ? this : nullptr, device,
                                                   alignmentAnchor,writeCombine);
            };
            hr = allocate();
            if (hr == E_OUTOFMEMORY) {
                uint64_t releasedArenaBytes = 0;
                const HRESULT retired = trim_shared_buffer_arenas(releasedArenaBytes);
                if (FAILED(retired))
                    hr = retired;
                else if (releasedArenaBytes)
                    hr = allocate();
            }
        }
    }
    if (FAILED(hr)) {
        if (!externalHeap || hr != E_OUTOFMEMORY)
            device_loss(hr);
        return hr;
    }
    if (externalHeap) {
        const uint64_t args[8] = {device, ASB_D3D_BUFFER_CPU_READ_WRITE, 0, allocation->logicalBytes,
                                  0, ASB_D3D_SHARED_BUFFER_EXTERNAL_HEAP};
        hr = call(ASB_D3D_OPEN_SHARED_BUFFER, args, &allocation->surface,
                  sizeof(allocation->surface), reply);
    } else
        hr = alignedWriteBack && !allocation->arena
                 ? pool->prepare_aligned(*this, device, allocation, reply, false, existing)
                 : pool->import_buffer(*this, device, type, allocation, reply);
    device_loss(hr);
    if (FAILED(hr))
        free_shared_buffer(allocation, true); // No submission can refer to a failed import.
    return hr;
}
HRESULT AsbD3DBackend::bind_existing_heap(AsbD3DSharedBuffer &allocation)
{
    if (!hdvExistingHeap_ || !allocation.cpu || allocation.arena)
        return E_INVALIDARG;
    AsbD3DPoolClient *pool = nullptr;
    const auto hr = pool_client(&pool);
    if (FAILED(hr))
        return hr;
    return pool->hdv_mapping(allocation, client_, ASB_HDV_GPU_BIND_EXISTING, nullptr, allocation.dataOffset);
}
HRESULT AsbD3DBackend::import_shared_aligned(uint64_t device, AsbD3DSharedBuffer *allocation,
                                            AsbD3DReply *reply)
{
    if (!allocation || !reply || !device || !allocation->cpu ||
        !allocation->logicalBytes || allocation->surface.bytes < allocation->logicalBytes ||
        allocation->surface.bytes - allocation->logicalBytes < 65536)
        return E_INVALIDARG;
    return AsbD3DPoolClient::prepare_aligned(*this, device, allocation, reply);
}
HRESULT AsbD3DBackend::trim_shared_buffer_arenas(uint64_t &releasedArenaBytes)
{
    auto pool = pool_.load(std::memory_order_acquire);
    if (!pool)
        return S_OK;
    const auto hr = pool->reclaim_idle_arenas(*this, releasedArenaBytes);
    device_loss(hr);
    return hr;
}
HRESULT AsbD3DBackend::free_shared_buffer(AsbD3DSharedBuffer *allocation, bool retired, uint64_t *releasedArenaBytes)
{
    if (!allocation)
        return E_INVALIDARG;
    auto pool = pool_.load(std::memory_order_acquire);
    HRESULT hr = pool ? pool->release(allocation, retired && SUCCEEDED(connection_status()), this, releasedArenaBytes)
                      : E_UNEXPECTED;
    device_loss(hr);
    return hr;
}
HRESULT AsbD3DBackend::reserve_surface(AsbStandardSurface *surface)
{
    if (!surface)
        return E_INVALIDARG;
    AsbD3DPoolClient *pool = nullptr;
    HRESULT hr = pool_client(&pool);
    if (SUCCEEDED(hr))
        hr = pool->admit(surface, epoch_, client_);
#if defined(_M_X64) && !defined(_M_ARM64EC)
    if (SUCCEEDED(hr) && displaySurface && surface->kind == 1)
        *displaySurface = surface->resource_key;
#endif
    device_loss(hr);
    return hr;
}
HRESULT AsbD3DBackend::import_native_heap(const AsbStandardSurface &surface,std::uint64_t &heap)
{
    AsbD3DPoolClient *pool=nullptr;
    auto status=pool_client(&pool);
    if(SUCCEEDED(status))status=pool->import_native_heap(surface,epoch_,client_,heap);
    device_loss(status);
    return status;
}
HRESULT AsbD3DBackend::cancel_surface(const AsbStandardSurface &surface)
{
    AsbD3DPoolClient *pool = nullptr;
    HRESULT hr = pool_client(&pool);
    auto reservation = surface;
    return SUCCEEDED(hr) ? pool->admit(&reservation, epoch_, client_, true) : hr;
}

/* Ordinary KMT allocation/escape access works for restricted graphics apps.
 * The metadata lock covers client admission only; each accepted RPC owns a
 * separate frame and waits for its own kernel receipt without a shared lock. */
namespace
{
// A replacement cleanup connection can address the original client while
// older receipts are still in flight. Allocate tickets across this DLL's
// connections so those requests cannot alias by client/sequence.
std::atomic<uint64_t> asbNextRpcSequence{1};
uint64_t asb_allocate_rpc_sequence()
{
    uint64_t sequence = asbNextRpcSequence.load(std::memory_order_relaxed);
    while (sequence && !asbNextRpcSequence.compare_exchange_weak(sequence, sequence + 1,
                                                                 std::memory_order_relaxed,
                                                                 std::memory_order_relaxed)) {
    }
    return sequence; // Exhaustion leaves the process-wide allocator at zero.
}
uint64_t asb_allocate_command_scope()
{
    static std::atomic<uint64_t> next{1};
    uint64_t serial = next.load(std::memory_order_relaxed);
    do {
        if (!serial || serial == UINT64_MAX)
            return 0;
    } while (!next.compare_exchange_weak(serial, serial + 1, std::memory_order_relaxed));
    return serial;
}
} // namespace

HRESULT AsbD3DBackend::bind_rpc_channel(uint64_t *epoch, uint32_t *features)
{
    MetadataScope lock(rpcInfoLock_);
    AsbD3DPoolClient *pool = nullptr;
    HRESULT hr = pool_client(&pool);
    if (FAILED(hr))
        return hr;
    AsbGpuControlMessage message = {ASB_GPU_CONTROL_MAGIC,
                                    ASB_GPU_CONTROL_VERSION,
                                    ASB_GPU_CONTROL_RPC_INFO,
                                    0,
                                    client_,
                                    0,
                                    0,
                                    0,
                                    0,
                                    0};
    D3DKMT_ESCAPE escape = {};
    escape.hAdapter = pool->adapter;
    escape.hDevice = pool->device;
    escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    escape.pPrivateDriverData = &message;
    escape.PrivateDriverDataSize = sizeof(message);
    hr = AsbD3DPoolClient::result(D3DKMTEscape(&escape));
    if (FAILED(hr))
        return hr;
    if (message.magic != ASB_GPU_CONTROL_MAGIC || message.version != ASB_GPU_CONTROL_VERSION ||
        message.type != ASB_GPU_CONTROL_COMPLETE || message.client != client_ || message.sequence ||
        message.reserved)
        return E_UNEXPECTED;
    hr = static_cast<HRESULT>(message.status);
    if (FAILED(hr))
        return hr;
    if (!message.epoch || message.object != ASB_GPU_RPC_MAGIC ||
        !(message.value & ASB_GPU_RPC_FEATURE) || message.value > UINT32_MAX)
        return DXGI_ERROR_UNSUPPORTED;
    *epoch = message.epoch;
    *features = static_cast<uint32_t>(message.value);
    if (message.value & ASB_HDV_GPU_RPC_MAPPING) {
        pool->hdvRpcStaging.store((message.value & ASB_HDV_GPU_RPC_STAGING) != 0, std::memory_order_release);
        pool->hdvClient.store(client_, std::memory_order_release);
#if defined(_M_X64) && !defined(_M_ARM64EC)
        pool->displayNotify = (message.value & ASB_HDV_GPU_RPC_DISPLAY_NOTIFY) != 0;
#endif
    }
    rpcBoundClient_.store(client_, std::memory_order_release);
    return S_OK;
}

#if defined(_WIN32)
HRESULT AsbD3DBackend::sample_clock(std::uint64_t &frequency, std::uint64_t &ticks)
{
    frequency = ticks = 0;
    AsbD3DPoolClient *pool = nullptr;
    const auto opened = pool_client(&pool);
    if (FAILED(opened)) return opened;
    D3DKMT_QUERYCLOCKCALIBRATION query{};
    query.hAdapter = pool->adapter;
    const auto status = AsbD3DPoolClient::result(D3DKMTQueryClockCalibration(&query));
    if (FAILED(status)) return status;
    if (!query.ClockData.GpuFrequency) return DXGI_ERROR_UNSUPPORTED;
    frequency = query.ClockData.GpuFrequency;
    ticks = query.ClockData.GpuClockCounter;
    return S_OK;
}
#endif
HRESULT AsbD3DBackend::publish_clock_anchor()
{
#if defined(_M_ARM64) || defined(_M_ARM64EC) || defined(_M_X64)
    if (!rpcTransport_ || rpcBoundClient_.load(std::memory_order_acquire) != client_)
        return DXGI_ERROR_UNSUPPORTED;
    AsbGpuClockAnchor anchor = {};
#if defined(_M_ARM64) || defined(_M_ARM64EC)
    LARGE_INTEGER frequency = {};
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0 ||
        frequency.QuadPart > UINT32_MAX)
        return DXGI_ERROR_UNSUPPORTED;
    anchor.qpc_frequency = static_cast<uint32_t>(frequency.QuadPart);
    anchor.bracket_ticks = UINT32_MAX;
    constexpr int cntfrq = 0x5f00;
    constexpr int cntvct = 0x5f02;
    __try {
        const uint64_t counterFrequency = _ReadStatusReg(cntfrq);
        if (!counterFrequency || counterFrequency > UINT32_MAX)
            return DXGI_ERROR_UNSUPPORTED;
        anchor.counter_frequency = static_cast<uint32_t>(counterFrequency);
        for (unsigned i = 0; i < 8; ++i) {
            LARGE_INTEGER qpc = {};
            __isb(_ARM64_BARRIER_SY);
            const uint64_t before = _ReadStatusReg(cntvct);
            __isb(_ARM64_BARRIER_SY);
            if (!QueryPerformanceCounter(&qpc) || qpc.QuadPart <= 0)
                return DXGI_ERROR_UNSUPPORTED;
            __isb(_ARM64_BARRIER_SY);
            const uint64_t after = _ReadStatusReg(cntvct);
            if (after >= before && after - before < anchor.bracket_ticks) {
                anchor.qpc = static_cast<uint64_t>(qpc.QuadPart);
                anchor.counter = before + (after - before) / 2;
                anchor.bracket_ticks = static_cast<uint32_t>(after - before);
            }
        }
    } __except (GetExceptionCode() == EXCEPTION_ILLEGAL_INSTRUCTION
                   ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return DXGI_ERROR_UNSUPPORTED;
    }
    if (!anchor.qpc)
        return DXGI_ERROR_UNSUPPORTED;
#else
    if (!hdv_)
        return DXGI_ERROR_UNSUPPORTED;
#endif
    AsbD3DPoolClient *pool = nullptr;
    HRESULT hr = pool_client(&pool);
    if (FAILED(hr))
        return hr;
    const uint64_t sequence = asb_allocate_rpc_sequence();
    if (!sequence)
        return DXGI_ERROR_DEVICE_REMOVED;
    anchor.control = {ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION,
                      ASB_GPU_CONTROL_CLOCK_ANCHOR, epoch_, client_, sequence, 0, 0, 0, 0};
    D3DKMT_ESCAPE escape = {};
    escape.hAdapter = pool->adapter;
    escape.hDevice = pool->device;
    escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    escape.pPrivateDriverData = &anchor;
    escape.PrivateDriverDataSize = hdv_ ? sizeof(anchor.control) : sizeof(anchor);
    hr = AsbD3DPoolClient::result(D3DKMTEscape(&escape));
    if (FAILED(hr))
        return hr;
    const auto &reply = anchor.control;
    if (reply.magic != ASB_GPU_CONTROL_MAGIC || reply.version != ASB_GPU_CONTROL_VERSION ||
        reply.type != ASB_GPU_CONTROL_COMPLETE || reply.epoch != epoch_ ||
        reply.client != client_ || reply.sequence != sequence || reply.reserved ||
        reply.object || reply.value)
        return E_UNEXPECTED;
    return static_cast<HRESULT>(reply.status);
#else
    return DXGI_ERROR_UNSUPPORTED;
#endif
}

HRESULT AsbD3DBackend::rpc_channel(uint32_t op, const uint64_t (&args)[8], const void *input,
                                   uint32_t inputBytes, AsbD3DReply *reply, void *output,
                                   uint32_t capacity)
{
    AsbUmdTiming timing("Backend.rpc", op, inputBytes);
    if (poisoned_)
        return timing.finish(DXGI_ERROR_DEVICE_REMOVED);
    if (inputBytes > ASB_GPU_RPC_DATA_CAP || capacity > ASB_GPU_RPC_DATA_CAP ||
        (inputBytes && !input) || (capacity && !output) || !reply)
        return timing.finish(E_INVALIDARG);
    if (rpcBoundClient_.load(std::memory_order_acquire) != client_) {
        uint64_t epoch = 0;
        uint32_t features = 0;
        HRESULT hr = bind_rpc_channel(&epoch, &features);
        if (FAILED(hr))
            return timing.finish(hr);
        if (epoch != epoch_)
            return timing.finish(DXGI_ERROR_DEVICE_REMOVED);
    }
    AsbD3DPoolClient *pool = nullptr;
    HRESULT hr = pool_client(&pool);
    if (FAILED(hr))
        return timing.finish(hr);
    const uint32_t payloadBytes = inputBytes > capacity ? inputBytes : capacity;
    const uint32_t frameBytes = ASB_GPU_RPC_DATA_OFFSET + payloadBytes;
    AsbD3DSharedBuffer allocation = {};
    hr = pool->allocate_sliced(frameBytes, &allocation, epoch_, client_, true);
    if (FAILED(hr))
        return timing.finish(hr);
    bool retired = false;
    struct FrameOwner {
        AsbD3DPoolClient *pool;
        AsbD3DSharedBuffer *allocation;
        bool *retired;
        AsbD3DBackend *backend;
        ~FrameOwner()
        {
            if (FAILED(pool->release(allocation, *retired, backend)))
                backend->poisoned_ = true;
        }
    } owner{pool, &allocation, &retired, this};
    uint64_t sequence = asb_allocate_rpc_sequence();
    if (!sequence) {
        retired = true;
        poisoned_ = true;
        return timing.finish(DXGI_ERROR_DEVICE_REMOVED);
    }
    AsbGpuRpcFrame frame = {};
    frame.magic = ASB_GPU_RPC_MAGIC;
    frame.version = ASB_GPU_RPC_VERSION;
    frame.epoch = epoch_;
    frame.client = client_;
    frame.sequence = sequence;
    frame.frame_bytes = frameBytes;
    frame.input_bytes = inputBytes;
    frame.output_capacity = capacity;
    AsbD3DRequest request = {};
    request.sequence = sequence;
    request.epoch = epoch_;
    request.client = client_;
    request.opcode = op;
    request.dataBytes = inputBytes;
    memcpy(request.args, args, sizeof(request.args));
    static_assert(sizeof(request) == sizeof(frame.request), "RPC request layout");
    static_assert(sizeof(*reply) == sizeof(frame.reply), "RPC reply layout");
    memcpy(frame.request, &request, sizeof(request));
    if (timing.enabled) {
        timing.client = client_;
        timing.sequence = sequence;
        timing.locked = AsbUmdTiming::clock();
    }
    auto bytes = static_cast<uint8_t *>(allocation.cpu);
    // KMT CPU mappings may retain aperture memory attributes on Windows ARM.
    // Use the existing aligned scalar accessor, including for short tails.
    asb_gpu_write(bytes, &frame, sizeof(frame));
    if (inputBytes)
        asb_gpu_write(bytes + ASB_GPU_RPC_DATA_OFFSET, input, inputBytes);
    asb_gpu_barrier();
    if (timing.enabled)
        timing.published = AsbUmdTiming::clock();
    AsbGpuControlMessage message = {ASB_GPU_CONTROL_MAGIC,
                                    ASB_GPU_CONTROL_VERSION,
                                    hdvWriteWatch_ && op == static_cast<uint32_t>(asb::DeviceOperation::ExecuteRecordings)
                                        ? ASB_HDV_GPU_EXECUTE : ASB_GPU_CONTROL_RPC_CALL,
                                    epoch_,
                                    client_,
                                    sequence,
                                    0,
                                    0,
                                    (allocation.surface.resource_key << 32) |
                                        allocation.surface.slot,
                                    (uint64_t(allocation.arenaOffset) << 32) | frameBytes};
    D3DKMT_ESCAPE escape = {};
    escape.hAdapter = pool->adapter;
    escape.hDevice = pool->device;
    escape.Type = D3DKMT_ESCAPE_DRIVERPRIVATE;
    escape.pPrivateDriverData = &message;
    escape.PrivateDriverDataSize = sizeof(message);
    hr = AsbD3DPoolClient::result(D3DKMTEscape(&escape));
    if (timing.enabled)
        timing.notified = AsbUmdTiming::clock();
    if (FAILED(hr)) {
        poisoned_ = true;
        return timing.finish(hr);
    }
    if (message.magic != ASB_GPU_CONTROL_MAGIC || message.version != ASB_GPU_CONTROL_VERSION ||
        message.type != ASB_GPU_CONTROL_COMPLETE || message.client != client_ ||
        message.sequence != sequence || message.epoch != epoch_ || message.reserved) {
        poisoned_ = true;
        return timing.finish(DXGI_ERROR_DEVICE_REMOVED);
    }
    hr = static_cast<HRESULT>(message.status);
    if (FAILED(hr)) {
        // Only a kernel receipt proving non-dispatch permits immediate reuse.
        // Cancellation without that proof quarantines this frame's range.
        retired = !message.object && message.value == ASB_GPU_RPC_NOT_ACCEPTED;
        if (!retired)
            poisoned_ = true;
        return timing.finish(hr);
    }
    asb_gpu_barrier();
    AsbGpuRpcFrame completed = {};
    asb_gpu_read(&completed, bytes, sizeof(completed));
    if (message.object || message.value || !asb_gpu_rpc_completed(&frame, &completed)) {
        poisoned_ = true;
        return timing.finish(DXGI_ERROR_DEVICE_REMOVED);
    }
    memcpy(reply, completed.reply, sizeof(*reply));
    if (reply->dataBytes > capacity || reply->dataBytes > payloadBytes) {
        poisoned_ = true;
        return timing.finish(E_UNEXPECTED);
    }
    if (reply->dataBytes)
        asb_gpu_read(output, bytes + ASB_GPU_RPC_DATA_OFFSET, reply->dataBytes);
    retired = true;
#if defined(_M_X64) && !defined(_M_ARM64EC)
    if (pool->displayNotify && !reply->status && op == ASB_D3D_OPEN_PRIMARY_SURFACE)
        pool->watch_display(epoch_);
#endif
    return timing.finish(static_cast<HRESULT>(reply->status));
}

HRESULT AsbD3DBackend::open()
{
    AsbUmdTiming timing("Backend.Open");
    if (rpcTransport_)
        return poisoned_ ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
    close();
    if (!random_client(&client_) || !client_)
        return E_FAIL;
    uint64_t epoch = 0;
    uint32_t features = 0;
    HRESULT hr = bind_rpc_channel(&epoch, &features);
    if (FAILED(hr)) {
        close();
        return hr;
    }
    rpcTransport_ = true;
    if ((features & ASB_GPU_RPC_REQUIRED_FEATURES) != ASB_GPU_RPC_REQUIRED_FEATURES) {
        close();
        return DXGI_ERROR_UNSUPPORTED;
    }
    hdv_ = (features & ASB_HDV_GPU_RPC_MAPPING) != 0;
    hdvWriteWatch_ = hdv_ && (features & ASB_HDV_GPU_RPC_WRITE_WATCH) != 0;
    hdvExistingHeap_ = hdvWriteWatch_ && (features & ASB_HDV_GPU_RPC_EXISTING_HEAP) != 0;
    epoch_ = epoch;
    poisoned_ = false;
    clientRetired_ = false;
    return S_OK;
}

HRESULT AsbD3DBackend::call(uint32_t op, const uint64_t (&args)[8], const void *input,
                            uint32_t inputBytes, AsbD3DReply *reply, void *output,
                            uint32_t capacity)
{
    AsbUmdTiming timing("Backend.call", op, inputBytes);
    HRESULT hr = call_impl(op, args, input, inputBytes, reply, output, capacity);
    device_loss(hr);
    return timing.finish(hr);
}

HRESULT AsbD3DBackend::call_impl(uint32_t op, const uint64_t (&args)[8], const void *input,
                                 uint32_t inputBytes, AsbD3DReply *reply, void *output,
                                 uint32_t capacity)
{
    if (!reply || inputBytes > ASB_GPU_RPC_DATA_CAP || (inputBytes && !input) ||
        capacity > ASB_GPU_RPC_DATA_CAP || (capacity && !output))
        return E_INVALIDARG;
    *reply = {};
    if (!rpcTransport_ || poisoned_)
        return DXGI_ERROR_DEVICE_REMOVED;
    return rpc(op, args, input, inputBytes, reply, output, capacity);
}

HRESULT AsbD3DBackend::rpc(uint32_t op, const uint64_t (&args)[8], const void *input,
                           uint32_t inputBytes, AsbD3DReply *reply, void *output, uint32_t capacity)
{
    HRESULT hr = rpc_channel(op, args, input, inputBytes, reply, output, capacity);
    return SUCCEEDED(hr) && poisoned_.load(std::memory_order_acquire)
               ? DXGI_ERROR_DEVICE_REMOVED
               : hr;
}

HRESULT AsbD3DBackend::connection_status() const
{
    return rpcTransport_ && !poisoned_.load(std::memory_order_acquire) ? S_OK
                                                                       : DXGI_ERROR_DEVICE_REMOVED;
}

void AsbD3DBackend::close()
{
    rpcTransport_ = false;
    epoch_ = client_ = 0;
    rpcBoundClient_.store(0, std::memory_order_release);
    delete pool_.exchange(nullptr, std::memory_order_acq_rel);
}
HRESULT AsbD3DBackend::retire_lost_client()
{
    AsbD3DBackend cleanup;
    HRESULT retired = E_OUTOFMEMORY;
    try {
        retired = cleanup.open();
        if (SUCCEEDED(retired)) {
            if (cleanup.epoch_ == epoch_) {
                cleanup.client_ = client_;
                const uint64_t args[8] = {};
                AsbD3DReply reply = {};
                retired = cleanup.rpc(ASB_D3D_RELEASE_CLIENT, args, nullptr, 0, &reply);
            } else
                retired = S_FALSE; // A replacement worker owns no old survivors.
        }
    } catch (const std::bad_alloc &) {
        retired = E_OUTOFMEMORY;
    }
    cleanup.close(); // Do not recursively retire the temporary endpoint.
#if defined(_WIN32)
    TraceLoggingWrite(umdDiagnostics, "ClientRetirement", TraceLoggingLevel(4),
                      TraceLoggingUInt64(client_, "Client"), TraceLoggingUInt64(epoch_, "Epoch"),
                      TraceLoggingBool(true, "ReplacementChannel"),
                      TraceLoggingHexUInt32(static_cast<uint32_t>(retired), "Status"));
#endif
    return retired;
}
void AsbD3DBackend::device_loss(HRESULT status)
{
    if (status != DXGI_ERROR_DEVICE_REMOVED && status != DXGI_ERROR_DEVICE_RESET &&
        static_cast<uint32_t>(status) != 0xd00002b6u &&
        !poisoned_.load(std::memory_order_acquire))
        return;
    poisoned_ = true;
    bool expected = false;
    if (hdv_ || !rpcTransport_ || !client_ || clientRetired_ ||
        !cleanupInProgress_.compare_exchange_strong(expected, true))
        return;
    // Frameworks can retain removed D3D devices indefinitely. Retire native
    // identities on first loss, rather than waiting for the final COM release
    // or for every other graphics device in the process to disappear. Actual
    // GPU uses still retain their backing through the existing fence leases.
    clientRetired_ = SUCCEEDED(retire_lost_client());
    cleanupInProgress_ = false;
}
AsbD3DBackend::~AsbD3DBackend()
{
    if (!hdv_ && rpcTransport_ && client_ && !clientRetired_) {
        const uint64_t args[8] = {};
        AsbD3DReply reply = {};
        HRESULT retired = poisoned_ ? DXGI_ERROR_DEVICE_REMOVED
                                    : call(ASB_D3D_RELEASE_CLIENT, args, nullptr, 0, &reply);
        if (FAILED(retired) && !clientRetired_)
            retire_lost_client();
    }
    close();
}
