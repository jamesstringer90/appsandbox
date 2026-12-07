#include <winsock2.h>
#include <windows.h>
#include <commctrl.h>
#include <iphlpapi.h>
#include <objbase.h>
#include <wincrypt.h>
#include <stdio.h>
#include "wifi_recovery.h"
#include "resource.h"
#include "asb_core.h"
#include "hcs_vm.h"
#include "hcn_network.h"
#include "ui.h"
#include "webview2_bridge.h"
#include <stdlib.h>

#pragma comment(lib,"iphlpapi.lib")
#pragma comment(lib,"crypt32.lib")
#pragma comment(lib,"ole32.lib")
#pragma comment(lib,"advapi32.lib")

/* One-shot reminder, never an instruction to install or change networking.
   Only written when Windows actually requests a reboot. */
static const wchar_t settings_key[] = L"Software\\AppSandbox";
static const wchar_t pending_value[] = L"PendingWifiSetup";

void wifi_offer_resume(HWND owner, UINT message)
{
    WifiFailure pending = {0};
    DWORD size = sizeof(pending);
    if (RegGetValueW(HKEY_CURRENT_USER, settings_key, pending_value, RRF_RT_REG_BINARY,
                     NULL, &pending, &size) != ERROR_SUCCESS) return;
    RegDeleteKeyValueW(HKEY_CURRENT_USER, settings_key, pending_value);
    if (size != sizeof(pending) || !pending.adapter[0] ||
        !wmemchr(pending.adapter, 0, ARRAYSIZE(pending.adapter))) return;
    if (pending.vm_id) {
        VmInstance *vm = asb_find_vm_by_id(pending.vm_id);
        if (!vm || vm->network_mode != NET_EXTERNAL ||
            _wcsicmp(vm->net_adapter, pending.automatic ? L"" : pending.adapter)) return;
    }
    WifiFailure *copy = malloc(sizeof(*copy));
    if (!copy) return;
    *copy = pending;
    copy->resume = TRUE;
    if (!PostMessageW(owner, message, 0, (LPARAM)copy)) free(copy);
}

typedef struct {
    wchar_t name[256], target[64];
} Switch;

typedef struct {
    Switch choices[6];
    int count;
} Choices;

static void collect_switch(const wchar_t *name, const wchar_t *target, void *ctx)
{
    Choices *list = ctx;
    if (list->count >= (int)ARRAYSIZE(list->choices)) return;
    Switch *s = &list->choices[list->count++];
    wcscpy_s(s->name, ARRAYSIZE(s->name), name);
    wcscpy_s(s->target, ARRAYSIZE(s->target), target);
}

static void match_switch(const wchar_t *name, const wchar_t *target, void *ctx)
{
    Switch *s = ctx;
    if (!_wcsicmp(name, s->name))
        wcscpy_s(s->target, ARRAYSIZE(s->target), target);
}

typedef struct {
    HANDLE process, visible, check;
    Switch created;
    DWORD last_check;
} Setup;

/* The script is an executable resource. Only OS-generated GUIDs are passed
   as arguments. No downloaded scripts, user paths or adapter names run here. */
static HANDLE launch_setup(const GUID *adapter, const wchar_t *attempt)
{
    wchar_t dir[MAX_PATH], exe[MAX_PATH], id[40];
    DWORD len = GetSystemDirectoryW(dir, ARRAYSIZE(dir));
    if (!len || len >= ARRAYSIZE(dir) || !StringFromGUID2(adapter, id, ARRAYSIZE(id)) ||
        swprintf_s(exe, ARRAYSIZE(exe), L"%s\\WindowsPowerShell\\v1.0\\powershell.exe", dir) < 0)
        return NULL;
    HRSRC res = FindResourceW(NULL, MAKEINTRESOURCEW(IDR_WIFI_RECOVERY), RT_RCDATA);
    DWORD bytes = res ? SizeofResource(NULL, res) : 0;
    const char *src = bytes ? LockResource(LoadResource(NULL, res)) : NULL;
    if (!src || bytes > 11000) return NULL;
    wchar_t script[11200], cmd[32768];
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, (int)bytes, script, 11000);
    if (!n || swprintf_s(script+n, ARRAYSIZE(script)-n,
        L"\nexit (Invoke-WifiRecovery '%s' '%s')\n", id, attempt) < 0) return NULL;
    int prefix = swprintf_s(cmd, ARRAYSIZE(cmd), L"\"%s\" -NoProfile -NonInteractive -STA -EncodedCommand ", exe);
    if (prefix < 0) return NULL;
    DWORD capacity = (DWORD)ARRAYSIZE(cmd) - prefix;
    if (!CryptBinaryToStringW((BYTE *)script, (DWORD)(wcslen(script)*sizeof(wchar_t)),
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, cmd+prefix, &capacity)) return NULL;
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, dir, &si, &pi))
        return NULL;
    CloseHandle(pi.hThread);
    return pi.hProcess;
}

static HRESULT CALLBACK progress(HWND dialog, UINT msg, WPARAM wp, LPARAM lp, LONG_PTR data)
{
    Setup *setup = (Setup *)data;
    (void)lp;
    if (msg == TDN_CREATED) {
        SendMessageW(dialog, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 40);
        SendMessageW(dialog, TDM_ENABLE_BUTTON, IDOK, FALSE);
    } else if (msg == TDN_BUTTON_CLICKED) {
        return WaitForSingleObject(setup->process, 0) == WAIT_OBJECT_0 ? S_OK : S_FALSE;
    } else if (msg == TDN_TIMER) {
        if (WaitForSingleObject(setup->process, 0) == WAIT_OBJECT_0) {
            SendMessageW(dialog, TDM_ENABLE_BUTTON, IDOK, TRUE);
            SendMessageW(dialog, TDM_CLICK_BUTTON, IDOK, 0);
        } else if (!setup->created.target[0] && (DWORD)wp - setup->last_check >= 750 &&
                   WaitForSingleObject(setup->check, 0) == WAIT_OBJECT_0) {
            setup->last_check = (DWORD)wp;
            hcn_enum_external_switches(match_switch, &setup->created);
            if (setup->created.target[0]) SetEvent(setup->visible);
        }
    }
    return S_OK;
}

static DWORD configure(HWND owner, const wchar_t *adapter, Switch *selected)
{
    NET_LUID luid;
    GUID id, nonce;
    wchar_t guid[40], event[96];
    Setup setup = {0};
    DWORD result = 1;
    if (ConvertInterfaceAliasToLuid(adapter, &luid) != NO_ERROR ||
        luid.Info.IfType != IF_TYPE_IEEE80211 || ConvertInterfaceLuidToGuid(&luid, &id) != NO_ERROR ||
        FAILED(CoCreateGuid(&nonce)) || !StringFromGUID2(&nonce, guid, ARRAYSIZE(guid))) return 1;
    guid[37] = 0; /* omit GUID braces in event and switch names */
    _wcslwr_s(guid, ARRAYSIZE(guid));
    swprintf_s(setup.created.name, ARRAYSIZE(setup.created.name), L"AppSandbox Wi-Fi %.8s", guid+1);
    swprintf_s(event, ARRAYSIZE(event), L"Local\\AppSandboxWifi-%s", guid+1);
    setup.visible = CreateEventW(NULL, TRUE, FALSE, event);
    wcscat_s(event, ARRAYSIZE(event), L"-check");
    setup.check = CreateEventW(NULL, TRUE, FALSE, event);
    if (!setup.visible || !setup.check) goto done;
    setup.process = launch_setup(&id, guid+1);
    if (!setup.process) goto done;
    TASKDIALOGCONFIG dialog = { sizeof(dialog) };
    dialog.hwndParent = owner;
    dialog.dwFlags = TDF_CALLBACK_TIMER | TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.pszWindowTitle = L"App Sandbox";
    dialog.pszMainInstruction = L"Preparing external Wi-Fi";
    dialog.pszContent = L"Follow the Windows prompts. Installing optional components can take several minutes. Keep this window open while the connection is checked.";
    dialog.dwCommonButtons = TDCBF_OK_BUTTON;
    dialog.pfCallback = progress;
    dialog.lpCallbackData = (LONG_PTR)&setup;
    if (SUCCEEDED(TaskDialogIndirect(&dialog, NULL, NULL, NULL)) &&
        GetExitCodeProcess(setup.process, &result) && result == 0) {
        *selected = setup.created;
        if (!selected->target[0]) result = 1;
    }
done:
    if (setup.process) CloseHandle(setup.process);
    if (setup.visible) CloseHandle(setup.visible);
    if (setup.check) CloseHandle(setup.check);
    return result;
}

void wifi_recover(HWND owner, const WifiFailure *failure, BOOL home)
{
    Choices list = {0};
    Switch selected = {0};
    enum { CHECK_SWITCH = 10, USE_NAT = 11, FIRST_SWITCH = 100 };
    TASKDIALOG_BUTTON buttons[ARRAYSIZE(list.choices)+2];
    TASKDIALOGCONFIG dialog = { sizeof(dialog) };
    wchar_t title[320], message[640];
    int choice = IDCANCEL;
    hcn_enum_external_switches(collect_switch, &list);
    swprintf_s(title, ARRAYSIZE(title), failure->resume ? L"Continue external networking setup for %s?"
        : L"Windows could not connect External to %s", failure->adapter);
    dialog.hwndParent = owner;
    dialog.pszWindowTitle = L"App Sandbox";
    dialog.pszMainInstruction = title;
    dialog.pszContent = home
        ? L"Windows Home can use NAT or an available external switch. Cancel keeps your current settings."
        : L"Choose how to connect this VM. Cancel keeps your current settings.";
    dialog.dwFlags = TDF_USE_COMMAND_LINKS | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    dialog.nDefaultButton = IDCANCEL;
    dialog.pButtons = buttons;
    buttons[dialog.cButtons++] = (TASKDIALOG_BUTTON){USE_NAT, failure->vm_id
        ? L"Use NAT\nSave shared internet access for this VM. No extra Windows features or separate LAN address."
        : L"Create with NAT\nOpen the creation form with shared internet access selected."};
    for (int i=0; i<list.count; i++)
        buttons[dialog.cButtons++] = (TASKDIALOG_BUTTON){FIRST_SWITCH+i, list.choices[i].name};
    if (!home)
        buttons[dialog.cButtons++] = (TASKDIALOG_BUTTON){CHECK_SWITCH,
            L"Check shared switch options\nReview missing Windows components before making any changes."};
    if (FAILED(TaskDialogIndirect(&dialog, &choice, NULL, NULL)) || choice == IDCANCEL) return;
    if (choice == USE_NAT && !failure->vm_id) {
        webview2_post(L"{\"type\":\"createWithNat\"}");
        return;
    }
    if (choice >= FIRST_SWITCH && choice < FIRST_SWITCH+list.count) selected = list.choices[choice-FIRST_SWITCH];
    else if (choice == CHECK_SWITCH) {
        DWORD status = configure(owner, failure->adapter, &selected);
        ui_log(L"Optional Wi-Fi setup finished (status %lu).", status);
        if (status == 2 || status == 3) return;
        if (status == ERROR_SUCCESS_REBOOT_REQUIRED) {
            BOOL saved = RegSetKeyValueW(HKEY_CURRENT_USER, settings_key, pending_value,
                REG_BINARY, failure, sizeof(*failure)) == ERROR_SUCCESS;
            MessageBoxW(owner, saved
                ? L"Restart Windows when convenient. Reopen App Sandbox to continue setup. No switch has been created."
                : L"Restart Windows when convenient. Retry the VM and choose Check shared switch options to continue.",
                L"Restart required", MB_OK | MB_ICONINFORMATION);
            return;
        }
        if (status != 0) {
            const wchar_t *text = status == 4 ? L"The new switch was removed. Check your Wi-Fi connection. Your VM settings are unchanged."
                : L"Wi-Fi setup could not finish. Check Windows PowerShell availability and the Host Network Service log.";
            MessageBoxW(owner, text, L"External Wi-Fi", MB_OK);
            return;
        }
    } else if (choice != USE_NAT) return;

    /* A modal dialog can pump messages. Re-resolve the VM and never overwrite
       a selection changed while the user was reviewing Windows features. */
    VmInstance *vm = failure->vm_id ? asb_find_vm_by_id(failure->vm_id) : NULL;
    BOOL nat = choice == USE_NAT;
    int mode = nat ? NET_NAT : NET_EXTERNAL;
    if (vm && vm->network_mode == NET_EXTERNAL &&
        !_wcsicmp(vm->net_adapter, failure->automatic ? L"" : failure->adapter) &&
        SUCCEEDED(asb_vm_set_network_selection((AsbVm)vm, mode, nat ? NULL : selected.target))) {
        swprintf_s(message, ARRAYSIZE(message),
            L"Saved %s for %s. Start the VM now?", nat ? L"NAT" : selected.name, vm->name);
        if (MessageBoxW(owner, message, L"VM network", MB_YESNO | MB_ICONQUESTION) == IDYES) {
            vm = asb_find_vm_by_id(failure->vm_id);
            if (!vm || vm->network_mode != mode || (!nat && _wcsicmp(vm->net_adapter, selected.target)) ||
                FAILED(asb_vm_start((AsbVm)vm, -1, -1, L"")))
                MessageBoxW(owner, L"Could not start the VM. Check its settings and the log.",
                            L"VM network", MB_OK | MB_ICONWARNING);
        }
        return;
    } else if (nat) {
        MessageBoxW(owner, L"Could not save NAT. Check that the VM is stopped and review its network settings.",
                    L"VM network", MB_OK | MB_ICONWARNING);
        return;
    } else {
        swprintf_s(message, ARRAYSIZE(message),
            L"Choose External and select %s when creating or editing the VM.", selected.name);
    }
    MessageBoxW(owner, message, L"External Wi-Fi", MB_OK | MB_ICONINFORMATION);
}
