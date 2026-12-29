#include <windows.h>
#include <tlhelp32.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <wintrust.h>
#include <softpub.h>
#include <wincrypt.h>
#include <sddl.h>
#include <objbase.h>
#include <stdio.h>
#include <stdarg.h>
#include <conio.h>
#include <wctype.h>

#define PATH_CAP 1024
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum { AGENT_FILE_COUNT = 6, DEVCON_FILE = AGENT_FILE_COUNT, PAD_DRIVER = 2, SHM_DRIVER = 3, DRIVER_FILE_COUNT = 3 };
#if defined(_M_ARM64)
#define GUEST_MACHINE IMAGE_FILE_MACHINE_ARM64
#define DEVCON_PUBLISHER L"Microsoft Windows Kits Publisher"
#else
#define GUEST_MACHINE IMAGE_FILE_MACHINE_AMD64
#define DEVCON_PUBLISHER L"Microsoft Corporation"
#endif

static const wchar_t *files[] = {
    L"appsandbox-agent.exe", L"appsandbox-input.exe",
    L"appsandbox-displays.exe", L"appsandbox-clipboard.exe",
    L"appsandbox-clipboard-reader.exe", L"appsandbox-audio.exe",
    L"drivers\\devcon.exe",
    L"drivers\\AppSandboxVDD.inf", L"drivers\\AppSandboxVDD.cat", L"drivers\\AppSandboxVDD.dll",
    L"drivers\\AppSandboxVAD.inf", L"drivers\\AppSandboxVAD.cat", L"drivers\\AppSandboxVAD.sys",
    L"drivers\\AppSandboxPad.inf", L"drivers\\AppSandboxPad.cat", L"drivers\\AppSandboxPad.sys",
    L"drivers\\AppSandboxSHM.inf", L"drivers\\AppSandboxSHM.cat", L"drivers\\AppSandboxSHM.sys"
};

typedef struct {
    const wchar_t *hardware_id;
    const wchar_t *inf;
    wchar_t previous[PATH_CAP];
    wchar_t instance[PATH_CAP];
    ULONGLONG version;
    BOOL present, started, attempted;
} Driver;

static Driver drivers[] = {
    { L"Root\\AppSandboxVDD", L"drivers\\AppSandboxVDD.inf", {0}, {0}, 0, FALSE, FALSE, FALSE },
    { L"Root\\AppSandboxVAD", L"drivers\\AppSandboxVAD.inf", {0}, {0}, 0, FALSE, FALSE, FALSE },
    { L"Root\\AppSandboxPad", L"drivers\\AppSandboxPad.inf", {0}, {0}, 0, FALSE, FALSE, FALSE },
    { L"PCI\\VEN_1AF4&DEV_1110&SUBSYS_11001AF4&REV_01", L"drivers\\AppSandboxSHM.inf", {0}, {0}, 0, FALSE, FALSE, FALSE }
};

C_ASSERT(COUNT(files) == DEVCON_FILE + 1 + COUNT(drivers) * DRIVER_FILE_COUNT);

static FILE *log_file;

static void report(const wchar_t *format, ...)
{
    va_list args;
    va_start(args, format);
    vwprintf(format, args);
    va_end(args);
    wprintf(L"\n");
    if (log_file) {
        va_start(args, format);
        vfwprintf(log_file, format, args);
        va_end(args);
        fputwc(L'\n', log_file);
        fflush(log_file);
    }
}

static BOOL path_join(wchar_t *out, const wchar_t *dir, const wchar_t *name)
{
    return swprintf_s(out, PATH_CAP, L"%ls\\%ls", dir, name) >= 0;
}

static BOOL normal_path(const wchar_t *path, BOOL directory)
{
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_REPARSE_POINT) &&
        !!(attr & FILE_ATTRIBUTE_DIRECTORY) == directory;
}

static BOOL make_dir(const wchar_t *path)
{
    if (CreateDirectoryW(path, NULL)) return TRUE;
    return GetLastError() == ERROR_ALREADY_EXISTS && normal_path(path, TRUE);
}

static BOOL copy_named(const wchar_t *from, const wchar_t *to, const wchar_t *name)
{
    wchar_t src[PATH_CAP], dst[PATH_CAP];
    return path_join(src, from, name) && path_join(dst, to, name) &&
        normal_path(src, FALSE) && CopyFileW(src, dst, TRUE);
}

static BOOL signed_by(const wchar_t *path, const wchar_t *publisher)
{
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_FILE_INFO file = {0};
    WINTRUST_DATA data = {0};
    wchar_t name[256];
    BOOL valid = FALSE;
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = path;
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    if (WinVerifyTrust(NULL, &action, &data) == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA *provider = WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR *signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : NULL;
        if (signer && signer->csCertChain &&
            CertGetNameStringW(signer->pasCertChain[0].pCert, CERT_NAME_ATTR_TYPE, 0,
                (void *)szOID_COMMON_NAME, name, COUNT(name)) > 1)
            valid = wcscmp(name, publisher) == 0;
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(NULL, &action, &data);
    if (!valid) report(L"Signature verification failed: %ls", path);
    return valid;
}

static BOOL file_version(const wchar_t *path, ULONGLONG *version)
{
    DWORD dummy, size = GetFileVersionInfoSizeW(path, &dummy);
    void *info = size ? HeapAlloc(GetProcessHeap(), 0, size) : NULL;
    VS_FIXEDFILEINFO *fixed = NULL;
    UINT len = 0;
    BOOL ok = info && GetFileVersionInfoW(path, 0, size, info) &&
        VerQueryValueW(info, L"\\", (void **)&fixed, &len) && len >= sizeof(*fixed) &&
        fixed->dwSignature == VS_FFI_SIGNATURE;
    if (ok) *version = ((ULONGLONG)fixed->dwFileVersionMS << 32) | fixed->dwFileVersionLS;
    if (info) HeapFree(GetProcessHeap(), 0, info);
    return ok;
}

static void format_version(wchar_t *text, ULONGLONG version)
{
    swprintf_s(text, 32, L"%u.%u.%u.%u", (unsigned)(version >> 48),
        (unsigned)((version >> 32) & 0xffff), (unsigned)((version >> 16) & 0xffff),
        (unsigned)(version & 0xffff));
}

static void version_row(const wchar_t *name, const wchar_t *current, ULONGLONG package)
{
    wchar_t version[32];
    format_version(version, package);
    report(L"%-32ls  %-18ls  %ls", name, current, version);
}

static BOOL confirm_key(wchar_t accept)
{
    DWORD mode;
    if (!GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode))
        return towupper(getwchar()) == accept;
    for (;;) {
        wint_t key = _getwch();
        if (key == 0 || key == 0xe0) { (void)_getwch(); continue; }
        if (towupper(key) == accept) return TRUE;
        if (key == 27 || key == L'\r' || key == L'\n' || key == WEOF) return FALSE;
    }
}

static BOOL native_binary(const wchar_t *path)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    IMAGE_DOS_HEADER dos;
    DWORD size, signature;
    IMAGE_FILE_HEADER header;
    BOOL ok = ReadFile(file, &dos, sizeof(dos), &size, NULL) && size == sizeof(dos) &&
        dos.e_magic == IMAGE_DOS_SIGNATURE && dos.e_lfanew >= sizeof(dos) &&
        SetFilePointer(file, dos.e_lfanew, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
        ReadFile(file, &signature, sizeof(signature), &size, NULL) && size == sizeof(signature) &&
        signature == IMAGE_NT_SIGNATURE &&
        ReadFile(file, &header, sizeof(header), &size, NULL) && size == sizeof(header) &&
        header.Machine == GUEST_MACHINE;
    CloseHandle(file);
    return ok;
}

static BOOL driver_version(const wchar_t *path, ULONGLONG *version)
{
    HINF inf = SetupOpenInfFileW(path, NULL, INF_STYLE_WIN4, NULL);
    INFCONTEXT context;
    wchar_t value[64], extra;
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (inf == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = SetupFindFirstLineW(inf, L"Version", L"DriverVer", &context) &&
        SetupGetStringFieldW(&context, 2, value, COUNT(value), NULL) &&
        swscanf_s(value, L"%u.%u.%u.%u%lc", &a, &b, &c, &d, &extra, 1u) == 4 &&
        a <= 65535 && b <= 65535 && c <= 65535 && d <= 65535;
    if (ok) *version = ((ULONGLONG)a << 48) | ((ULONGLONG)b << 32) | ((ULONGLONG)c << 16) | d;
    SetupCloseInfFile(inf);
    return ok;
}

static BOOL service_state(SC_HANDLE service, DWORD state)
{
    SERVICE_STATUS_PROCESS status;
    DWORD size;
    ULONGLONG end = GetTickCount64() + 60000;
    do {
        if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, (BYTE *)&status, sizeof(status), &size))
            return FALSE;
        if (status.dwCurrentState == state) return TRUE;
        if (state == SERVICE_RUNNING && status.dwCurrentState == SERVICE_STOPPED) return FALSE;
        Sleep(250);
    } while (GetTickCount64() < end);
    return FALSE;
}

static BOOL stop_agent(SC_HANDLE service)
{
    SERVICE_STATUS_PROCESS status;
    SERVICE_STATUS ignored;
    DWORD size;
    if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, (BYTE *)&status, sizeof(status), &size))
        return FALSE;
    if (status.dwCurrentState == SERVICE_STOPPED) return TRUE;
    HANDLE process = status.dwProcessId ? OpenProcess(SYNCHRONIZE, FALSE, status.dwProcessId) : NULL;
    BOOL ok = (status.dwCurrentState == SERVICE_STOP_PENDING ||
        ControlService(service, SERVICE_CONTROL_STOP, &ignored) ||
        GetLastError() == ERROR_SERVICE_NOT_ACTIVE) && service_state(service, SERVICE_STOPPED);
    if (process) {
        ok = ok && WaitForSingleObject(process, 10000) == WAIT_OBJECT_0;
        CloseHandle(process);
    }
    return ok;
}

static BOOL start_agent(SC_HANDLE service)
{
    return (StartServiceW(service, 0, NULL) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING) &&
        service_state(service, SERVICE_RUNNING);
}

static DWORD run_tool(const wchar_t *exe, const wchar_t *command)
{
    wchar_t args[PATH_CAP * 3];
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    DWORD status = 2;
    wchar_t cwd[PATH_CAP];
    UINT length = GetSystemDirectoryW(cwd, COUNT(cwd));
    if (!length || length >= COUNT(cwd)) return status;
    si.cb = sizeof(si);
    if (swprintf_s(args, COUNT(args), L"\"%ls\" %ls", exe, command) < 0) return status;
    report(L"%ls", args);
    if (CreateProcessW(exe, args, NULL, NULL, FALSE, 0, NULL, cwd, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &status);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    report(L"Exit code: %lu", status);
    return status;
}

static BOOL inspect_driver(Driver *driver, const wchar_t *windows)
{
    HDEVINFO set = SetupDiGetClassDevsW(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA dev = {0};
    DWORD index;
    BOOL ok = set != INVALID_HANDLE_VALUE;
    dev.cbSize = sizeof(dev);
    if (!ok) return FALSE;
    for (index = 0; SetupDiEnumDeviceInfo(set, index, &dev); index++) {
        wchar_t ids[2048] = {0};
        DWORD type, bytes;
        if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, &type,
            (BYTE *)ids, sizeof(ids), &bytes)) {
            if (GetLastError() == ERROR_INVALID_DATA) continue;
            ok = FALSE;
            break;
        }
        if (type != REG_MULTI_SZ || bytes < 2 * sizeof(wchar_t) || bytes > sizeof(ids) ||
            bytes % sizeof(wchar_t) || ids[bytes / sizeof(wchar_t) - 1] != 0) continue;
        BOOL matched = FALSE;
        const wchar_t *end = ids + bytes / sizeof(wchar_t);
        for (const wchar_t *id = ids; id < end && *id; id += wcslen(id) + 1)
            if (_wcsicmp(id, driver->hardware_id) == 0) matched = TRUE;
        if (!matched) continue;
        HKEY key = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
        wchar_t inf[MAX_PATH], path[PATH_CAP];
        DWORD size = sizeof(inf);
        ULONGLONG installed;
        if (driver->present || key == INVALID_HANDLE_VALUE) {
            if (key != INVALID_HANDLE_VALUE) RegCloseKey(key);
            ok = FALSE;
            break;
        }
        LONG result = RegQueryValueExW(key, L"InfPath", NULL, &type, (BYTE *)inf, &size);
        RegCloseKey(key);
        if (result != ERROR_SUCCESS || type != REG_SZ || size < sizeof(wchar_t) || size > sizeof(inf) ||
            size % sizeof(wchar_t) || inf[size / sizeof(wchar_t) - 1] || wcschr(inf, L'\\') || wcschr(inf, L'/') ||
            swprintf_s(path, COUNT(path), L"%ls\\INF\\%ls", windows, inf) < 0 ||
            !SetupGetInfDriverStoreLocationW(path, NULL, NULL, driver->previous,
                COUNT(driver->previous), NULL) ||
            !driver_version(driver->previous, &installed)) {
            ok = FALSE;
            break;
        }
        if (!SetupDiGetDeviceInstanceIdW(set, &dev, driver->instance, COUNT(driver->instance), NULL)) {
            ok = FALSE;
            break;
        }
        ULONG status, problem;
        driver->started = CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS &&
            (status & DN_STARTED) && !problem;
        driver->version = installed;
        driver->present = TRUE;
    }
    if (ok && GetLastError() != ERROR_NO_MORE_ITEMS) ok = FALSE;
    SetupDiDestroyDeviceInfoList(set);
    return ok;
}

static BOOL update_driver(const wchar_t *devcon, const wchar_t *inf, Driver *driver, BOOL *reboot)
{
    wchar_t args[PATH_CAP * 2];
    if (swprintf_s(args, COUNT(args), L"%ls \"%ls\" \"%ls\"", driver->present ? L"update" : L"install", inf, driver->hardware_id) < 0) return FALSE;
    DWORD code = run_tool(devcon, args);
    if (code == 1) *reboot = TRUE;
    return code <= 1;
}

static BOOL request_restart(BOOL force)
{
    HANDLE token;
    TOKEN_PRIVILEGES privileges = {0};
    BOOL ok = FALSE;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return FALSE;
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(NULL, SE_SHUTDOWN_NAME, &privileges.Privileges[0].Luid) &&
        AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL) &&
        GetLastError() == ERROR_SUCCESS)
        ok = InitiateSystemShutdownExW(NULL, L"AppSandbox guest upgrade: restarting to finish installation.",
            force ? 0 : 10, force, TRUE, SHTDN_REASON_MAJOR_APPLICATION | SHTDN_REASON_MINOR_INSTALLATION | SHTDN_REASON_FLAG_PLANNED);
    CloseHandle(token);
    return ok;
}

static void stop_leftover_helpers(const wchar_t *live)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W entry = {sizeof(entry)};
    for (BOOL found = Process32FirstW(snapshot, &entry); found; found = Process32NextW(snapshot, &entry)) {
        size_t i = 1;
        while (i < AGENT_FILE_COUNT && _wcsicmp(entry.szExeFile, files[i])) ++i;
        if (i == AGENT_FILE_COUNT) continue;
        const wchar_t *name = files[i];
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                                     FALSE, entry.th32ProcessID);
        if (!process) continue;
        wchar_t image[PATH_CAP], path[PATH_CAP];
        DWORD size = COUNT(image);
        if (path_join(path, live, name) && QueryFullProcessImageNameW(process, 0, image, &size) &&
            !_wcsicmp(image, path) && TerminateProcess(process, 0) && WaitForSingleObject(process, 3000) == WAIT_OBJECT_0)
            report(L"Stopped leftover %ls (PID %lu).", name, entry.th32ProcessID);
        CloseHandle(process);
    }
    CloseHandle(snapshot);
}

static BOOL replace_named(const wchar_t *src, const wchar_t *dst, const wchar_t *name, const wchar_t *suffix)
{
    wchar_t from[PATH_CAP], to[PATH_CAP], temp[PATH_CAP];
    if (!path_join(from, src, name) || !path_join(to, dst, name) ||
        swprintf_s(temp, COUNT(temp), L"%ls.%ls", to, suffix) < 0 ||
        !CopyFileW(from, temp, TRUE)) return FALSE;
    if (MoveFileExW(temp, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return TRUE;
    DWORD error = GetLastError();
    DeleteFileW(temp);
    SetLastError(error);
    return FALSE;
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t own[PATH_CAP], source[PATH_CAP], resources[PATH_CAP], windows[PATH_CAP], live[PATH_CAP], work[PATH_CAP],
        staged[PATH_CAP] = {0}, backup[PATH_CAP] = {0}, path[PATH_CAP], devcon[PATH_CAP], pnputil[PATH_CAP],
        guid[40], args[PATH_CAP * 2];
    ULONGLONG target, installed;
    GUID id;
    SC_HANDLE manager = NULL, service = NULL;
    HANDLE lock = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, FALSE};
    BOOL existed[COUNT(files)] = {0}, changed[COUNT(files)] = {0};
    BOOL reboot = FALSE, stopped = FALSE, restored = TRUE, ready = FALSE, up_to_date = TRUE;
    BOOL restart_after = FALSE, force_restart = FALSE;
    int result = 1;
    BOOL quiet = FALSE, force = FALSE, dismissed = FALSE;
    for (int i = 1; i < argc; ++i) {
        if (!quiet && wcscmp(argv[i], L"--yes") == 0) quiet = TRUE;
        else if (!force && wcscmp(argv[i], L"--force") == 0) force = TRUE;
        else { wprintf(L"Usage: appsandbox-upgrade.exe [--yes] [--force]\n"); return 1; }
    }
    report(L"AppSandbox guest upgrade");
    USHORT process_machine, native_machine;
    if (!IsWow64Process2(GetCurrentProcess(), &process_machine, &native_machine)) {
        report(L"Could not determine the Windows guest architecture.");
        goto done;
    }
    if (native_machine != GUEST_MACHINE) {
        report(L"This upgrade package is for %ls, but this Windows guest is %ls. Use the matching package.",
            GUEST_MACHINE == IMAGE_FILE_MACHINE_ARM64 ? L"ARM64" : L"x64",
            native_machine == IMAGE_FILE_MACHINE_ARM64 ? L"ARM64" :
            native_machine == IMAGE_FILE_MACHINE_AMD64 ? L"x64" : L"an unsupported architecture");
        goto done;
    }
    DWORD own_length = GetModuleFileNameW(NULL, own, COUNT(own));
    UINT windows_length = GetSystemWindowsDirectoryW(windows, COUNT(windows));
    if (!own_length || own_length >= COUNT(own) || !file_version(own, &target) ||
        !windows_length || windows_length >= COUNT(windows) || !path_join(live, windows, L"AppSandbox") ||
        !normal_path(live, TRUE) || !path_join(path, live, files[0])) {
        report(L"No compatible installed AppSandbox agent.");
        goto done;
    }
    wcscpy_s(source, COUNT(source), own);
    *wcsrchr(source, L'\\') = 0;
    if (!path_join(resources, source, L"resources")) goto done;
    manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) goto done;
    service = OpenServiceW(manager, L"AppSandboxAgent",
        SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_STOP | SERVICE_START);
    if (!service) goto done;
    DWORD size = 0;
    QueryServiceConfigW(service, NULL, 0, &size);
    QUERY_SERVICE_CONFIGW *config = size ? HeapAlloc(GetProcessHeap(), 0, size) : NULL;
    wchar_t quoted[PATH_CAP];
    BOOL expected_service = swprintf_s(quoted, COUNT(quoted), L"\"%ls\"", path) >= 0 &&
        config && QueryServiceConfigW(service, config, size, &size) &&
        (_wcsicmp(config->lpBinaryPathName, path) == 0 ||
            _wcsicmp(config->lpBinaryPathName, quoted) == 0) &&
        _wcsicmp(config->lpServiceStartName, L"LocalSystem") == 0 &&
        config->dwStartType == SERVICE_AUTO_START;
    if (config) HeapFree(GetProcessHeap(), 0, config);
    if (!expected_service) { report(L"Unexpected AppSandbox agent service configuration."); goto done; }
    if (!path_join(path, live, L"upgrade.lock")) goto done;
    lock = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (lock == INVALID_HANDLE_VALUE) { lock = NULL; report(L"An upgrade is already running or the upgrade lock could not be created."); goto done; }
    report(L"\n%-32ls  %-18ls  %ls", L"Component", L"Installed", L"Package");
    report(L"-----------------------------------------------------------------------");
    BOOL compatible = TRUE;
    for (size_t i = 0; i <= DEVCON_FILE; ++i) {
        wchar_t current[32];
        ULONGLONG package;
        const wchar_t *name = i == DEVCON_FILE ? L"DevCon" : files[i];
        if (!path_join(path, i < AGENT_FILE_COUNT ? resources : source, files[i]) ||
            !file_version(path, &package) || (i < AGENT_FILE_COUNT && package != target)) {
            report(L"Invalid package version: %ls", files[i]);
            goto done;
        }
        if (!path_join(path, live, files[i])) goto done;
        BOOL has_version = file_version(path, &installed);
        if (has_version) format_version(current, installed);
        else wcscpy_s(current, COUNT(current), GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES
            ? L"Not installed" : L"Unknown");
        version_row(name, current, package);
        if (!has_version || installed != package) up_to_date = FALSE;
        if ((i == 0 && !has_version) || (i < AGENT_FILE_COUNT && has_version && installed > target))
            compatible = FALSE;
    }
    for (size_t i = 0; i < COUNT(drivers); ++i) {
        wchar_t current[32];
        ULONGLONG package;
        if (!path_join(path, source, drivers[i].inf) || !driver_version(path, &package) || package != target) {
            report(L"Invalid package version: %ls", drivers[i].inf);
            goto done;
        }
        if (!inspect_driver(&drivers[i], windows)) {
            report(L"Could not identify the current driver: %ls", drivers[i].hardware_id);
            goto done;
        }
        const wchar_t *name = wcsrchr(drivers[i].inf, L'\\') + 1;
        if (!drivers[i].present) {
            version_row(name, i == SHM_DRIVER ? L"Not applicable" : L"Not installed", package);
            if (i == PAD_DRIVER) up_to_date = FALSE;
            else if (i != SHM_DRIVER) compatible = FALSE;
            continue;
        }
        format_version(current, drivers[i].version);
        version_row(name, current, package);
        if (drivers[i].version != package) up_to_date = FALSE;
        if (drivers[i].version > target) compatible = FALSE;
    }
    if (!compatible) {
        report(L"\nNo compatible installed AppSandbox agent or driver, or this package is older than the guest.");
        goto done;
    }
    if (up_to_date) {
        report(L"\nAll applicable components are already up to date. No upgrade needed.");
        if (quiet && !force) {
            result = 0;
            goto done;
        }
    } else report(L"\nA full upgrade is required.");
    if (!quiet) {
        wchar_t key = up_to_date ? L'F' : L'Y';
        wprintf(L"\nPress %lc to %ls and reboot Windows immediately.\nSave your work. Open applications will be forcibly closed.\n[%lc] %ls   [Enter/Esc] Exit\n",
            key, up_to_date ? L"force reinstall all components" : L"install all components",
            key, up_to_date ? L"Force reinstall and reboot" : L"Install and reboot");
        fflush(stdout);
        if (!confirm_key(key)) {
            dismissed = TRUE;
            result = 0;
            goto done;
        }
    }
    if (CoCreateGuid(&id) != S_OK || !StringFromGUID2(&id, guid, COUNT(guid)) ||
        swprintf_s(work, COUNT(work), L"%ls\\upgrade-%ls", live, guid) < 0 ||
        !ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)",
            SDDL_REVISION_1, &sd, NULL)) goto done;
    sa.lpSecurityDescriptor = sd;
    if (!CreateDirectoryW(work, &sa) || !path_join(path, work, L"upgrade.log") ||
        _wfopen_s(&log_file, path, L"w, ccs=UTF-8")) goto done;
    report(L"Log: %ls", path);
    if (up_to_date) report(L"Force reinstalling all applicable components at the same version.");
    if (!path_join(staged, work, L"payload") || !path_join(backup, work, L"backup") ||
        !make_dir(staged) || !make_dir(backup) ||
        !path_join(path, staged, L"drivers") || !make_dir(path) ||
        !path_join(path, backup, L"drivers") || !make_dir(path) ||
        !path_join(path, live, L"drivers") || !make_dir(path)) goto done;
    if (!path_join(devcon, staged, files[DEVCON_FILE]) ||
        !path_join(pnputil, windows, L"System32\\pnputil.exe")) goto done;
    for (size_t i = 0; i < COUNT(files); ++i) {
        if (!copy_named(i < AGENT_FILE_COUNT ? resources : source, staged, files[i])) goto done;
        if (!path_join(path, staged, files[i])) goto done;
        if (i < AGENT_FILE_COUNT && (!signed_by(path, L"App Sandbox LLC") ||
            !native_binary(path) || !file_version(path, &installed) || installed != target)) {
            report(L"Invalid agent payload: %ls", files[i]);
            goto done;
        }
        if (i == DEVCON_FILE && (!signed_by(path, DEVCON_PUBLISHER) || !native_binary(path))) goto done;
        if (i > DEVCON_FILE && wcsstr(files[i], L".cat") &&
            !signed_by(path, L"Microsoft Windows Hardware Compatibility Publisher")) goto done;
        if (!path_join(path, live, files[i])) goto done;
        DWORD attr = GetFileAttributesW(path);
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (!normal_path(path, FALSE) || !copy_named(live, backup, files[i])) goto done;
            existed[i] = TRUE;
        } else if (GetLastError() != ERROR_FILE_NOT_FOUND) goto done;
    }
    for (size_t i = 0; i < COUNT(drivers); ++i) {
        Driver current = {0};
        current.hardware_id = drivers[i].hardware_id;
        if (!inspect_driver(&current, windows) || current.present != drivers[i].present ||
            (current.present && (current.version != drivers[i].version ||
                _wcsicmp(current.instance, drivers[i].instance) || _wcsicmp(current.previous, drivers[i].previous)))) {
            report(L"Guest driver configuration changed. Run the upgrade again.");
            goto done;
        }
        if (!drivers[i].present && i == SHM_DRIVER) {
            report(L"Shared-memory PCI device not present; skipping its driver.");
            continue;
        }
        if (drivers[i].present) report(L"Installed driver: %ls (%ls, %ls)", drivers[i].hardware_id, drivers[i].instance, drivers[i].previous);
        if (!path_join(path, staged, drivers[i].inf) ||
            !driver_version(path, &installed) || installed != target) goto done;
        SP_INF_SIGNER_INFO_W signer = {0};
        signer.cbSize = sizeof(signer);
        if (!SetupVerifyInfFileW(path, NULL, &signer) ||
            swprintf_s(args, COUNT(args), L"/add-driver \"%ls\"", path) < 0 ||
            run_tool(pnputil, args) != 0) {
            report(L"Could not validate and stage %ls", path);
            goto done;
        }
    }
    report(L"Stopping AppSandbox agent.");
    if (!stop_agent(service)) {
        report(L"Could not stop the service safely. Restoring the running service.");
        if (service_state(service, SERVICE_STOPPED)) (void)start_agent(service);
        goto done;
    }
    stopped = TRUE;
    stop_leftover_helpers(live);
    for (size_t i = 0; i < COUNT(files); ++i) {
        if (i > DEVCON_FILE && (i - DEVCON_FILE - 1) / DRIVER_FILE_COUNT == SHM_DRIVER &&
            !drivers[SHM_DRIVER].present) continue;
        if (!replace_named(staged, live, files[i], guid)) {
            report(L"Could not replace %ls (error %lu).", files[i], GetLastError());
            goto rollback;
        }
        changed[i] = TRUE;
    }
    for (size_t i = 0; i < COUNT(drivers); ++i) {
        if (!drivers[i].present && i == SHM_DRIVER) continue;
        drivers[i].attempted = TRUE;
        BOOL driver_reboot = FALSE;
        if (!path_join(path, staged, drivers[i].inf) ||
            !update_driver(devcon, path, &drivers[i], &driver_reboot)) goto rollback;
        if (driver_reboot) reboot = TRUE;
        if (!driver_reboot) {
            Driver check = {0};
            check.hardware_id = drivers[i].hardware_id;
            if (!inspect_driver(&check, windows) || !check.present ||
                !check.started || check.version != target ||
                (drivers[i].present && _wcsicmp(check.instance, drivers[i].instance))) {
                report(L"New driver binding could not be verified: %ls", drivers[i].hardware_id);
                goto rollback;
            }
        }
    }
    if (!start_agent(service)) {
        report(L"New agent did not start.");
        goto rollback;
    }
    ready = TRUE;
    report(L"Upgrade completed. AppSandbox agent is running.");
    result = 0;
    goto done;

rollback:
    report(L"Upgrade failed. Restoring previous guest components.");
    if (stop_agent(service)) {
        for (size_t i = 0; i < COUNT(drivers); ++i) {
            if (!drivers[i].attempted) continue;
            if (drivers[i].present) {
                if (!update_driver(devcon, drivers[i].previous, &drivers[i], &reboot)) restored = FALSE;
            } else {
                if (swprintf_s(args, COUNT(args), L"remove \"%ls\"", drivers[i].hardware_id) < 0) {
                    restored = FALSE;
                    continue;
                }
                DWORD code = run_tool(devcon, args);
                if (code == 1) reboot = TRUE;
                if (code > 1) restored = FALSE;
            }
        }
        for (size_t i = 0; i < COUNT(files); ++i) {
            if (!changed[i]) continue;
            if (existed[i]) {
                if (!replace_named(backup, live, files[i], guid)) restored = FALSE;
            } else if (!path_join(path, live, files[i]) || !DeleteFileW(path)) restored = FALSE;
        }
    } else restored = FALSE;
    ready = start_agent(service);
    report(L"Previous agent restart: %ls. Recovery: %ls.", ready ? L"OK" : L"failed",
        restored ? L"complete" : L"incomplete; keep the backup and log");

done:
    if (result != 0) report(L"Upgrade did not complete (Windows error %lu).", GetLastError());
    force_restart = stopped && ready && result == 0;
    restart_after = force_restart || (stopped && ready && reboot);
    if (force_restart) {
        report(L"Installation complete. Restarting Windows immediately.");
        result = 3010;
    } else if (restart_after) {
        report(L"Windows requires a restart to activate the drivers.");
    }
    if (!result || result == 3010 || !stopped) {
        const wchar_t *dirs[] = {staged, backup};
        for (size_t d = 0; d < COUNT(dirs); ++d) {
            if (!dirs[d][0]) continue;
            for (size_t i = 0; i < COUNT(files); ++i)
                if (path_join(path, dirs[d], files[i])) DeleteFileW(path);
            if (path_join(path, dirs[d], L"drivers")) RemoveDirectoryW(path);
            RemoveDirectoryW(dirs[d]);
        }
    }
    if (sd) LocalFree(sd);
    if (lock) CloseHandle(lock);
    if (service) CloseServiceHandle(service);
    if (manager) CloseServiceHandle(manager);
    if (restart_after) {
        if (request_restart(force_restart)) {
            if (log_file) fclose(log_file);
            return result;
        }
        report(L"Restart Windows manually to finish.");
    }
    if (log_file) fclose(log_file);
    if (!quiet && !dismissed) { wprintf(L"Press Enter to close.\n"); (void)getwchar(); }
    return result;
}
