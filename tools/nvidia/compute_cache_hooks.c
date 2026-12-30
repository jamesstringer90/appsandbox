#include <windows.h>
#include "compute_cache_hooks.h"

#if defined(_M_X64)
#include <intrin.h>
#include <string.h>

/* CUDA and OpenCL build GPU command buffers in write-combined system memory, which the GPU reads
   without snooping the CPU caches. A guest that runs its own hypervisor (WSL2, Virtual Machine
   Platform, VBS) maps those pages as cached memory instead. The commands stay in the CPU caches, the
   GPU reads stale data and context creation never completes. Track the write-combined allocations and
   write the modified pages back to memory before each submission. */

#define PAGE_BATCH 512

typedef LONG (NTAPI *AllocateFn)(HANDLE, PVOID *, ULONG_PTR, PSIZE_T, ULONG, ULONG);
typedef LONG (NTAPI *AllocateExFn)(HANDLE, PVOID *, PSIZE_T, ULONG, ULONG, PVOID, ULONG);
typedef LONG (NTAPI *SubmitFn)(const void *);

typedef struct {
    BYTE *base;
    SIZE_T size;
    BOOL watched;
} WriteCombinedRegion;

static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static SRWLOCK g_lock = SRWLOCK_INIT;
static WriteCombinedRegion *g_regions;
static UINT g_region_count, g_region_capacity;
static AllocateFn g_allocate;
static AllocateExFn g_allocate_ex;
static SubmitFn g_submit, g_submit_hw_queue;

static BOOL guest_runs_hypervisor(void)
{
    int info[4];

    __cpuid(info, 1);
    if (!(info[2] & (1 << 31))) return FALSE;
    __cpuid(info, 0x40000000);
    if ((UINT)info[0] < 0x40000003) return FALSE;
    /* CreatePartitions is granted only to the root partition of a hypervisor. */
    __cpuid(info, 0x40000003);
    return info[1] & 1;
}

static BOOL is_write_combined(HANDLE process, ULONG type, ULONG protection)
{
    return process == GetCurrentProcess() && (type & MEM_RESERVE) && (protection & PAGE_WRITECOMBINE);
}

static void track_region(void *base, SIZE_T size, BOOL watched)
{
    UINT i;

    AcquireSRWLockExclusive(&g_lock);
    /* Address space is reused after a free, so drop older entries in this range. */
    for (i = 0; i < g_region_count;) {
        if (g_regions[i].base < (BYTE *)base + size && (BYTE *)base < g_regions[i].base + g_regions[i].size)
            g_regions[i] = g_regions[--g_region_count];
        else
            ++i;
    }
    if (g_region_count == g_region_capacity) {
        UINT capacity = g_region_capacity ? g_region_capacity * 2 : 64;
        WriteCombinedRegion *regions = g_regions ?
            HeapReAlloc(GetProcessHeap(), 0, g_regions, capacity * sizeof(*regions)) :
            HeapAlloc(GetProcessHeap(), 0, capacity * sizeof(*regions));
        if (regions) {
            g_regions = regions;
            g_region_capacity = capacity;
        }
    }
    if (g_region_count < g_region_capacity) {
        g_regions[g_region_count].base = base;
        g_regions[g_region_count].size = size;
        g_regions[g_region_count++].watched = watched;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

static LONG NTAPI allocate_hook(HANDLE process, PVOID *base, ULONG_PTR zero_bits, PSIZE_T size,
                                ULONG type, ULONG protection)
{
    LONG status;

    if (!is_write_combined(process, type, protection))
        return g_allocate(process, base, zero_bits, size, type, protection);
    status = g_allocate(process, base, zero_bits, size, type | MEM_WRITE_WATCH, protection);
    if (status >= 0) {
        track_region(*base, *size, TRUE);
        return status;
    }
    status = g_allocate(process, base, zero_bits, size, type, protection);
    if (status >= 0) track_region(*base, *size, FALSE);
    return status;
}

static LONG NTAPI allocate_ex_hook(HANDLE process, PVOID *base, PSIZE_T size, ULONG type,
                                   ULONG protection, PVOID parameters, ULONG count)
{
    LONG status;

    if (!is_write_combined(process, type, protection))
        return g_allocate_ex(process, base, size, type, protection, parameters, count);
    status = g_allocate_ex(process, base, size, type | MEM_WRITE_WATCH, protection, parameters, count);
    if (status >= 0) {
        track_region(*base, *size, TRUE);
        return status;
    }
    /* Placeholder and large-page allocations reject write watching. */
    status = g_allocate_ex(process, base, size, type, protection, parameters, count);
    if (status >= 0) track_region(*base, *size, FALSE);
    return status;
}

static void flush_range(const BYTE *address, SIZE_T size)
{
    const BYTE *end = address + size;

    /* Another thread can free the memory while it is being flushed. */
    __try {
        for (; address < end; address += 64) _mm_clflush(address);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER :
                                                                   EXCEPTION_CONTINUE_SEARCH) {
        return;
    }
}

/* Returns FALSE once the memory has been freed. */
static BOOL flush_region(const WriteCombinedRegion *region)
{
    static PVOID pages[PAGE_BATCH];
    ULONG_PTR count, i;
    ULONG page_size;

    if (!region->watched) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery(region->base, &info, sizeof(info)) || info.State == MEM_FREE ||
            !(info.AllocationProtect & PAGE_WRITECOMBINE)) return FALSE;
        flush_range(region->base, region->size);
        return TRUE;
    }
    do {
        count = PAGE_BATCH;
        if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, region->base, region->size, pages, &count, &page_size))
            return FALSE;
        for (i = 0; i < count; ++i) flush_range(pages[i], page_size);
    } while (count == PAGE_BATCH);
    return TRUE;
}

static void flush_written_commands(void)
{
    UINT i;

    /* Exclusive, so no thread submits while another is still flushing pages it depends on. */
    AcquireSRWLockExclusive(&g_lock);
    for (i = 0; i < g_region_count;) {
        if (flush_region(&g_regions[i])) ++i;
        else g_regions[i] = g_regions[--g_region_count];
    }
    _mm_mfence();
    ReleaseSRWLockExclusive(&g_lock);
}

static LONG NTAPI submit_hook(const void *command)
{
    flush_written_commands();
    return g_submit(command);
}

static LONG NTAPI submit_hw_queue_hook(const void *command)
{
    flush_written_commands();
    return g_submit_hw_queue(command);
}

static void *volatile *find_import_slot(HMODULE module, const char *library, const char *name)
{
    BYTE *base = (BYTE *)module;
    IMAGE_NT_HEADERS *nt;
    IMAGE_IMPORT_DESCRIPTOR *imports;
    DWORD rva;

    if (!base) return NULL;
    nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    rva = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!rva) return NULL;
    for (imports = (IMAGE_IMPORT_DESCRIPTOR *)(base + rva); imports->Name; ++imports) {
        IMAGE_THUNK_DATA *names, *addresses;
        if (_stricmp((const char *)(base + imports->Name), library) != 0 ||
            !imports->OriginalFirstThunk || !imports->FirstThunk) continue;
        names = (IMAGE_THUNK_DATA *)(base + imports->OriginalFirstThunk);
        addresses = (IMAGE_THUNK_DATA *)(base + imports->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++addresses) {
            IMAGE_IMPORT_BY_NAME *entry;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            entry = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((const char *)entry->Name, name) == 0)
                return (void *volatile *)&addresses->u1.Function;
        }
    }
    return NULL;
}

static BOOL replace_slot(void *volatile *slot, void *hook)
{
    DWORD protection, unused;

    if (!VirtualProtect((void *)slot, sizeof(*slot), PAGE_READWRITE, &protection)) return FALSE;
    InterlockedExchangePointer(slot, hook);
    VirtualProtect((void *)slot, sizeof(*slot), protection, &unused);
    return TRUE;
}

/* gdi32 and dxcore forward the submission exports straight to win32u, so there is no import slot to
   replace. Each win32u system call stub is 24 bytes of position-independent code and 8 bytes of
   padding. Keep the hook address in the padding and jump through it. */
static BOOL hook_syscall_stub(BYTE *stub, BYTE *original, void *hook)
{
    static const BYTE entry[] = {0x4c, 0x8b, 0xd1, 0xb8};
    static const BYTE body[] = {0xf6, 0x04, 0x25, 0x08, 0x03, 0xfe, 0x7f, 0x01, 0x75, 0x03,
                                0x0f, 0x05, 0xc3, 0xcd, 0x2e, 0xc3};
    static const BYTE padding[] = {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const BYTE jump[] = {0xff, 0x25, 0x12, 0x00, 0x00, 0x00, 0x90, 0x90}; /* jmp [rip + 18] */
    LONG64 code;
    DWORD protection, unused;

    if (((ULONG_PTR)stub & 7) || memcmp(stub, entry, sizeof(entry)) ||
        memcmp(stub + 8, body, sizeof(body)) || memcmp(stub + 24, padding, sizeof(padding)) ||
        !VirtualProtect(stub, 32, PAGE_EXECUTE_READWRITE, &protection)) return FALSE;
    memcpy(original, stub, 24);
    memcpy(&code, jump, sizeof(code));
    InterlockedExchangePointer((void *volatile *)(stub + 24), hook);
    InterlockedExchange64((volatile LONG64 *)stub, code);
    VirtualProtect(stub, 32, protection, &unused);
    FlushInstructionCache(GetCurrentProcess(), stub, 32);
    return TRUE;
}

static BOOL CALLBACK install_hooks(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll"), win32u, pinned;
    void *volatile *allocate, *volatile *allocate_ex;
    BYTE *submit, *submit_hw_queue, *original;
    DWORD protection;
    (void)once;
    (void)parameter;
    (void)context;

    if (!guest_runs_hypervisor()) return TRUE;
    win32u = LoadLibraryExW(L"win32u.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!win32u) return TRUE;
    allocate = find_import_slot(kernelbase, "ntdll.dll", "NtAllocateVirtualMemory");
    allocate_ex = find_import_slot(kernelbase, "ntdll.dll", "NtAllocateVirtualMemoryEx");
    submit = (BYTE *)GetProcAddress(win32u, "NtGdiDdDDISubmitCommand");
    submit_hw_queue = (BYTE *)GetProcAddress(win32u, "NtGdiDdDDISubmitCommandToHwQueue");
    if (!allocate || !allocate_ex || !submit || !submit_hw_queue ||
        !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            (LPCWSTR)install_hooks, &pinned)) return TRUE;
    original = VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!original) return TRUE;
    g_allocate = (AllocateFn)*allocate;
    g_allocate_ex = (AllocateExFn)*allocate_ex;
    g_submit = (SubmitFn)original;
    g_submit_hw_queue = (SubmitFn)(original + 32);
    /* Submissions first: tracking without flushing would have no effect. */
    if (hook_syscall_stub(submit, original, (void *)submit_hook) &&
        hook_syscall_stub(submit_hw_queue, original + 32, (void *)submit_hw_queue_hook) &&
        replace_slot(allocate_ex, (void *)allocate_ex_hook))
        replace_slot(allocate, (void *)allocate_hook);
    VirtualProtect(original, 64, PAGE_EXECUTE_READ, &protection);
    return TRUE;
}

void nvidia_install_compute_cache_hooks(void)
{
    InitOnceExecuteOnce(&g_once, install_hooks, NULL, NULL);
}

#else

void nvidia_install_compute_cache_hooks(void)
{
}

#endif
