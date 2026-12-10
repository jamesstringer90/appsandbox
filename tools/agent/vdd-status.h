#pragma once

/* Read the devnode directly. Localized/partial devcon output and a PnP
 * transition are not evidence of a failed driver and must never trigger a
 * display restart. CM problem numbers are defined only with DN_HAS_PROBLEM. */
typedef struct AsbVddStatus {
    const char *state;
    ULONG flags, problem;
    DWORD error;
} AsbVddStatus;

static AsbVddStatus query_vdd_status(void)
{
    AsbVddStatus result = { "not_found", 0, 0, 0 };
    HDEVINFO devices = SetupDiGetClassDevsW(&GUID_DISPLAY_CLASS, NULL, NULL, DIGCF_PRESENT);
    DWORD index;
    unsigned matches = 0;
    if (devices == INVALID_HANDLE_VALUE) {
        result.state = "unknown"; result.error = GetLastError(); return result;
    }
    for (index = 0;; ++index) {
        SP_DEVINFO_DATA info;
        DWORD bytes = 0, type = 0, error;
        WCHAR *ids, *id, *end;
        BOOL match = FALSE;
        ZeroMemory(&info, sizeof(info)); info.cbSize = sizeof(info);
        if (!SetupDiEnumDeviceInfo(devices, index, &info)) {
            error = GetLastError();
            if (error != ERROR_NO_MORE_ITEMS) { result.state = "unknown"; result.error = error; }
            break;
        }
        SetupDiGetDeviceRegistryPropertyW(devices, &info, SPDRP_HARDWAREID, &type, NULL, 0, &bytes);
        error = GetLastError();
        if (error == ERROR_INVALID_DATA) continue;
        if (error != ERROR_INSUFFICIENT_BUFFER || bytes < 2 * sizeof(WCHAR) ||
            bytes > 65536 || bytes % sizeof(WCHAR)) {
            result.state = "unknown"; result.error = error; continue;
        }
        ids = (WCHAR *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes + sizeof(WCHAR));
        if (!ids) { result.state = "unknown"; result.error = ERROR_OUTOFMEMORY; break; }
        if (!SetupDiGetDeviceRegistryPropertyW(devices, &info, SPDRP_HARDWAREID, &type,
                (PBYTE)ids, bytes, &bytes) || type != REG_MULTI_SZ) {
            result.state = "unknown"; result.error = GetLastError();
            HeapFree(GetProcessHeap(), 0, ids); continue;
        }
        end = ids + bytes / sizeof(WCHAR);
        for (id = ids; id < end && *id;) {
            WCHAR *next = id;
            while (next < end && *next) ++next;
            if (next == end) break;
            if (!_wcsicmp(id, L"Root\\AppSandboxVDD")) match = TRUE;
            id = next + 1;
        }
        HeapFree(GetProcessHeap(), 0, ids);
        if (match) {
            CONFIGRET cr;
            ULONG flags = 0, problem = 0;
            ++matches;
            cr = CM_Get_DevNode_Status(&flags, &problem, info.DevInst, 0);
            result.flags = flags; result.problem = (flags & DN_HAS_PROBLEM) ? problem : 0;
            result.error = cr;
            if (matches != 1 || cr != CR_SUCCESS) result.state = "unknown";
            else if ((flags & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED) result.state = "disabled";
            else if ((flags & DN_HAS_PROBLEM) && problem && problem != CM_PROB_WILL_BE_REMOVED &&
                     problem != CM_PROB_NEED_RESTART) result.state = "error";
            else if (!(flags & DN_HAS_PROBLEM) && (flags & DN_STARTED)) result.state = "ok";
            else result.state = "unknown";
        }
    }
    SetupDiDestroyDeviceInfoList(devices);
    return result;
}
