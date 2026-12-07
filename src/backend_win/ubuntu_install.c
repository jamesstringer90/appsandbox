#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include "ubuntu_install.h"
#include "disk_util.h"
#include "hv_connect.h"
#include "ui.h"

/* Never publish the scratch image as the VM disk, even on interruption.
   Only the new disk, unmounted and closed by cryptsetup, can be promoted. */
static HRESULT run_installer(VmConfig *cfg, VmInstance *vm, const wchar_t *source,
                             const wchar_t *destination, DWORD size_gb, char passphrase[129])
{
    GUID id, service;
    SOCKET s = INVALID_SOCKET;
    HRESULT hr;
    char status;
    const wchar_t *phase = L"starting the isolated installer";
    DWORD timeout = 20 * 60 * 1000;
    if (FAILED(CoCreateGuid(&id))) return E_FAIL;
    swprintf_s(cfg->name, ARRAYSIZE(cfg->name), L"asb-install-%08lx%04x%04x", id.Data1, id.Data2, id.Data3);
    wcscpy_s(cfg->os_type, ARRAYSIZE(cfg->os_type), L"Linux");
    wcscpy_s(cfg->vhdx_path, MAX_PATH, source);
    if (swprintf_s(cfg->install_target, MAX_PATH, L"%s.new.vhdx", source) < 0)
        return E_INVALIDARG;
    cfg->ram_mb = 4096;
    cfg->cpu_cores = 2;
    if (GetFileAttributesW(cfg->install_target) != INVALID_FILE_ATTRIBUTES)
        return HRESULT_FROM_WIN32(ERROR_FILE_EXISTS);
    hr = vhdx_create(cfg->install_target, size_gb);
    if (FAILED(hr)) return hr;
    ui_log(L"Preparing LUKS2 in an isolated Ubuntu installation VM...");
    WSADATA wsa;
    int err = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (err) return HRESULT_FROM_WIN32(err);
    hr = hcs_create_vm(cfg, vm);
    if (FAILED(hr)) goto done;
    hr = hcs_start_vm(vm);
    if (FAILED(hr)) goto done;
    phase = L"connecting to the Ubuntu installer";
    hcs_service_guid(L"Linux", 1, &service);
    ULONGLONG deadline = GetTickCount64() + 180000;
    while (GetTickCount64() < deadline) {
        s = connect_hv_service(&vm->runtime_id, &service, 1000);
        if (s != INVALID_SOCKET) break;
        Sleep(500);
    }
    hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (s == INVALID_SOCKET) goto done;
    hr = E_FAIL;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout))) goto done;
    if (recv(s, &status, 1, 0) != 1 || status != 'P') goto done;
    phase = L"installing offline encryption tools and partitioning the blank disk";
    ui_log(L"Preparing offline Ubuntu encryption tools...");
    if (recv(s, &status, 1, 0) != 1 || status != 'K') goto done;
    phase = L"formatting and unlocking the LUKS2 partition";
    int len = (int)strlen(passphrase);
    passphrase[len++] = '\n';
    for (int pos = 0; pos < len;) {
        int sent = send(s, passphrase + pos, len - pos, 0);
        if (sent <= 0) goto done;
        pos += sent;
    }
    SecureZeroMemory(passphrase, 129);
    if (recv(s, &status, 1, 0) != 1 || status != 'C') goto done;
    phase = L"copying Ubuntu and preparing the encrypted boot configuration";
    ui_log(L"Copying Ubuntu into encrypted storage and rebuilding the boot image...");
    if (recv(s, &status, 1, 0) != 1 || status != 'D') goto done;
    hr = S_OK;
done:
    if (s != INVALID_SOCKET) closesocket(s);
    WSACleanup();
    if (vm->running) hcs_terminate_vm(vm);
    if (vm->handle) hcs_close_handle_sync(vm->handle);
    if (SUCCEEDED(hr)) {
        phase = L"publishing the encrypted disk";
        for (int i = 0; i < 100; ++i) {
            if (MoveFileW(cfg->install_target, destination)) {
                ui_log(L"LUKS2 ready. Open the VM console to unlock Ubuntu at each boot.");
                return S_OK;
            }
            DWORD error = GetLastError();
            hr = HRESULT_FROM_WIN32(error);
            if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) break;
            Sleep(100);
        }
    }
    ui_log(L"Ubuntu encryption failed while %s (0x%08X).", phase, hr);
    return hr;
}

HRESULT ubuntu_encrypt(const wchar_t *source, const wchar_t *destination,
                       DWORD size_gb, char passphrase[129])
{
    /* Both structures contain large GPU share tables. Together they exceed
       the default Windows worker stack even for an installer without a GPU. */
    HANDLE heap = GetProcessHeap();
    VmConfig *cfg = HeapAlloc(heap, HEAP_ZERO_MEMORY, sizeof(*cfg));
    VmInstance *vm = HeapAlloc(heap, HEAP_ZERO_MEMORY, sizeof(*vm));
    HRESULT hr = E_OUTOFMEMORY;
    if (cfg && vm)
        hr = run_installer(cfg, vm, source, destination, size_gb, passphrase);
    SecureZeroMemory(passphrase, 129);
    if (vm) HeapFree(heap, 0, vm);
    if (cfg) HeapFree(heap, 0, cfg);
    return hr;
}
