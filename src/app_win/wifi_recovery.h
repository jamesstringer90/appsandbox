#pragma once
#include <windows.h>

typedef struct WifiFailure {
    UINT64 vm_id;
    BOOL automatic;
    BOOL resume;
    wchar_t adapter[256];
} WifiFailure;

void wifi_recover(HWND owner, const WifiFailure *failure, BOOL home_edition);
void wifi_offer_resume(HWND owner, UINT message);
