// From an x64 Developer Command Prompt in the directory containing the built
// DLL and import library, compile this file with
// cl /EHsc /std:c++17 path\to\usb-guard.cpp appsandbox_core.lib ole32.lib
// These tests use private test events and mutexes. No VM or USB disk is needed.
#include "../../src/backend_win/physical_disk.h"
#include <objbase.h>
#include <cstdio>
#include <string>

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            std::fprintf(stderr, "Failed: %s\n", #expr);                                                     \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

int main()
{
    GUID runtime, other, nonce;
    CHECK(SUCCEEDED(CoCreateGuid(&runtime)));
    CHECK(SUCCEEDED(CoCreateGuid(&other)));
    CHECK(SUCCEEDED(CoCreateGuid(&nonce)));
    wchar_t rid[40], token[40];
    CHECK(StringFromGUID2(runtime, rid, 40));
    CHECK(StringFromGUID2(nonce, token, 40));

    std::wstring id(64, L'a');
    CHECK(physical_valid_id(id.c_str()));
    CHECK(!physical_valid_id(nullptr));
    CHECK(!physical_valid_id(L""));
    CHECK(!physical_valid_id(id.c_str() + 1));
    CHECK(!physical_valid_id((id + L"b").c_str()));
    CHECK(!physical_valid_id((id.substr(1) + L"X").c_str()));

    wchar_t exe[] = L"AppSandbox.exe", flag[] = L"--disk-guard", name[] = L"test";
    wchar_t mode[] = L"ro";
    wchar_t *args[] = {exe, flag, name, rid, id.data(), mode, token};
    CHECK(physical_guard(6, args) == E_INVALIDARG);
    CHECK(physical_guard(7, args) == E_INVALIDARG);
    mode[1] = L'w';
    CHECK(physical_guard(7, args) == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND));

    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, (std::wstring(L"Local\\ASB.Ready.") + token).c_str());
    CHECK(ready && GetLastError() != ERROR_ALREADY_EXISTS);
    HANDLE owner = CreateMutexW(nullptr, FALSE, (L"Global\\AppSandbox.USB." + id).c_str());
    CHECK(owner && GetLastError() != ERROR_ALREADY_EXISTS);
    CHECK(physical_guard(7, args) == HRESULT_FROM_WIN32(ERROR_BUSY));
    CloseHandle(owner);

    HANDLE slots[ASB_USB_SLOTS];
    for (unsigned i = 0; i < ASB_USB_SLOTS; ++i) {
        auto key = std::wstring(L"Global\\ASB.SCSI.") + rid + L"." + std::to_wstring(i + 4);
        slots[i] = CreateMutexW(nullptr, FALSE, key.c_str());
        CHECK(slots[i] && GetLastError() != ERROR_ALREADY_EXISTS);
    }
    CHECK(physical_guard(7, args) == HRESULT_FROM_WIN32(ERROR_TOO_MANY_OPEN_FILES));
    CHECK(WaitForSingleObject(ready, 0) == WAIT_TIMEOUT);
    for (HANDLE slot : slots)
        CloseHandle(slot);
    CloseHandle(ready);

    // The same disk ID in a different runtime must not disconnect this VM.
    auto key = std::wstring(L"Local\\AppSandbox.Detach.") + rid + L"." + id;
    HANDLE detach = CreateEventW(nullptr, FALSE, FALSE, key.c_str());
    CHECK(detach && GetLastError() != ERROR_ALREADY_EXISTS);
    CHECK(FAILED(physical_detach(&other, id.c_str())));
    CHECK(WaitForSingleObject(detach, 0) == WAIT_TIMEOUT);
    CHECK(physical_detach(&runtime, id.c_str()) == S_OK);
    CHECK(WaitForSingleObject(detach, 0) == WAIT_OBJECT_0);
    CloseHandle(detach);
    std::puts("USB guard tests passed");
    return 0;
}
