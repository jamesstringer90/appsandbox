#pragma once
#if defined(_WIN32)
#include <TraceLoggingProvider.h>

TRACELOGGING_DECLARE_PROVIDER(umdDiagnostics);

// Enabled only by the performance ETW keyword. No file I/O or clocks are used
// during normal rendering. Start QPC and thread cycles distinguish time spent
// running from transport waits and permit nested call correlation by ETW TID.
class AsbUmdTiming
{
  public:
    AsbUmdTiming(const char *name, uint32_t op = 0, uint32_t bytes = 0)
        : enabled(TraceLoggingProviderEnabled(umdDiagnostics, 5, 2) != FALSE), name_(name), op_(op),
          bytes_(bytes)
    {
        if (enabled) {
            DWORD error = GetLastError();
            start = clock();
            QueryThreadCycleTime(GetCurrentThread(), &cycles_);
            SetLastError(error);
        }
    }
    ~AsbUmdTiming()
    {
        if (!enabled)
            return;
        DWORD error = GetLastError();
        uint64_t end = clock();
        ULONG64 cycles = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
        TraceLoggingWrite(
            umdDiagnostics, "CallTiming", TraceLoggingLevel(5), TraceLoggingKeyword(2),
            TraceLoggingString(name_, "Call"), TraceLoggingUInt32(op_, "Opcode"),
            TraceLoggingUInt32(bytes_, "InputBytes"), TraceLoggingUInt64(start, "StartQpc"),
            TraceLoggingUInt64(end - start, "ElapsedQpc"),
            TraceLoggingUInt64(cycles - cycles_, "ThreadCycles"),
            TraceLoggingBool(hasStatus, "HasStatus"),
            TraceLoggingHexUInt32(static_cast<uint32_t>(status), "Status"),
            TraceLoggingUInt64(locked, "LockAcquiredQpc"),
            TraceLoggingUInt64(published, "PublishedQpc"),
            TraceLoggingUInt64(notified, "NotifyReturnedQpc"),
            TraceLoggingUInt64(client, "Client"), TraceLoggingUInt64(sequence, "Sequence"));
        SetLastError(error);
    }
    HRESULT finish(HRESULT value)
    {
        status = value;
        hasStatus = true;
        if (FAILED(value)) {
            DWORD error = GetLastError();
            TraceLoggingWrite(umdDiagnostics, "CallFailure", TraceLoggingLevel(2),
                              TraceLoggingString(name_, "Call"), TraceLoggingUInt32(op_, "Opcode"),
                              TraceLoggingHexUInt32(static_cast<uint32_t>(value), "Status"));
            SetLastError(error);
        }
        return value;
    }
    static uint64_t clock()
    {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        return static_cast<uint64_t>(q.QuadPart);
    }
    bool enabled;
    uint64_t start = 0, locked = 0, published = 0, notified = 0;
    uint64_t client = 0, sequence = 0;

  private:
    const char *name_;
    uint32_t op_, bytes_;
    ULONG64 cycles_ = 0;
    HRESULT status = S_OK;
    bool hasStatus = false;
};
#else
class AsbUmdTiming
{
  public:
    AsbUmdTiming(const char *, uint32_t = 0, uint32_t = 0) {}
    HRESULT finish(HRESULT status) { return status; }
    static uint64_t clock() { return 0; }
    static constexpr bool enabled = false;
    uint64_t locked = 0, published = 0, notified = 0;
};
#endif
