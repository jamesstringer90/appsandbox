#pragma once

#include "gpu-rpc.h"
#include <windows.h>
#include <dxcapi.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace asb::dxil {

inline std::size_t shaderCacheBudget()
{
    MEMORYSTATUSEX memory{};
    memory.dwLength=sizeof(memory);
    if(!GlobalMemoryStatusEx(&memory))return 0;
    return static_cast<std::size_t>(std::min<std::uint64_t>(memory.ullTotalPhys/32,memory.ullAvailPhys/8));
}

using CreateInstance = HRESULT (WINAPI *)(REFCLSID, REFIID, LPVOID *);

template<bool Worker = false> CreateInstance assemblerFactory()
{
    static int moduleAnchor;
    static const auto factory=[] {
        CreateInstance result=nullptr;HMODULE owner=nullptr;
        if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&moduleAnchor),&owner))return result;
        std::wstring path(32768,L'\0');
        const auto length=GetModuleFileNameW(owner,path.data(),static_cast<DWORD>(path.size()));
        if(!length||length>=path.size())return result;
        path.resize(length);const auto separator=path.find_last_of(L"\\/");
        if(separator==std::wstring::npos)return result;
        path.resize(separator+1);
        if constexpr (Worker) path+=L"drivers\\asbvulkan\\";
#if defined(_M_ARM64EC) || defined(_M_X64)
        path+=L"asb-dxcompiler-x64.dll";
#else
        path+=L"asb-dxcompiler-arm64.dll";
#endif
        HMODULE module=LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(module){const auto address=GetProcAddress(module,"DxcCreateInstance");
            static_assert(sizeof(result)==sizeof(address));std::memcpy(&result,&address,sizeof(result));}
        return result;
    }();
    return factory;
}

template<class Interface> struct ReleaseCom {
    void operator()(Interface *object) const { if (object) object->Release(); }
};

inline HRESULT disassembleShaderBlob(IDxcCompiler &compiler,IDxcBlob &input,
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> &text)
{
    IDxcBlobEncoding *raw=nullptr;
    const auto status=compiler.Disassemble(&input,&raw);text.reset(raw);
    if(FAILED(status))return status;
    if(!text||!text->GetBufferPointer()||!text->GetBufferSize()||text->GetBufferSize()>64u*1024u*1024u)return E_FAIL;
    return S_OK;
}

template<bool Worker> HRESULT disassemble(const std::vector<std::uint8_t> &dxil,
    std::unique_ptr<IDxcBlobUtf8,ReleaseCom<IDxcBlobUtf8>> &utf8)
{
    const auto factory=assemblerFactory<Worker>();
    if(!factory)return E_NOTIMPL;
    if(dxil.empty()||dxil.size()>ASB_GPU_RPC_DATA_CAP)return E_INVALIDARG;
    IDxcUtils *utilsRaw=nullptr;IDxcCompiler *compilerRaw=nullptr;
    auto status=factory(CLSID_DxcUtils,IID_PPV_ARGS(&utilsRaw));
    std::unique_ptr<IDxcUtils,ReleaseCom<IDxcUtils>> utils(utilsRaw);
    if(FAILED(status)||!utils)return FAILED(status)?status:E_FAIL;
    status=factory(CLSID_DxcCompiler,IID_PPV_ARGS(&compilerRaw));
    std::unique_ptr<IDxcCompiler,ReleaseCom<IDxcCompiler>> compiler(compilerRaw);
    if(FAILED(status)||!compiler)return FAILED(status)?status:E_FAIL;
    IDxcBlobEncoding *inputRaw=nullptr;
    status=utils->CreateBlob(dxil.data(),static_cast<UINT>(dxil.size()),DXC_CP_ACP,&inputRaw);
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> input(inputRaw);
    if(FAILED(status)||!input)return FAILED(status)?status:E_FAIL;
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> text;
    status=disassembleShaderBlob(*compiler,*input,text);
    if(FAILED(status))return status;
    IDxcBlobUtf8 *utf8Raw=nullptr;
    status=utils->GetBlobAsUtf8(text.get(),&utf8Raw);
    utf8.reset(utf8Raw);
    if(FAILED(status)||!utf8)return FAILED(status)?status:E_FAIL;
    return S_OK;
}

}
