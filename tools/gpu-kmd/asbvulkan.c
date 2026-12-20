#define DXGKDDI_INTERFACE_VERSION 0xb004
#include <ntifs.h>
#include <dispmprt.h>
#include <ntstrsafe.h>
#include "hdv-gpu.h"
#include "gpu-rpc.h"

#define ASB_TAG 'GbsA'

typedef struct {
    DXGKRNL_INTERFACE dx;
    KMUTEX lock;
    KEVENT completion;
    KEVENT *queueWaiters[ASB_GPU_CONTROL_MAX_PENDING];
    UINT64 waiting;
    KSPIN_LOCK clockLock;
    LIST_ENTRY displayEvents;
    UINT64 displaySession;
    AsbGpuClockAnchor clock;
    volatile LONG64 nextClock;
    PULONG doorbell;
    AsbHdvGpuControl *control;
    AsbSurfacePoolHeader *header;
    PHYSICAL_ADDRESS pool;
    uint32_t metadata, slots;
    UINT64 poolBytes, epoch, nextDevice;
    SIZE_T dedicatedBytes, sharedBytes;
    ULONG nextProcess;
    LIST_ENTRY processes;
    volatile LONG failed;
    volatile LONG powered;
} Adapter;

typedef struct {
    LIST_ENTRY link;
    ULONG key, pid, references;
    PEPROCESS owner;
} Process;

typedef struct {
    Adapter *adapter;
    Process *process;
    UINT64 id, client;
    LIST_ENTRY displayLink;
    PKEVENT displayEvent;
    LIST_ENTRY mappings;
    LIST_ENTRY watched;
    LIST_ENTRY rpc;
} Device;

typedef struct {
    LIST_ENTRY link;
    AsbStandardSurface surface;
    PVOID address;
    LIST_ENTRY binding;
    PMDL pages;
    PUCHAR system;
    PUCHAR snapshot;
    ULONG gpuOffset;
} Mapping;

static NTSTATUS add_device(PDEVICE_OBJECT pdo, PVOID *context)
{
    UNREFERENCED_PARAMETER(pdo);
    Adapter *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), ASB_TAG);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    InitializeListHead(&a->processes);
    InitializeListHead(&a->displayEvents);
    KeInitializeMutex(&a->lock, 0);
    KeInitializeSpinLock(&a->clockLock);
    KeInitializeEvent(&a->completion, SynchronizationEvent, FALSE);
    *context = a;
    return STATUS_SUCCESS;
}

static void notify_display_locked(Adapter *a, Device *registered)
{
    if (IsListEmpty(&a->displayEvents) || !a->powered || a->failed || !a->control)
        return;
    AsbHdvGpuControl *control = a->control;
    const UINT64 session = READ_REGISTER_ULONG64(&control->displaySession);
    if (!session) {
        a->displaySession = 0;
        return;
    }
    if (!registered && session == a->displaySession)
        return;
    const UINT64 client = READ_REGISTER_ULONG64(&control->displayClient);
    if (!client || READ_REGISTER_ULONG64(&control->displaySession) != session)
        return;
    if (session == a->displaySession) {
        if (registered && registered->client == client)
            KeSetEvent(registered->displayEvent, IO_NO_INCREMENT, FALSE);
        return;
    }
    a->displaySession = session;
    for (LIST_ENTRY *link = a->displayEvents.Flink; link != &a->displayEvents; link = link->Flink) {
        Device *device = CONTAINING_RECORD(link, Device, displayLink);
        if (device->client == client) {
            KeSetEvent(device->displayEvent, IO_NO_INCREMENT, FALSE);
            break;
        }
    }
}

static void set_display_event(Device *device, PKEVENT event)
{
    Adapter *a = device->adapter;
    PKEVENT previous = device->displayEvent;
    if (!previous && !event)
        return;
    KIRQL irql;
    KeAcquireSpinLock(&a->clockLock, &irql);
    if (previous)
        RemoveEntryList(&device->displayLink);
    device->displayEvent = event;
    if (event) {
        InsertHeadList(&a->displayEvents, &device->displayLink);
        notify_display_locked(a, device);
    }
    KeReleaseSpinLock(&a->clockLock, irql);
    if (previous)
        ObDereferenceObject(previous);
}

static NTSTATUS stop_device(PVOID context)
{
    Adapter *a = context;
    InterlockedExchange(&a->powered, 0);
    KeSetEvent(&a->completion, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    KIRQL irql;
    KeAcquireSpinLock(&a->clockLock, &irql);
    AsbHdvGpuControl *control = a->control;
    a->control = NULL;
    for (UINT i = 0; i < ASB_GPU_CONTROL_MAX_PENDING; ++i)
        if (a->queueWaiters[i]) KeSetEvent(a->queueWaiters[i], IO_NO_INCREMENT, FALSE);
    a->displaySession = 0;
    a->clock.qpc = 0;
    a->nextClock = 0;
    KeReleaseSpinLock(&a->clockLock, irql);
    while (!IsListEmpty(&a->displayEvents))
        set_display_event(CONTAINING_RECORD(a->displayEvents.Flink, Device, displayLink), NULL);
    if (control)
        MmUnmapIoSpace(control, ASB_HDV_GPU_CONTROL_BYTES);
    if (a->header)
        MmUnmapIoSpace(a->header, a->metadata);
    if (a->doorbell)
        MmUnmapIoSpace(a->doorbell, PAGE_SIZE);
    a->header = NULL;
    a->doorbell = NULL;
    KeReleaseMutex(&a->lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS start_device(PVOID context, PDXGK_START_INFO start, PDXGKRNL_INTERFACE dx,
                             PULONG sources, PULONG children)
{
    Adapter *a = context;
    DXGK_DEVICE_INFO info;
    PHYSICAL_ADDRESS control = {0}, doorbell = {0}, pool = {0};
    UINT64 barBytes = 0;
    UNREFERENCED_PARAMETER(start);
    NTSTATUS status = dx->DxgkCbGetDeviceInformation(dx->DeviceHandle, &info);
    if (!NT_SUCCESS(status))
        return status;
    if (!info.TranslatedResourceList || info.TranslatedResourceList->Count != 1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PCM_PARTIAL_RESOURCE_LIST list = &info.TranslatedResourceList->List[0].PartialResourceList;
    for (ULONG i = 0; i < list->Count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
        if (d->Type != CmResourceTypeMemory && d->Type != CmResourceTypeMemoryLarge)
            continue;
        ULONGLONG base;
        const ULONGLONG size = RtlCmDecodeMemIoResource(d, &base);
        if (!size || !base || base > (UINT64)MAXLONGLONG || size - 1 > (UINT64)MAXLONGLONG - base)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (size == PAGE_SIZE)
            doorbell.QuadPart = (LONGLONG)base;
        else if (size == ASB_HDV_GPU_CONTROL_BYTES)
            control.QuadPart = (LONGLONG)base;
        else if (size > ASB_HDV_GPU_CONTROL_BYTES && !(size & (size - 1))) {
            if (barBytes)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            pool.QuadPart = (LONGLONG)base;
            barBytes = size;
        }
    }
    if (!barBytes || !control.QuadPart || !doorbell.QuadPart)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    AsbSurfacePoolHeader header;
    PVOID first = MmMapIoSpaceEx(pool, PAGE_SIZE, PAGE_READONLY | PAGE_NOCACHE);
    if (!first)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlCopyMemory(&header, first, sizeof(header));
    MmUnmapIoSpace(first, PAGE_SIZE);
    if (!asb_surface_pool_valid(&header, barBytes, &a->metadata))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    a->dx = *dx;
    a->pool = pool;
    a->doorbell = MmMapIoSpaceEx(doorbell, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    a->control = MmMapIoSpaceEx(control, ASB_HDV_GPU_CONTROL_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
    a->header = MmMapIoSpaceEx(pool, a->metadata, PAGE_READONLY | PAGE_NOCACHE);
    if (!a->control || !a->doorbell || !a->header) {
        stop_device(a);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!RtlEqualMemory(&header, a->header, sizeof(header)) || a->control->epoch != header.epoch ||
        a->control->version != ASB_HDV_GPU_VERSION || a->control->status ||
        a->control->submitted != a->control->completed) {
        stop_device(a);
        return STATUS_DEVICE_PROTOCOL_ERROR;
    }
    a->dedicatedBytes = a->sharedBytes = 0;
    if (header.features & ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET) {
        AsbGpuBudgetPage budget;
        RtlCopyMemory(&budget, &a->control->budget, sizeof(budget));
        if (!asb_gpu_budget_valid(&header, a->metadata, &budget) ||
            (budget.capacity | budget.shared_capacity) & (PAGE_SIZE - 1)) {
            stop_device(a);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        a->dedicatedBytes = (SIZE_T)budget.capacity;
        a->sharedBytes = (SIZE_T)min(budget.shared_capacity, header.bytes);
    }
    a->poolBytes = header.bytes;
    a->slots = header.slots;
    a->epoch = header.epoch;
    InterlockedExchange(&a->failed, 0);
    InterlockedExchange(&a->powered, 1);
    *sources = *children = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS remove_device(PVOID context)
{
    ExFreePoolWithTag(context, ASB_TAG);
    return STATUS_SUCCESS;
}

static BOOLEAN interrupt(PVOID context, ULONG message)
{
    Adapter *a = context;
    if (message || !a->powered)
        return FALSE;
    a->dx.DxgkCbQueueDpc(a->dx.DeviceHandle);
    return TRUE;
}

static VOID dpc(PVOID context)
{
    Adapter *a = context;
    KeSetEvent(&a->completion, IO_NO_INCREMENT, FALSE);
    KeAcquireSpinLockAtDpcLevel(&a->clockLock);
    for (UINT64 mask = a->waiting; mask; mask &= mask - 1) {
        ULONG index;
        if (_BitScanForward64(&index, mask) && a->control &&
            READ_REGISTER_ULONG((PULONG)&a->control->queueStatus[index]) != ASB_HDV_GPU_QUEUE_PENDING)
            KeSetEvent(a->queueWaiters[index], IO_NO_INCREMENT, FALSE);
    }
    notify_display_locked(a, NULL);
    KeReleaseSpinLockFromDpcLevel(&a->clockLock);
    a->dx.DxgkCbNotifyDpc(a->dx.DeviceHandle);
}

static NTSTATUS exchange(Adapter *a, Process *process, UINT64 device, AsbGpuSurfaceAdmission *packet)
{
    AsbHdvGpuControl *control = a->control;
    if (a->failed || !a->powered || !control || READ_REGISTER_ULONG((PULONG)&control->status) ||
        READ_REGISTER_ULONG64(&control->epoch) != a->epoch)
        return STATUS_DEVICE_REMOVED;
    const UINT64 sequence = READ_REGISTER_ULONG64(&control->submitted);
    if (sequence != READ_REGISTER_ULONG64(&control->completed) || sequence == UINT64_MAX)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    UINT index = (UINT)(sequence % ASB_GPU_CONTROL_MAX_PENDING);
    AsbHdvGpuRequest request = {process ? process->pid : 0, process ? process->key : 0, device, *packet};
    KeClearEvent(&a->completion);
    RtlCopyMemory(&control->requests[index], &request, sizeof(request));
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG64(&control->submitted, sequence + 1);
    WRITE_REGISTER_ULONG(a->doorbell, 1);
    for (;;) {
        const UINT64 completed = READ_REGISTER_ULONG64(&control->completed);
        if (a->failed || !a->powered || READ_REGISTER_ULONG((PULONG)&control->status) ||
            READ_REGISTER_ULONG64(&control->epoch) != a->epoch)
            return STATUS_DEVICE_REMOVED;
        if (completed == sequence + 1)
            break;
        if (completed != sequence)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        LARGE_INTEGER wait;
        wait.QuadPart = -10000;
        KeWaitForSingleObject(&a->completion, Executive, KernelMode, FALSE, &wait);
    }
    KeMemoryBarrier();
    RtlCopyMemory(packet, &control->replies[index], sizeof(*packet));
    const AsbGpuControlMessage *reply = &packet->control;
    const BOOLEAN clock = request.message.control.type == ASB_GPU_CONTROL_QUERY_CLOCK;
    const UINT expected = clock ? ASB_GPU_CONTROL_CLOCK_SAMPLE :
        request.message.control.type == ASB_GPU_CONTROL_QUERY_MEMORY ? ASB_GPU_CONTROL_MEMORY_INFO : ASB_GPU_CONTROL_COMPLETE;
    if (READ_REGISTER_ULONG64(&control->completed) != sequence + 1 ||
        READ_REGISTER_ULONG64(&control->submitted) != sequence + 1 ||
        reply->magic != ASB_GPU_CONTROL_MAGIC || reply->version != ASB_GPU_CONTROL_VERSION ||
        reply->type != expected || (!clock && reply->client != request.message.control.client) ||
        reply->sequence != request.message.control.sequence || reply->reserved ||
        (!reply->status && reply->epoch != a->epoch))
        return STATUS_DEVICE_PROTOCOL_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS synchronize_clock(Adapter *a)
{
    if (a->failed || !a->powered || !a->control)
        return STATUS_DEVICE_REMOVED;
    if (!(a->control->capabilities & ASB_HDV_GPU_CLOCK)) {
        a->nextClock = MAXLONGLONG;
        return STATUS_NOT_SUPPORTED;
    }
    KIRQL irql;
    const UINT64 now = KeQueryInterruptTime();
    if (now < (UINT64)a->nextClock) {
        KeAcquireSpinLock(&a->clockLock, &irql);
        const BOOLEAN calibrated = a->clock.qpc != 0;
        KeReleaseSpinLock(&a->clockLock, irql);
        return calibrated ? STATUS_SUCCESS : STATUS_RETRY;
    }
    a->nextClock = now + 1000000;
    AsbGpuClockAnchor anchor = {0};
    for (UINT i = 0; i < 3; ++i) {
        AsbGpuSurfaceAdmission packet = {{ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION,
            ASB_GPU_CONTROL_QUERY_CLOCK, a->epoch, 0, a->control->submitted + 1}};
        LARGE_INTEGER frequency;
        LONGLONG before = KeQueryPerformanceCounter(&frequency).QuadPart;
        NTSTATUS status = exchange(a, NULL, 0, &packet);
        LONGLONG after = KeQueryPerformanceCounter(NULL).QuadPart;
        if (!NT_SUCCESS(status))
            return status;
        if (packet.control.status || !packet.control.client || !packet.control.value ||
            frequency.QuadPart <= 0 || frequency.QuadPart > MAXULONG)
            return STATUS_NOT_SUPPORTED;
        if (before <= 0 || after < before || after - before > frequency.QuadPart / 100 ||
            (anchor.qpc && after - before >= anchor.bracket_ticks))
            continue;
        anchor.control = packet.control;
        anchor.counter = packet.control.value;
        anchor.counter_frequency = 1000000000;
        anchor.qpc = before + (after - before) / 2;
        anchor.qpc_frequency = (UINT32)frequency.QuadPart;
        anchor.bracket_ticks = (UINT32)(after - before);
        if (anchor.bracket_ticks <= anchor.qpc_frequency / 10000)
            break;
    }
    if (!anchor.qpc)
        return STATUS_RETRY;
    KeAcquireSpinLock(&a->clockLock, &irql);
    if (a->powered && !a->failed) {
        a->clock = anchor;
        a->nextClock = KeQueryInterruptTime() + 10000000;
    }
    KeReleaseSpinLock(&a->clockLock, irql);
    return STATUS_SUCCESS;
}

static Process *acquire_process(Adapter *a)
{
    PEPROCESS owner = PsGetCurrentProcess();
    for (LIST_ENTRY *link = a->processes.Flink; link != &a->processes; link = link->Flink) {
        Process *process = CONTAINING_RECORD(link, Process, link);
        if (process->owner == owner) {
            if (process->references == MAXULONG)
                return NULL;
            ++process->references;
            return process;
        }
    }
    if (a->nextProcess == MAXULONG)
        return NULL;
    Process *process = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*process), ASB_TAG);
    if (!process)
        return NULL;
    process->key = ++a->nextProcess;
    process->pid = HandleToULong(PsGetProcessId(owner));
    process->owner = owner;
    process->references = 1;
    ObReferenceObject(owner);
    InsertTailList(&a->processes, &process->link);
    return process;
}

static void release_process(Adapter *a, Process *process)
{
    if (--process->references)
        return;
    RemoveEntryList(&process->link);
    AsbGpuSurfaceAdmission packet = {0};
    packet.control.magic = ASB_GPU_CONTROL_MAGIC;
    packet.control.version = ASB_GPU_CONTROL_VERSION;
    packet.control.epoch = a->epoch;
    packet.control.type = ASB_GPU_CONTROL_PROCESS_EXIT;
    exchange(a, process, 0, &packet);
    ObDereferenceObject(process->owner);
    ExFreePoolWithTag(process, ASB_TAG);
}

static NTSTATUS create_device(HANDLE adapter, DXGKARG_CREATEDEVICE *args)
{
    Adapter *a = adapter;
    Device *device = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*device), ASB_TAG);
    if (!device)
        return STATUS_INSUFFICIENT_RESOURCES;
    device->adapter = a;
    InitializeListHead(&device->mappings);
    InitializeListHead(&device->watched);
    InitializeListHead(&device->rpc);
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    if (a->nextDevice != UINT64_MAX)
        device->id = ++a->nextDevice;
    KeReleaseMutex(&a->lock, FALSE);
    if (!device->id) {
        ExFreePoolWithTag(device, ASB_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    args->hDevice = device;
    return STATUS_SUCCESS;
}

static void release_pages(Mapping *mapping)
{
    if (mapping->pages) {
        if (mapping->pages->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(mapping->pages);
        IoFreeMdl(mapping->pages);
        mapping->pages = NULL;
    }
    if (mapping->snapshot) {
        ExFreePoolWithTag(mapping->snapshot, ASB_TAG);
        mapping->snapshot = NULL;
    }
}

static NTSTATUS bind_pages(Mapping *mapping, PVOID address, BOOLEAN rpc, ULONG bytes, BOOLEAN existing)
{
    MEMORY_BASIC_INFORMATION info;
    SIZE_T returned;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || BYTE_OFFSET(address) ||
        (ULONG_PTR)address > (ULONG_PTR)MmHighestUserAddress - bytes)
        return STATUS_INVALID_PARAMETER;
    NTSTATUS status = ZwQueryVirtualMemory(ZwCurrentProcess(), address, MemoryBasicInformation,
                                          &info, sizeof(info), &returned);
    if (!NT_SUCCESS(status))
        return status;
    if ((info.Type != MEM_PRIVATE && !(existing && info.Type == MEM_MAPPED)) || info.State != MEM_COMMIT ||
        (info.Protect & ~PAGE_WRITECOMBINE) != PAGE_READWRITE ||
        info.RegionSize < bytes || (ULONG_PTR)address - (ULONG_PTR)info.BaseAddress > info.RegionSize - bytes)
        return STATUS_INVALID_PARAMETER;
    mapping->pages = IoAllocateMdl(address, bytes, FALSE, FALSE, NULL);
    if (!mapping->pages)
        return STATUS_INSUFFICIENT_RESOURCES;
    __try {
        MmProbeAndLockPages(mapping->pages, UserMode, IoModifyAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        IoFreeMdl(mapping->pages);
        mapping->pages = NULL;
        return GetExceptionCode();
    }
    if (mapping->pages->MdlFlags & MDL_IO_SPACE)
        return STATUS_INVALID_PARAMETER;
    mapping->system = MmGetSystemAddressForMdlSafe(mapping->pages, NormalPagePriority | MdlMappingNoExecute);
    if (!mapping->system)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (rpc)
        return STATUS_SUCCESS;
    mapping->snapshot = ExAllocatePool2(POOL_FLAG_PAGED | POOL_FLAG_USE_QUOTA, bytes, ASB_TAG);
    return mapping->snapshot ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

static NTSTATUS execute(Device *device, AsbGpuSurfaceAdmission *packet)
{
    LIST_ENTRY *head = &device->watched;
    for (LIST_ENTRY *link = head->Flink; link != head; link = link->Flink) {
        Mapping *mapping = CONTAINING_RECORD(link, Mapping, binding);
        ULONG bytes = MmGetMdlByteCount(mapping->pages);
        RtlCopyMemory(mapping->snapshot, mapping->system, bytes);
        RtlCopyMemory((PUCHAR)mapping->address + mapping->gpuOffset, mapping->snapshot, bytes);
    }
    NTSTATUS status = exchange(device->adapter, device->process, device->id, packet);
    if (!NT_SUCCESS(status) || packet->control.status)
        return status;
    for (LIST_ENTRY *link = head->Flink; link != head; link = link->Flink) {
        Mapping *mapping = CONTAINING_RECORD(link, Mapping, binding);
        PUCHAR gpu = (PUCHAR)mapping->address + mapping->gpuOffset;
        SIZE_T offset = 0, bytes = MmGetMdlByteCount(mapping->pages);
        while (offset < bytes) {
            offset += RtlCompareMemory(mapping->snapshot + offset, gpu + offset, bytes - offset);
            SIZE_T start = offset;
            while (offset < bytes && mapping->snapshot[offset] != gpu[offset])
                ++offset;
            if (offset > start)
                RtlCopyMemory(mapping->system + start, gpu + start, offset - start);
        }
    }
    KeMemoryBarrier();
    return status;
}

static NTSTATUS rpc_call(Device *device, AsbGpuSurfaceAdmission *packet)
{
    AsbGpuControlMessage *msg = &packet->control;
    LIST_ENTRY *head = &device->rpc;
    PUCHAR system = NULL, gpu = NULL;
    ULONG output = 0;
    if (!IsListEmpty(head)) {
        const ULONG offset = (ULONG)(msg->value >> 32);
        const ULONG bytes = (ULONG)msg->value;
        for (LIST_ENTRY *link = head->Flink; link != head; link = link->Flink) {
            Mapping *mapping = CONTAINING_RECORD(link, Mapping, binding);
            if (mapping->surface.slot != (ULONG)msg->object || mapping->surface.resource_key != (msg->object >> 32))
                continue;
            if (!asb_gpu_rpc_range_valid(mapping->surface.bytes, offset, bytes))
                return STATUS_INVALID_PARAMETER;
            system = mapping->system + offset;
            gpu = (PUCHAR)mapping->address + offset;
            break;
        }
        if (!system)
            return STATUS_NOT_FOUND;
        AsbGpuRpcFrame frame;
        RtlCopyMemory(&frame, system, sizeof(frame));
        if (frame.frame_bytes != bytes || frame.input_bytes > bytes - ASB_GPU_RPC_DATA_OFFSET ||
            frame.output_capacity > bytes - ASB_GPU_RPC_DATA_OFFSET)
            return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(gpu, &frame, sizeof(frame));
        if (frame.input_bytes)
            RtlCopyMemory(gpu + ASB_GPU_RPC_DATA_OFFSET, system + ASB_GPU_RPC_DATA_OFFSET, frame.input_bytes);
        output = frame.output_capacity;
    }
    Adapter *a = device->adapter;
    if (!a->control || !a->powered || a->failed)
        return STATUS_DEVICE_REMOVED;
    const BOOLEAN submit = msg->type == ASB_HDV_GPU_EXECUTE;
    const BOOLEAN watched = submit && !IsListEmpty(&device->watched);
    const UINT index = (UINT)(READ_REGISTER_ULONG64(&a->control->submitted) % ASB_GPU_CONTROL_MAX_PENDING);
    const BOOLEAN notify = submit && !watched && !a->queueWaiters[index] &&
        (a->control->capabilities & ASB_HDV_GPU_QUEUE_NOTIFY);
    msg->type = notify ? ASB_HDV_GPU_EXECUTE : ASB_GPU_CONTROL_RPC_CALL;
    NTSTATUS status = watched ? execute(device, packet) : exchange(a, device->process, device->id, packet);
    if (system && NT_SUCCESS(status) && !msg->status) {
        RtlCopyMemory(system, gpu, sizeof(AsbGpuRpcFrame));
        if (output)
            RtlCopyMemory(system + ASB_GPU_RPC_DATA_OFFSET, gpu + ASB_GPU_RPC_DATA_OFFSET, output);
    }
    if (notify && NT_SUCCESS(status) && !msg->status && msg->value == ASB_HDV_GPU_QUEUE_PENDING) {
        KEVENT done;
        KIRQL irql;
        const UINT64 epoch = a->epoch;
        const UINT64 bit = UINT64_C(1) << index;
        KeInitializeEvent(&done, SynchronizationEvent, FALSE);
        KeAcquireSpinLock(&a->clockLock, &irql);
        a->queueWaiters[index] = &done;
        a->waiting |= bit;
        KeReleaseSpinLock(&a->clockLock, irql);
        msg->value = 0;
        for (;;) {
            if (!a->powered || a->failed || !a->control || a->epoch != epoch ||
                READ_REGISTER_ULONG((PULONG)&a->control->status) || READ_REGISTER_ULONG64(&a->control->epoch) != epoch) {
                status = STATUS_DEVICE_REMOVED;
                break;
            }
            const ULONG result = READ_REGISTER_ULONG((PULONG)&a->control->queueStatus[index]);
            if (result != ASB_HDV_GPU_QUEUE_PENDING) {
                msg->status = result;
                break;
            }
            LARGE_INTEGER timeout;
            timeout.QuadPart = -1000000;
            KeReleaseMutex(&a->lock, FALSE);
            KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout);
            KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
        }
        KeAcquireSpinLock(&a->clockLock, &irql);
        a->waiting &= ~bit;
        a->queueWaiters[index] = NULL;
        KeReleaseSpinLock(&a->clockLock, irql);
    }
    return status;
}

static NTSTATUS unmap(Adapter *a, Mapping *mapping)
{
    if (mapping->pages) {
        if (mapping->binding.Flink)
            RemoveEntryList(&mapping->binding);
        release_pages(mapping);
    }
    NTSTATUS status = a->dx.DxgkCbUnmapMemory(a->dx.DeviceHandle, mapping->address);
    if (NT_SUCCESS(status)) {
        RemoveEntryList(&mapping->link);
        ExFreePoolWithTag(mapping, ASB_TAG);
    }
    return status;
}

static NTSTATUS destroy_device(HANDLE handle)
{
    Device *device = handle;
    Adapter *a = device->adapter;
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    set_display_event(device, NULL);
    if (device->client) {
        KAPC_STATE state;
        BOOLEAN attach = device->process->owner != PsGetCurrentProcess();
        if (attach)
            KeStackAttachProcess(device->process->owner, &state);
        while (!IsListEmpty(&device->mappings)) {
            Mapping *mapping = CONTAINING_RECORD(device->mappings.Flink, Mapping, link);
            if (!NT_SUCCESS(unmap(a, mapping))) {
                InterlockedExchange(&a->failed, 1);
                RemoveEntryList(&mapping->link);
                ExFreePoolWithTag(mapping, ASB_TAG);
            }
        }
        if (attach)
            KeUnstackDetachProcess(&state);
        AsbGpuSurfaceAdmission packet = {0};
        packet.control.magic = ASB_GPU_CONTROL_MAGIC;
        packet.control.version = ASB_GPU_CONTROL_VERSION;
        packet.control.epoch = a->epoch;
        packet.control.client = device->client;
        packet.control.type = ASB_GPU_CONTROL_CLIENT_EXIT;
        exchange(a, device->process, device->id, &packet);
    }
    if (device->process)
        release_process(a, device->process);
    KeReleaseMutex(&a->lock, FALSE);
    ExFreePoolWithTag(device, ASB_TAG);
    return STATUS_SUCCESS;
}

static BOOLEAN buffer_fits(const Adapter *a, UINT64 bytes, BOOLEAN existing)
{
    if (!bytes || bytes > MAXULONG || a->poolBytes <= a->metadata)
        return FALSE;
    if (existing)
        bytes = ((bytes + 65535) & ~UINT64_C(65535)) + 65536;
    return bytes <= MAXULONG && bytes <= a->poolBytes - a->metadata;
}

static NTSTATUS publish(Adapter *a, Device *device, AsbGpuSurfaceAdmission *packet)
{
    AsbStandardSurface surface = packet->surface;
    if (surface.kind != ASB_SURFACE_KIND_BUFFER || surface.slot >= a->slots || !(surface.flags & ASB_SURFACE_RESERVED) ||
        !buffer_fits(a, surface.bytes, FALSE) || surface.bytes % 65536 ||
        surface.epoch != a->epoch || !surface.resource_key)
        return STATUS_INVALID_PARAMETER;
    const BOOLEAN rpc = packet->control.type == ASB_HDV_GPU_PUBLISH_RPC;
    const BOOLEAN existing = packet->control.type == ASB_HDV_GPU_PUBLISH_EXISTING;
    const UINT64 bytes = existing ? packet->control.object : surface.bytes;
    PVOID local = (PVOID)(ULONG_PTR)packet->control.value;
    if (existing && (!local || surface.flags != ASB_SURFACE_RESERVED || !bytes || bytes % PAGE_SIZE ||
                     bytes > surface.bytes || surface.bytes != ((bytes + 65535) & ~UINT64_C(65535)) + 65536))
        return STATUS_INVALID_PARAMETER;
    if (rpc && (!local || surface.flags != ASB_SURFACE_RESERVED ||
                surface.bytes > ((ASB_GPU_RPC_MAX_FRAME + 65535u) & ~65535u)))
        return STATUS_INVALID_PARAMETER;
    packet->control.type = ASB_HDV_GPU_PUBLISH_SURFACE;
    packet->control.object = 0;
    packet->control.value = 0;
    NTSTATUS status = exchange(a, device->process, device->id, packet);
    if (!NT_SUCCESS(status) || packet->control.status)
        return status;
    surface.flags &= ~ASB_SURFACE_RESERVED;
    AsbSurfacePoolEntry *entries = (AsbSurfacePoolEntry *)(a->header + 1);
    AsbSurfacePoolEntry entry = entries[surface.slot];
    if (!RtlEqualMemory(&surface, &packet->surface, sizeof(surface)) ||
        !RtlEqualMemory(&surface, &entry.surface, sizeof(surface)) ||
        entry.offset < a->metadata || entry.offset % 65536 || entry.offset > a->poolBytes - surface.bytes)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    Mapping *mapping = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*mapping), ASB_TAG);
    if (mapping) {
        mapping->surface = surface;
        PHYSICAL_ADDRESS address = a->pool;
        address.QuadPart += (LONGLONG)entry.offset;
        if (local)
            status = bind_pages(mapping, local, rpc, (ULONG)bytes, existing);
        if (NT_SUCCESS(status))
            status = a->dx.DxgkCbMapMemory(a->dx.DeviceHandle, address, (ULONG)surface.bytes, FALSE, !local,
                !local && (surface.flags & ASB_SURFACE_CPU_WRITE_COMBINE) ? MmWriteCombined : MmCached, &mapping->address);
        if (NT_SUCCESS(status)) {
            InsertTailList(&device->mappings, &mapping->link);
            if (local && !existing)
                InsertTailList(rpc ? &device->rpc : &device->watched, &mapping->binding);
            packet->control.value = (ULONG_PTR)(local ? local : mapping->address);
            return status;
        }
        release_pages(mapping);
        ExFreePoolWithTag(mapping, ASB_TAG);
    } else {
        status = STATUS_INSUFFICIENT_RESOURCES;
    }
    packet->control.type = ASB_GPU_CONTROL_SURFACE_CLOSED;
    exchange(a, device->process, device->id, packet);
    return status;
}

static NTSTATUS dispatch(Device *device, AsbGpuSurfaceAdmission *packet, ULONG size)
{
    Adapter *a = device->adapter;
    Process *process = device->process;
    AsbGpuControlMessage *msg = &packet->control;
    if (msg->magic != ASB_GPU_CONTROL_MAGIC || msg->version != ASB_GPU_CONTROL_VERSION ||
        !msg->client || msg->reserved || msg->status)
        return STATUS_INVALID_PARAMETER;
    if (process && process->owner != PsGetCurrentProcess())
        return STATUS_ACCESS_DENIED;
    if (msg->type == ASB_GPU_CONTROL_RPC_INFO && size == sizeof(*msg)) {
        if (device->client && device->client != msg->client)
            return STATUS_ACCESS_DENIED;
        if (!process) {
            process = acquire_process(a);
            if (!process)
                return STATUS_INSUFFICIENT_RESOURCES;
            device->process = process;
        }
        if (msg->value || !a->control)
            return STATUS_INVALID_PARAMETER;
        msg->value = a->control->capabilities & (ASB_HDV_GPU_NATIVE_HEAP | ASB_HDV_GPU_NATIVE_TEXTURE);
        NTSTATUS status = exchange(a, process, device->id, packet);
        if (NT_SUCCESS(status) && !msg->status) {
            if (!device->client)
                device->client = msg->client;
            msg->value |= ASB_HDV_GPU_RPC_MAPPING | ASB_HDV_GPU_RPC_WRITE_WATCH | ASB_HDV_GPU_RPC_STAGING |
                          ASB_HDV_GPU_RPC_EXISTING_HEAP;
            if (a->control->capabilities & ASB_HDV_GPU_DISPLAY_NOTIFY)
                msg->value |= ASB_HDV_GPU_RPC_DISPLAY_NOTIFY;
            else
                msg->value &= ~(UINT64)ASB_HDV_GPU_RPC_DISPLAY_NOTIFY;
            synchronize_clock(a);
        }
        return status;
    }
    if (!process || msg->client != device->client || msg->epoch != a->epoch)
        return STATUS_ACCESS_DENIED;
    if (msg->type == ASB_GPU_CONTROL_QUERY_MEMORY) {
        if (size != sizeof(*msg) || !msg->sequence || msg->object != process->pid || msg->value > 1)
            return STATUS_INVALID_PARAMETER;
        if (!a->header || !(a->header->features & ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET))
            return STATUS_NOT_SUPPORTED;
        return exchange(a, process, device->id, packet);
    }
    if (msg->type == ASB_HDV_GPU_DISPLAY_EVENT) {
        if (size != sizeof(*msg) || msg->sequence || msg->value)
            return STATUS_INVALID_PARAMETER;
        PKEVENT event = NULL;
        if (msg->object) {
            if (!a->powered || a->failed || !a->control)
                return STATUS_DEVICE_REMOVED;
            if (!(a->control->capabilities & ASB_HDV_GPU_DISPLAY_NOTIFY))
                return STATUS_NOT_SUPPORTED;
            NTSTATUS status = ObReferenceObjectByHandle((HANDLE)(ULONG_PTR)msg->object, EVENT_MODIFY_STATE,
                *ExEventObjectType, UserMode, (PVOID *)&event, NULL);
            if (!NT_SUCCESS(status))
                return status;
        }
        set_display_event(device, event);
        msg->type = ASB_GPU_CONTROL_COMPLETE;
        msg->object = 0;
        return STATUS_SUCCESS;
    }
    if (msg->type == ASB_GPU_CONTROL_CLOCK_ANCHOR && size == sizeof(*msg) &&
        msg->sequence && !msg->object && !msg->value) {
        NTSTATUS status = synchronize_clock(a);
        msg->type = ASB_GPU_CONTROL_COMPLETE;
        return status;
    }
    if ((msg->type == ASB_GPU_CONTROL_RPC_CALL || msg->type == ASB_HDV_GPU_EXECUTE) && size == sizeof(*msg)) {
        if (KeQueryInterruptTime() >= (UINT64)a->nextClock)
            synchronize_clock(a);
        return rpc_call(device, packet);
    }
    const BOOLEAN publishing = msg->type == ASB_HDV_GPU_PUBLISH_SURFACE || msg->type == ASB_HDV_GPU_PUBLISH_RPC ||
                               msg->type == ASB_HDV_GPU_PUBLISH_EXISTING;
    if (size != sizeof(*packet) || msg->sequence || (msg->value && !publishing))
        return STATUS_INVALID_PARAMETER;
    if (msg->type == ASB_GPU_CONTROL_RESERVE_SURFACE && packet->surface.kind == ASB_SURFACE_KIND_BUFFER &&
        packet->surface.bytes > MAXULONG)
        return STATUS_NOT_SUPPORTED;
    if (msg->type == ASB_GPU_CONTROL_RESERVE_SURFACE || msg->type == ASB_GPU_CONTROL_CANCEL_SURFACE ||
        (msg->type == ASB_GPU_CONTROL_NATIVE_SHARE_OPEN && !msg->object &&
         (packet->surface.kind == ASB_SURFACE_KIND_NATIVE_HEAP || packet->surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE)))
        return exchange(a, process, device->id, packet);
    if (msg->object && msg->type != ASB_HDV_GPU_PUBLISH_EXISTING && msg->type != ASB_HDV_GPU_BIND_EXISTING)
        return STATUS_INVALID_PARAMETER;
    if (publishing)
        return publish(a, device, packet);
    if (msg->type == ASB_GPU_CONTROL_SURFACE_CLOSED || msg->type == ASB_HDV_GPU_BIND_EXISTING) {
        for (LIST_ENTRY *link = device->mappings.Flink; link != &device->mappings; link = link->Flink) {
            Mapping *mapping = CONTAINING_RECORD(link, Mapping, link);
            if (!RtlEqualMemory(&mapping->surface, &packet->surface, sizeof(mapping->surface)))
                continue;
            if (msg->type == ASB_HDV_GPU_BIND_EXISTING) {
                if (!mapping->pages || mapping->binding.Flink || msg->object >= 65536 ||
                    msg->object > mapping->surface.bytes - MmGetMdlByteCount(mapping->pages))
                    return STATUS_INVALID_PARAMETER;
                mapping->gpuOffset = (ULONG)msg->object;
                InsertTailList(&device->watched, &mapping->binding);
                msg->type = ASB_GPU_CONTROL_COMPLETE;
                msg->object = 0;
                return STATUS_SUCCESS;
            }
            NTSTATUS status = unmap(a, mapping);
            if (!NT_SUCCESS(status))
                return status;
            return exchange(a, process, device->id, packet);
        }
        return STATUS_NOT_FOUND;
    }
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS escape(HANDLE handle, const DXGKARG_ESCAPE *args)
{
    Adapter *a = handle;
    Device *device = args->hDevice;
    AsbGpuSurfaceAdmission packet = {0};
    if (!device || device->adapter != a || !args->pPrivateDriverData ||
        (args->PrivateDriverDataSize != sizeof(packet) && args->PrivateDriverDataSize != sizeof(packet.control)))
        return STATUS_INVALID_PARAMETER;
    RtlCopyMemory(&packet, args->pPrivateDriverData, args->PrivateDriverDataSize);
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = dispatch(device, &packet, args->PrivateDriverDataSize);
    KeReleaseMutex(&a->lock, FALSE);
    if (NT_SUCCESS(status))
        RtlCopyMemory(args->pPrivateDriverData, &packet, args->PrivateDriverDataSize);
    return status;
}

typedef struct {
    AsbStandardSurface surface;
    LONG references;
} Allocation;

typedef struct {
    Allocation *allocation;
    Process *process;
    BOOLEAN readOnly;
} OpenAllocation;

static NTSTATUS surface_request(Adapter *a, Process *process, ULONG type, AsbStandardSurface *surface, BOOLEAN readOnly)
{
    AsbGpuSurfaceAdmission packet = {0};
    packet.control.magic = ASB_GPU_CONTROL_MAGIC;
    packet.control.version = ASB_GPU_CONTROL_VERSION;
    packet.control.epoch = a->epoch;
    packet.control.type = type;
    packet.control.value = readOnly;
    packet.surface = *surface;
    NTSTATUS status = exchange(a, process, 0, &packet);
    if (!NT_SUCCESS(status))
        return status;
    if (packet.control.status)
        return packet.control.status == 0x8007000e ? STATUS_INSUFFICIENT_RESOURCES : STATUS_INVALID_PARAMETER;
    if (type == ASB_HDV_GPU_PUBLISH_SURFACE)
        surface->flags &= ~ASB_SURFACE_RESERVED;
    return RtlEqualMemory(surface, &packet.surface, sizeof(*surface)) ? STATUS_SUCCESS : STATUS_DEVICE_PROTOCOL_ERROR;
}

static NTSTATUS standard_allocation(HANDLE handle, DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *args)
{
    Adapter *a = handle;
    if (args->PhysicalAdapterIndex || args->StandardAllocationType != D3DKMDT_STANDARDALLOCATION_GDISURFACE)
        return STATUS_NOT_SUPPORTED;
    D3DKMDT_GDISURFACEDATA *data = args->pCreateGdiSurfaceData;
    if (!data || data->Type != D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER || data->Format != D3DDDIFMT_UNKNOWN ||
        data->Flags.Value || data->Height != 1 || !data->Width || data->Width % PAGE_SIZE ||
        !buffer_fits(a, data->Width, TRUE))
        return STATUS_NOT_SUPPORTED;
    AsbStandardSurface surface = {0};
    surface.magic = ASB_STANDARD_SURFACE_MAGIC;
    surface.version = ASB_STANDARD_SURFACE_VERSION;
    surface.kind = ASB_SURFACE_KIND_BUFFER;
    surface.bytes = data->Width;
    surface.flags = ASB_SURFACE_SYSTEM_MEMORY | ASB_SURFACE_EXISTING_SYSMEM;
    data->Pitch = data->Width;
    args->AllocationPrivateDriverDataSize = sizeof(surface);
    args->ResourcePrivateDriverDataSize = 0;
    if (args->pAllocationPrivateDriverData)
        RtlCopyMemory(args->pAllocationPrivateDriverData, &surface, sizeof(surface));
    return STATUS_SUCCESS;
}

static NTSTATUS create_allocation(HANDLE handle, DXGKARG_CREATEALLOCATION *args)
{
    Adapter *a = handle;
    DXGK_ALLOCATIONINFO *info = args->pAllocationInfo;
    if (args->NumAllocations != 1 || !info || !info->pPrivateDriverData ||
        info->PrivateDriverDataSize != sizeof(AsbStandardSurface) ||
        (args->Flags.Resource && args->hResource) ||
        info->FlagsWddm2.ExistingKernelSysMem || info->FlagsWddm2.CreateInVpr)
        return STATUS_NOT_SUPPORTED;
    AsbStandardSurface surface;
    RtlCopyMemory(&surface, info->pPrivateDriverData, sizeof(surface));
    const BOOLEAN system = surface.kind == ASB_SURFACE_KIND_BUFFER;
    const BOOLEAN existing = system && surface.flags == (ASB_SURFACE_SYSTEM_MEMORY | ASB_SURFACE_EXISTING_SYSMEM);
    if ((!existing && info->FlagsWddm2.ExistingSysMem) ||
        (existing && (!args->Flags.Resource || args->PrivateDriverDataSize)))
        return STATUS_NOT_SUPPORTED;
    if (system) {
        if (surface.magic != ASB_STANDARD_SURFACE_MAGIC || surface.version != ASB_STANDARD_SURFACE_VERSION ||
            (!existing && (surface.flags & ~ASB_SURFACE_CPU_WRITE_COMBINE) != ASB_SURFACE_SYSTEM_MEMORY) ||
            !buffer_fits(a, surface.bytes, existing) || surface.bytes % (existing ? PAGE_SIZE : 65536) ||
            surface.width || surface.height || surface.row_pitch || surface.format ||
            surface.resource_key || surface.slot || surface.epoch)
            return STATUS_INVALID_PARAMETER;
    } else if (surface.kind == ASB_SURFACE_KIND_NATIVE_HEAP) {
        AsbNativeHeapDescription native;
        RtlCopyMemory(&native, &surface, sizeof(native));
        if (!asb_valid_native_heap(&native) || native.epoch != a->epoch || native.bytes > MAXSIZE_T - PAGE_SIZE)
            return STATUS_INVALID_PARAMETER;
    } else if (surface.kind == ASB_SURFACE_KIND_NATIVE_TEXTURE) {
        AsbNativeTextureDescription native;
        RtlCopyMemory(&native, &surface, sizeof(native));
        if (!a->control || !(a->control->capabilities & ASB_HDV_GPU_NATIVE_TEXTURE))
            return STATUS_NOT_SUPPORTED;
        if (native.magic != ASB_STANDARD_SURFACE_MAGIC || native.version != ASB_STANDARD_SURFACE_VERSION ||
            native.flags != ASB_SURFACE_NATIVE_ALLOCATION || native.epoch != a->epoch || !native.resource_key ||
            !native.bytes || native.bytes > MAXSIZE_T - PAGE_SIZE ||
            !asb_native_texture_shape(native.width, native.height, native.format, native.subresources, native.resource_flags))
            return STATUS_INVALID_PARAMETER;
    } else {
        AsbStandardSurface published = surface;
        published.flags &= ~ASB_SURFACE_RESERVED;
        if (!asb_valid_surface_layout(&published) || surface.kind != 1 || surface.epoch != a->epoch ||
            (surface.flags & ~ASB_SURFACE_SIMULTANEOUS_ACCESS) != ASB_SURFACE_RESERVED ||
            !surface.resource_key || surface.resource_key > MAXULONG || surface.slot >= a->slots)
            return STATUS_INVALID_PARAMETER;
        if (asb_surface_video_format(surface.format) &&
            (!a->header || !(a->header->features & ASB_SURFACE_POOL_FEATURE_SHARED_VIDEO)))
            return STATUS_NOT_SUPPORTED;
    }
    Allocation *allocation = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*allocation), ASB_TAG);
    if (!allocation)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (!system) {
        KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
        Process *process = acquire_process(a);
        NTSTATUS status = process ? surface_request(a, process, ASB_HDV_GPU_PUBLISH_SURFACE, &surface, FALSE)
                                  : STATUS_INSUFFICIENT_RESOURCES;
        if (process)
            release_process(a, process);
        KeReleaseMutex(&a->lock, FALSE);
        if (!NT_SUCCESS(status)) {
            ExFreePoolWithTag(allocation, ASB_TAG);
            return status;
        }
    }
    allocation->surface = surface;
    allocation->references = args->Flags.Resource ? 2 : 1;
    if (args->Flags.Resource)
        args->hResource = allocation;
    RtlCopyMemory(info->pPrivateDriverData, &surface, sizeof(surface));
    info->hAllocation = allocation;
    info->Size = ROUND_TO_PAGES((SIZE_T)surface.bytes);
    info->PitchAlignedSize = 0;
    info->HintedBank.Value = 0;
    info->PreferredSegment.Value = 0;
    const UINT segment = !system && a->dedicatedBytes ? 2 : 1;
    info->PreferredSegment.SegmentId0 = segment;
    info->SupportedReadSegmentSet = 1u << (segment - 1);
    info->SupportedWriteSegmentSet = info->SupportedReadSegmentSet;
    info->EvictionSegmentSet = 0;
    info->PhysicalAdapterIndex = 0;
    info->FlagsWddm2.Value = 0;
    info->FlagsWddm2.AccessedPhysically = 1;
    if (system) {
        info->FlagsWddm2.CpuVisible = 1;
        info->FlagsWddm2.PermanentSysMem = !existing;
        info->FlagsWddm2.Cached = !(surface.flags & ASB_SURFACE_CPU_WRITE_COMBINE);
    }
    info->pAllocationUsageHint = NULL;
    info->AllocationPriority = D3DDDI_ALLOCATIONPRIORITY_NORMAL;
    return STATUS_SUCCESS;
}

static void release_allocation(Adapter *a, Allocation *allocation)
{
    if (!allocation || InterlockedDecrement(&allocation->references))
        return;
    if (allocation->surface.kind != ASB_SURFACE_KIND_BUFFER)
        surface_request(a, NULL, ASB_GPU_CONTROL_SURFACE_CLOSED, &allocation->surface, FALSE);
    ExFreePoolWithTag(allocation, ASB_TAG);
}

static NTSTATUS destroy_allocation(HANDLE handle, const DXGKARG_DESTROYALLOCATION *args)
{
    Adapter *a = handle;
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    for (UINT i = 0; i < args->NumAllocations; ++i)
        release_allocation(a, args->pAllocationList[i]);
    if (args->Flags.DestroyResource)
        release_allocation(a, args->hResource);
    KeReleaseMutex(&a->lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS open_allocation(HANDLE handle, const DXGKARG_OPENALLOCATION *args)
{
    Device *device = handle;
    Adapter *a = device->adapter;
    if (args->NumAllocations != 1 || !args->pOpenAllocation)
        return STATUS_NOT_SUPPORTED;
    DXGK_OPENALLOCATIONINFO *info = args->pOpenAllocation;
    DXGKARGCB_GETHANDLEDATA query = {0};
    query.hObject = info->hAllocation;
    query.Type = DXGK_HANDLE_ALLOCATION;
    if (info->PrivateDriverDataSize && (!info->pPrivateDriverData ||
        info->PrivateDriverDataSize != sizeof(AsbStandardSurface)))
        return STATUS_INVALID_PARAMETER;
    OpenAllocation *open = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*open), ASB_TAG);
    if (!open)
        return STATUS_INSUFFICIENT_RESOURCES;
    DXGKARGCB_RELEASEHANDLEDATA release = {0};
    release.Type = query.Type;
    Allocation *allocation = a->dx.DxgkCbAcquireHandleData(&query, &release.ReleaseHandle);
    if (!allocation) {
        ExFreePoolWithTag(open, ASB_TAG);
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement(&allocation->references);
    a->dx.DxgkCbReleaseHandleData(release);
    open->allocation = allocation;
    open->readOnly = (BOOLEAN)args->Flags.ReadOnly;
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    NTSTATUS status = STATUS_SUCCESS;
    if (allocation->surface.kind != ASB_SURFACE_KIND_BUFFER) {
        open->process = acquire_process(a);
        status = open->process ? surface_request(a, open->process, ASB_HDV_GPU_OPEN_SURFACE, &allocation->surface, open->readOnly)
                               : STATUS_INSUFFICIENT_RESOURCES;
    }
    if (!NT_SUCCESS(status)) {
        if (open->process)
            release_process(a, open->process);
        release_allocation(a, allocation);
    }
    KeReleaseMutex(&a->lock, FALSE);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(open, ASB_TAG);
        return status;
    }
    if (info->PrivateDriverDataSize)
        RtlCopyMemory(info->pPrivateDriverData, &allocation->surface, sizeof(allocation->surface));
    info->hDeviceSpecificAllocation = open;
    return STATUS_SUCCESS;
}

static NTSTATUS close_allocation(HANDLE handle, const DXGKARG_CLOSEALLOCATION *args)
{
    Device *device = handle;
    Adapter *a = device->adapter;
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
    for (UINT i = 0; i < args->NumAllocations; ++i) {
        OpenAllocation *open = args->pOpenHandleList[i];
        if (open->process) {
            surface_request(a, open->process, ASB_HDV_GPU_DROP_SURFACE, &open->allocation->surface, open->readOnly);
            release_process(a, open->process);
        }
        release_allocation(a, open->allocation);
        ExFreePoolWithTag(open, ASB_TAG);
    }
    KeReleaseMutex(&a->lock, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS describe_allocation(HANDLE handle, DXGKARG_DESCRIBEALLOCATION *args)
{
    UNREFERENCED_PARAMETER(handle);
    Allocation *allocation = args->hAllocation;
    if (!allocation)
        return STATUS_INVALID_PARAMETER;
    const AsbStandardSurface *surface = &allocation->surface;
    const BOOLEAN native = surface->kind == ASB_SURFACE_KIND_NATIVE_HEAP;
    switch (native ? 0 : surface->format) {
    case 0:
        if (!native && (surface->kind != ASB_SURFACE_KIND_BUFFER ||
            surface->flags != (ASB_SURFACE_SYSTEM_MEMORY | ASB_SURFACE_EXISTING_SYSMEM)))
            return STATUS_NOT_SUPPORTED;
        args->Format = D3DDDIFMT_UNKNOWN;
        break;
    case 10: args->Format = D3DDDIFMT_A16B16G16R16F; break;
    case 24: args->Format = D3DDDIFMT_A2B10G10R10; break;
    case 28: args->Format = D3DDDIFMT_A8B8G8R8; break;
    case 49: args->Format = D3DDDIFMT_A8L8; break;
    case 61: args->Format = D3DDDIFMT_L8; break;
    case 65: args->Format = D3DDDIFMT_A8; break;
    case 87: args->Format = D3DDDIFMT_A8R8G8B8; break;
    case 88: args->Format = D3DDDIFMT_X8R8G8B8; break;
    case 103: args->Format = (D3DDDIFORMAT)MAKEFOURCC('N', 'V', '1', '2'); break;
    case 104: args->Format = (D3DDDIFORMAT)MAKEFOURCC('P', '0', '1', '0'); break;
    default:
        if (surface->kind != ASB_SURFACE_KIND_NATIVE_TEXTURE) return STATUS_NOT_SUPPORTED;
        args->Format = D3DDDIFMT_UNKNOWN;
        break;
    }
    args->Width = native ? 0 : surface->kind == ASB_SURFACE_KIND_BUFFER ? (UINT)surface->bytes : surface->width;
    args->Height = native ? 0 : surface->kind == ASB_SURFACE_KIND_BUFFER ? 1 : surface->height;
    args->MultisampleMethod.NumSamples = 1;
    args->MultisampleMethod.NumQualityLevels = 0;
    args->RefreshRate.Numerator = 0;
    args->RefreshRate.Denominator = 1;
    args->PrivateDriverFormatAttribute = 0;
    args->Flags.Value = 0;
    args->Rotation = D3DDDI_ROTATION_IDENTITY;
    return STATUS_SUCCESS;
}

static NTSTATUS query_info(HANDLE adapter, const DXGKARG_QUERYADAPTERINFO *query)
{
    Adapter *a = adapter;
    if (!query->pOutputData)
        return STATUS_INVALID_PARAMETER;
    switch (query->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *caps = query->pOutputData;
        if (query->OutputDataSize < sizeof(*caps))
            return STATUS_BUFFER_TOO_SMALL;
        RtlZeroMemory(caps, sizeof(*caps));
        caps->HighestAcceptableAddress.QuadPart = -1;
        caps->MemoryManagementCaps.CrossAdapterResource = 1;
        caps->SchedulingCaps.MultiEngineAware = 1;
        caps->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
        caps->FlipCaps.FlipOnVSyncMmIo = TRUE;
        caps->SupportNonVGA = TRUE;
        caps->MiscCaps.VirtualGpuOnly = !(a->control && (a->control->capabilities & ASB_HDV_GPU_COMPUTE));
        caps->WDDMVersion = DXGKDDI_WDDMv2_6;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        DXGK_PHYSICALADAPTERCAPS *caps = query->pOutputData;
        if (query->OutputDataSize < sizeof(*caps) || query->InputDataSize != sizeof(UINT) ||
            !query->pInputData || *(UINT *)query->pInputData)
            return STATUS_INVALID_PARAMETER;
        RtlZeroMemory(caps, sizeof(*caps));
        caps->NumExecutionNodes = 1;
        caps->DxgkPhysicalAdapterHandle = a->dx.DeviceHandle;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_QUERYSEGMENT4: {
        DXGK_QUERYSEGMENTOUT4 *out = query->pOutputData;
        if (query->OutputDataSize < sizeof(*out))
            return STATUS_BUFFER_TOO_SMALL;
        const UINT count = a->dedicatedBytes ? 2 : 1;
        if (!out->pSegmentDescriptor) {
            out->NbSegment = count;
            return STATUS_SUCCESS;
        }
        if (out->NbSegment != count || out->SegmentDescriptorStride < sizeof(DXGK_SEGMENTDESCRIPTOR4))
            return STATUS_INVALID_PARAMETER;
        out->PagingBufferSize = PAGE_SIZE;
        out->PagingBufferSegmentId = 0;
        out->PagingBufferPrivateDataSize = 0;
        DXGK_SEGMENTDESCRIPTOR4 *segment = (DXGK_SEGMENTDESCRIPTOR4 *)out->pSegmentDescriptor;
        RtlZeroMemory(segment, sizeof(*segment));
        segment->Flags.Aperture = TRUE;
        segment->Flags.CacheCoherent = TRUE;
        segment->Size = (SIZE_T)a->poolBytes;
        segment->CommitLimit = a->sharedBytes;
        if (a->dedicatedBytes) {
            segment->Flags.NonLocalBudgetGroup = TRUE;
            DXGK_SEGMENTDESCRIPTOR4 *local = (DXGK_SEGMENTDESCRIPTOR4 *)(out->pSegmentDescriptor + out->SegmentDescriptorStride);
            RtlZeroMemory(local, sizeof(*local));
            local->Flags.LocalBudgetGroup = TRUE;
            local->BaseAddress.QuadPart = (LONGLONG)a->poolBytes;
            local->Size = a->dedicatedBytes;
        } else {
            segment->Flags.LocalBudgetGroup = TRUE;
        }
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
        if (query->OutputDataSize < sizeof(UINT))
            return STATUS_BUFFER_TOO_SMALL;
        *(UINT *)query->pOutputData = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

static NTSTATUS get_node(HANDLE adapter, UINT ordinal, DXGKARG_GETNODEMETADATA *node)
{
    UNREFERENCED_PARAMETER(adapter);
    if (ordinal)
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(node, sizeof(*node));
    node->EngineType = DXGK_ENGINE_TYPE_3D;
    return RtlStringCbCopyW(node->FriendlyName, sizeof(node->FriendlyName), L"App Sandbox Vulkan GPU");
}

static NTSTATUS create_context(HANDLE handle, DXGKARG_CREATECONTEXT *args)
{
    if (args->NodeOrdinal)
        return STATUS_INVALID_PARAMETER;
    Device **owner = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*owner), ASB_TAG);
    if (!owner)
        return STATUS_INSUFFICIENT_RESOURCES;
    *owner = handle;
    args->hContext = owner;
    RtlZeroMemory(&args->ContextInfo, sizeof(args->ContextInfo));
    args->ContextInfo.DmaBufferSize = PAGE_SIZE;
    args->ContextInfo.AllocationListSize = 1;
    args->ContextInfo.PatchLocationListSize = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS destroy_context(HANDLE context)
{
    ExFreePoolWithTag(context, ASB_TAG);
    return STATUS_SUCCESS;
}

static NTSTATUS power(PVOID context, ULONG uid, DEVICE_POWER_STATE state, POWER_ACTION action)
{
    UNREFERENCED_PARAMETER(action);
    if (uid != DISPLAY_ADAPTER_HW_ID)
        return STATUS_INVALID_PARAMETER;
    Adapter *a = context;
    KIRQL irql;
    KeAcquireSpinLock(&a->clockLock, &irql);
    InterlockedExchange(&a->powered, state == PowerDeviceD0);
    if (!a->powered) {
        a->clock.qpc = 0;
        a->nextClock = 0;
    }
    KeReleaseSpinLock(&a->clockLock, irql);
    return STATUS_SUCCESS;
}

static VOID reset(PVOID context)
{
    Adapter *a = context;
    InterlockedExchange(&a->failed, 1);
}

static NTSTATUS timeout(HANDLE handle)
{
    reset(handle);
    return STATUS_DEVICE_REMOVED;
}

static NTSTATUS restart(HANDLE handle)
{
    Adapter *a = handle;
    return a->failed ? STATUS_DEVICE_REMOVED : STATUS_SUCCESS;
}

static NTSTATUS query_children(PVOID context, PDXGK_CHILD_DESCRIPTOR children, ULONG bytes)
{
    UNREFERENCED_PARAMETER(context);
    if (bytes)
        RtlZeroMemory(children, bytes);
    return STATUS_SUCCESS;
}

static NTSTATUS acpi(PVOID context, DXGK_EVENT_TYPE type, ULONG event, PVOID argument, PULONG flags)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(type);
    UNREFERENCED_PARAMETER(event);
    UNREFERENCED_PARAMETER(argument);
    *flags = 0;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS calibrate(HANDLE adapter, UINT32 node, UINT32 engine, DXGKARG_CALIBRATEGPUCLOCK *clock)
{
    Adapter *a = adapter;
    if (node || engine || !clock)
        return STATUS_INVALID_PARAMETER;
    KIRQL irql;
    KeAcquireSpinLock(&a->clockLock, &irql);
    AsbHdvGpuControl *control = a->control;
    const AsbGpuClockAnchor anchor = a->clock;
    AsbGpuControlMessage sample = {0};
    if (!a->powered || a->failed || !control || !anchor.qpc || control->status || control->epoch != a->epoch) {
        KeReleaseSpinLock(&a->clockLock, irql);
        return STATUS_NOT_SUPPORTED;
    }
    for (UINT i = 0; i < 3; ++i) {
        const ULONG version = READ_REGISTER_ULONG((PULONG)&control->clock_version);
        if (version & 1)
            continue;
        AsbGpuControlMessage current;
        KeMemoryBarrier();
        RtlCopyMemory(&current, &control->clock, sizeof(current));
        KeMemoryBarrier();
        if (READ_REGISTER_ULONG((PULONG)&control->clock_version) == version) {
            sample = current;
            break;
        }
    }
    KeReleaseSpinLock(&a->clockLock, irql);
    if (!sample.magic)
        return STATUS_RETRY;
    if (sample.magic != ASB_GPU_CONTROL_MAGIC || sample.version != ASB_GPU_CONTROL_VERSION ||
        sample.type != ASB_GPU_CONTROL_CLOCK_SAMPLE || sample.epoch != anchor.control.epoch ||
        sample.status || sample.reserved || sample.client != anchor.control.client || sample.value < anchor.counter)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    const UINT64 delta = sample.value - anchor.counter;
    const UINT64 seconds = delta / anchor.counter_frequency;
    const UINT64 now = KeQueryPerformanceCounter(NULL).QuadPart;
    if (seconds > (MAXLONGLONG - anchor.qpc) / anchor.qpc_frequency)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    const UINT64 cpu = anchor.qpc + seconds * anchor.qpc_frequency +
        delta % anchor.counter_frequency * anchor.qpc_frequency / anchor.counter_frequency;
    if (cpu > now + anchor.bracket_ticks || now > cpu + anchor.qpc_frequency / 4) {
        KeAcquireSpinLock(&a->clockLock, &irql);
        if (a->clock.qpc == anchor.qpc) {
            a->clock.qpc = 0;
            a->nextClock = 0;
        }
        KeReleaseSpinLock(&a->clockLock, irql);
        return STATUS_RETRY;
    }
    const UINT64 elapsed = now > cpu ? now - cpu : 0;
    const UINT64 advance = elapsed * (sample.client / anchor.qpc_frequency) +
        elapsed * (sample.client % anchor.qpc_frequency) / anchor.qpc_frequency;
    if (advance > MAXULONGLONG - sample.object)
        return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlZeroMemory(clock, sizeof(*clock));
    clock->GpuFrequency = sample.client;
    clock->GpuClockCounter = sample.object + advance;
    clock->CpuClockCounter = cpu + elapsed;
    return STATUS_SUCCESS;
}

static VOID unload(VOID)
{
}

#define UNSUPPORTED(name, type) \
    static NTSTATUS name(HANDLE handle, type args) { \
        UNREFERENCED_PARAMETER(handle); \
        UNREFERENCED_PARAMETER(args); \
        return STATUS_NOT_SUPPORTED; \
    }

#define UNSUPPORTED_PAIR(name, type, other) \
    static NTSTATUS name(HANDLE handle, type first, other second) { \
        UNREFERENCED_PARAMETER(handle); \
        UNREFERENCED_PARAMETER(first); \
        UNREFERENCED_PARAMETER(second); \
        return STATUS_NOT_SUPPORTED; \
    }

UNSUPPORTED_PAIR(dispatch_io, ULONG, PVIDEO_REQUEST_PACKET)
UNSUPPORTED_PAIR(child_status, PDXGK_CHILD_STATUS, BOOLEAN)
UNSUPPORTED_PAIR(descriptor, ULONG, PDXGK_DEVICE_DESCRIPTOR)
UNSUPPORTED_PAIR(control_interrupt, DXGK_INTERRUPT_TYPE, BOOLEAN)
UNSUPPORTED(query_interface, PQUERY_INTERFACE)
UNSUPPORTED(stable_power, IN_CONST_PDXGKARG_SETSTABLEPOWERSTATE)
UNSUPPORTED(patch, IN_CONST_PDXGKARG_PATCH)
UNSUPPORTED(submit, IN_CONST_PDXGKARG_SUBMITCOMMAND)
UNSUPPORTED(submit_virtual, IN_CONST_PDXGKARG_SUBMITCOMMANDVIRTUAL)
UNSUPPORTED(paging, IN_PDXGKARG_BUILDPAGINGBUFFER)
UNSUPPORTED(preempt, IN_CONST_PDXGKARG_PREEMPTCOMMAND)
UNSUPPORTED(cancel, IN_CONST_PDXGKARG_CANCELCOMMAND)
UNSUPPORTED(render, INOUT_PDXGKARG_RENDER)
UNSUPPORTED(present, INOUT_PDXGKARG_PRESENT)
UNSUPPORTED(query_fence, INOUT_PDXGKARG_QUERYCURRENTFENCE)
UNSUPPORTED(collect, IN_CONST_PDXGKARG_COLLECTDBGINFO)

DRIVER_INITIALIZE DriverEntry;
NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    DRIVER_INITIALIZATION_DATA data = {0};
    data.Version = DXGKDDI_INTERFACE_VERSION;
    data.DxgkDdiAddDevice = add_device;
    data.DxgkDdiStartDevice = start_device;
    data.DxgkDdiStopDevice = stop_device;
    data.DxgkDdiRemoveDevice = remove_device;
    data.DxgkDdiDispatchIoRequest = dispatch_io;
    data.DxgkDdiInterruptRoutine = interrupt;
    data.DxgkDdiDpcRoutine = dpc;
    data.DxgkDdiQueryChildRelations = query_children;
    data.DxgkDdiQueryChildStatus = child_status;
    data.DxgkDdiQueryDeviceDescriptor = descriptor;
    data.DxgkDdiSetPowerState = power;
    data.DxgkDdiNotifyAcpiEvent = acpi;
    data.DxgkDdiResetDevice = reset;
    data.DxgkDdiUnload = unload;
    data.DxgkDdiQueryInterface = query_interface;
    data.DxgkDdiQueryAdapterInfo = query_info;
    data.DxgkDdiGetNodeMetadata = get_node;
    data.DxgkDdiCalibrateGpuClock = calibrate;
    data.DxgkDdiSetStablePowerState = stable_power;
    data.DxgkDdiCreateDevice = create_device;
    data.DxgkDdiDestroyDevice = destroy_device;
    data.DxgkDdiCreateContext = create_context;
    data.DxgkDdiDestroyContext = destroy_context;
    data.DxgkDdiCreateAllocation = create_allocation;
    data.DxgkDdiDestroyAllocation = destroy_allocation;
    data.DxgkDdiDescribeAllocation = describe_allocation;
    data.DxgkDdiGetStandardAllocationDriverData = standard_allocation;
    data.DxgkDdiOpenAllocation = open_allocation;
    data.DxgkDdiCloseAllocation = close_allocation;
    data.DxgkDdiPatch = patch;
    data.DxgkDdiSubmitCommand = submit;
    data.DxgkDdiSubmitCommandVirtual = submit_virtual;
    data.DxgkDdiBuildPagingBuffer = paging;
    data.DxgkDdiPreemptCommand = preempt;
    data.DxgkDdiCancelCommand = cancel;
    data.DxgkDdiRender = render;
    data.DxgkDdiPresent = present;
    data.DxgkDdiResetFromTimeout = timeout;
    data.DxgkDdiRestartFromTimeout = restart;
    data.DxgkDdiEscape = escape;
    data.DxgkDdiCollectDbgInfo = collect;
    data.DxgkDdiQueryCurrentFence = query_fence;
    data.DxgkDdiControlInterrupt = control_interrupt;
    return DxgkInitialize(driver, registry, &data);
}
