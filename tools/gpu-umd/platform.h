#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi.h>
#elif defined(__linux__)
#include <basetsd.h>
#include <unknwn.h>
#include <d3d12.h>
#include <sdkddkver.h>
#include <shared_mutex>
#include <mutex>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cerrno>
#include <cstring>
#include <cwchar>
#include <vector>
#include <iconv.h>
#include <unistd.h>
#include <time.h>
#include <sys/sysinfo.h>

#define D3DKMDT_SPECIAL_MULTIPLATFORM_TOOL
#define CALLBACK
#define NTAPI
#define DECLSPEC_IMPORT
#define DECLSPEC_ALIGN(x) alignas(x)
#define FORCEINLINE inline
#define WINAPI_INLINE inline
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define NT_SUCCESS(status) ((NTSTATUS)(status) >= 0)
#define _HRESULT_DEFINED
#define OPTIONAL

using NTSTATUS = LONG;
using SHORT = int16_t;
using DWORD_PTR = ULONG_PTR;
using LPCGUID = const GUID *;
enum _DEVICE_POWER_STATE : int;
using DEVICE_POWER_STATE = _DEVICE_POWER_STATE;
enum POWER_ACTION : int;
using PHYSICAL_ADDRESS = LARGE_INTEGER;
using PLUID = LUID *;
using PBOOL = BOOL *;
using LPBOOL = BOOL *;
using PBYTE = BYTE *;
using LPBYTE = BYTE *;
using PULONG = ULONG *;
using PDWORD = DWORD *;
using PUINT = UINT *;
using PLONG = LONG *;
using PBOOLEAN = BOOLEAN *;
using PCHAR = CHAR *;
using PCCHAR = const CHAR *;
using PWSTR = WCHAR *;
using LPRECT = RECT *;
using PVOID = void *;
using PSIZE_T = SIZE_T *;
struct SIZE { LONG cx; LONG cy; };
using ACCESS_MASK = DWORD;
using FARPROC = INT_PTR (WINAPI *)();
using HMODULE = void *;
using HINSTANCE = void *;

using SRWLOCK = std::shared_mutex;
#define SRWLOCK_INIT {}
using CONDITION_VARIABLE = std::condition_variable_any;
#define CONDITION_VARIABLE_INIT {}
struct INIT_ONCE {
    std::mutex mutex;
    bool initialized = false;
    void *context = nullptr;
};
using PINIT_ONCE = INIT_ONCE *;
#define INIT_ONCE_STATIC_INIT {}

inline void AcquireSRWLockExclusive(SRWLOCK *lock) { lock->lock(); }
inline void ReleaseSRWLockExclusive(SRWLOCK *lock) { lock->unlock(); }
inline void AcquireSRWLockShared(SRWLOCK *lock) { lock->lock_shared(); }
inline void ReleaseSRWLockShared(SRWLOCK *lock) { lock->unlock_shared(); }

inline BOOL InitOnceExecuteOnce(INIT_ONCE *once, BOOL (*callback)(PINIT_ONCE, void *, void **),
                                void *parameter, void **context)
{
    std::lock_guard<std::mutex> lock(once->mutex);
    if (!once->initialized) {
        void *value = nullptr;
        if (!callback(once, parameter, &value))
            return FALSE;
        once->context = value;
        once->initialized = true;
    }
    *context = once->context;
    return TRUE;
}

inline void InitOnceInitialize(INIT_ONCE *once)
{
    std::lock_guard<std::mutex> lock(once->mutex);
    once->initialized = false;
    once->context = nullptr;
}

inline LONG InterlockedAdd(volatile LONG *value, LONG delta)
{
    return __atomic_add_fetch(value, delta, __ATOMIC_SEQ_CST);
}

inline BOOL QueryPerformanceCounter(LARGE_INTEGER *value)
{
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return FALSE;
    value->QuadPart = static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
    return TRUE;
}

inline BOOL QueryPerformanceFrequency(LARGE_INTEGER *value)
{
    value->QuadPart = 1000000000;
    return TRUE;
}

inline DWORD GetCurrentProcessId() { return static_cast<DWORD>(getpid()); }

constexpr UINT CP_UTF8 = 65001, WC_ERR_INVALID_CHARS = 0x80, MB_ERR_INVALID_CHARS = 8;
inline int convertUnicode(const char *from, const char *to, const char *input, size_t bytes,
                          char *output, size_t capacity, size_t unit)
{
    auto conversion = iconv_open(to, from);
    if (conversion == reinterpret_cast<iconv_t>(-1))
        return 0;
    std::vector<char> storage;
    if (!output) {
        try {
            storage.resize(bytes * 4 + 4);
        } catch (...) {
            iconv_close(conversion);
            return 0;
        }
        output = storage.data();
        capacity = storage.size();
    }
    char *source = const_cast<char *>(input);
    char *target = output;
    size_t remaining = capacity;
    auto result = iconv(conversion, &source, &bytes, &target, &remaining);
    iconv_close(conversion);
    if (result == static_cast<size_t>(-1) || bytes || (capacity - remaining) / unit > INT32_MAX)
        return 0;
    return static_cast<int>((capacity - remaining) / unit);
}

inline int WideCharToMultiByte(UINT page, DWORD flags, const WCHAR *source, int length,
                              char *target, int capacity, const char *, BOOL *)
{
    if (page != CP_UTF8 || flags != WC_ERR_INVALID_CHARS || !source || length < -1 || capacity < 0)
        return 0;
    const size_t count = length == -1 ? wcslen(source) + 1 : static_cast<size_t>(length);
    return convertUnicode("WCHAR_T", "UTF-8", reinterpret_cast<const char *>(source),
                          count * sizeof(WCHAR), target, capacity, 1);
}

inline int MultiByteToWideChar(UINT page, DWORD flags, const char *source, int length,
                              WCHAR *target, int capacity)
{
    if (page != CP_UTF8 || flags != MB_ERR_INVALID_CHARS || !source || length < -1 || capacity < 0)
        return 0;
    const size_t count = length == -1 ? strlen(source) + 1 : static_cast<size_t>(length);
    return convertUnicode("UTF-8", "WCHAR_T", source, count, reinterpret_cast<char *>(target),
                          static_cast<size_t>(capacity) * sizeof(WCHAR), sizeof(WCHAR));
}

#ifndef HRESULT_FROM_NT
#define HRESULT_FROM_NT(status) ((HRESULT)((status) | 0x10000000))
#endif

#include <specstrings.h>
#define _WIN32
#include <winerror.h>
#undef _WIN32
#undef NULL
#define NULL nullptr
#include <d3d12umddi.h>
#include <dxva.h>

#undef __valid
#undef __in
#undef __out
#undef __null

static_assert(sizeof(HRESULT) == 4);
static_assert(static_cast<uint32_t>(E_NOTIMPL) == 0x80004001u);
static_assert(static_cast<uint32_t>(E_INVALIDARG) == 0x80070057u);
static_assert(static_cast<uint32_t>(E_OUTOFMEMORY) == 0x8007000eu);

#else
#error Unsupported GPU UMD operating system
#endif

inline size_t shaderMemoryBudget()
{
#if defined(_WIN32)
    MEMORYSTATUSEX memory{};memory.dwLength=sizeof(memory);
    if(GlobalMemoryStatusEx(&memory))
        return static_cast<size_t>(std::min<uint64_t>(memory.ullTotalPhys/32,memory.ullAvailPhys/8));
#else
    struct sysinfo memory{};
    if(!sysinfo(&memory)) {
        uint64_t available = uint64_t(memory.freeram) * memory.mem_unit;
        FILE *info = fopen("/proc/meminfo", "r");
        if (info) {
            char line[256];
            while (fgets(line, sizeof(line), info)) {
                unsigned long long kib = 0;
                if (sscanf(line, "MemAvailable: %llu kB", &kib) == 1) {
                    available = kib * 1024;
                    break;
                }
            }
            fclose(info);
        }
        return static_cast<size_t>(std::min<uint64_t>(uint64_t(memory.totalram) * memory.mem_unit/32,available/8));
    }
#endif
    return 0;
}
