#pragma once
#include "hcs_vm.h"

HRESULT ubuntu_encrypt(const wchar_t *source, const wchar_t *destination,
                       DWORD size_gb, char passphrase[129]);
