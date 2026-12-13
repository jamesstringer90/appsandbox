#pragma once

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#else
#include <cstdio>
#include <memory>
#include <openssl/evp.h>
#include <sys/sysinfo.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace asb {

namespace dxil {

inline std::size_t shaderCacheBudget()
{
#if defined(_WIN32)
    MEMORYSTATUSEX memory{};memory.dwLength=sizeof(memory);
    if(GlobalMemoryStatusEx(&memory))
        return static_cast<std::size_t>(std::min<std::uint64_t>(memory.ullTotalPhys/32,memory.ullAvailPhys/8));
#else
    struct sysinfo memory{};
    if(!sysinfo(&memory)) {
        std::uint64_t available = std::uint64_t(memory.freeram) * memory.mem_unit;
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
        return static_cast<std::size_t>(std::min<std::uint64_t>(std::uint64_t(memory.totalram) * memory.mem_unit/32,available/8));
    }
#endif
    return 0;
}

}

using RuntimeShaderKey=std::array<std::uint8_t,32>;
inline bool runtimeShaderDigest(std::initializer_list<std::pair<const void *,std::size_t>> parts,RuntimeShaderKey &key)
{
#if defined(_WIN32)
    struct Algorithm {
        BCRYPT_ALG_HANDLE handle=nullptr;
        Algorithm(){if(BCryptOpenAlgorithmProvider(&handle,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0)handle=nullptr;}
        ~Algorithm(){if(handle)BCryptCloseAlgorithmProvider(handle,0);}
    };
    static const Algorithm algorithm;
    if(!algorithm.handle)return false;
    for(const auto &part:parts)if(part.second>ULONG_MAX)return false;
    BCRYPT_HASH_HANDLE hash=nullptr;
    auto status=BCryptCreateHash(algorithm.handle,&hash,nullptr,0,nullptr,0,0);
    for(const auto &part:parts){
        if(status<0)break;
        if(part.second)status=BCryptHashData(hash,reinterpret_cast<PUCHAR>(const_cast<void *>(part.first)),static_cast<ULONG>(part.second),0);
    }
    if(status>=0)status=BCryptFinishHash(hash,key.data(),static_cast<ULONG>(key.size()),0);
    if(hash)BCryptDestroyHash(hash);
    return status>=0;
#else
    using Digest = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    Digest digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1)
        return false;
    for (const auto &part : parts)
        if (part.second && EVP_DigestUpdate(digest.get(), part.first, part.second) != 1)
            return false;
    unsigned length = 0;
    return EVP_DigestFinal_ex(digest.get(), key.data(), &length) == 1 && length == key.size();
#endif
}

#if defined(_WIN32)
template<bool Worker> struct ShaderDiskCache {
    static std::wstring shaderCacheDirectory()
    {
        static const auto directory=[]{
            const auto length=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
            if(!length)return std::wstring{};
            std::wstring path(length,L'\0');
            const auto used=GetEnvironmentVariableW(L"LOCALAPPDATA",path.data(),length);
            if(!used||used>=length)return std::wstring{};
            path.resize(used);
            for(const auto *component:{L"\\AppSandbox",Worker?L"\\VulkanGpu":L"\\MetalGpu",L"\\ShaderCache"}){
                path+=component;
                if(!CreateDirectoryW(path.c_str(),nullptr)&&GetLastError()!=ERROR_ALREADY_EXISTS)return std::wstring{};
                const auto attributes=GetFileAttributesW(path.c_str());
                if(attributes==INVALID_FILE_ATTRIBUTES||!(attributes&FILE_ATTRIBUTE_DIRECTORY)||
                    (attributes&FILE_ATTRIBUTE_REPARSE_POINT))return std::wstring{};
            }
            return path;
        }();
        return directory;
    }

    static std::wstring shaderCacheFile(const RuntimeShaderKey &key)
    {
        auto path=shaderCacheDirectory();
        if(path.empty())return {};
        static constexpr wchar_t hex[]=L"0123456789abcdef";
        path+=L'\\';
        for(auto byte:key){path+=hex[byte>>4];path+=hex[byte&15];}
        path+=L".shader";
        return path;
    }
    static void pruneShaderCache(std::size_t bytesWritten)
    {
        static std::atomic<std::uint64_t> writes{0};
        if constexpr(Worker){
            constexpr std::uint64_t interval=UINT64_C(256)*1024*1024;
            const auto before=writes.fetch_add(bytesWritten,std::memory_order_relaxed);
            if(before&&before/interval==(before+bytesWritten)/interval)return;
        }else if(writes.fetch_add(1,std::memory_order_relaxed)%128)return;
        const auto directory=shaderCacheDirectory();
        if(directory.empty())return;
        WIN32_FIND_DATAW data{};
        const auto search=FindFirstFileW((directory+L"\\*.shader").c_str(),&data);
        if(search==INVALID_HANDLE_VALUE)return;
        struct Record {std::wstring name;std::uint64_t bytes,time;};
        std::vector<Record> records;
        std::uint64_t total=0;
        try{
            do{
                if(data.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))continue;
                if(std::wcslen(data.cFileName)!=71)continue;
                const auto bytes=(std::uint64_t(data.nFileSizeHigh)<<32)|data.nFileSizeLow;
                const auto time=(std::uint64_t(data.ftLastWriteTime.dwHighDateTime)<<32)|data.ftLastWriteTime.dwLowDateTime;
                records.push_back({data.cFileName,bytes,time});
                total+=bytes;
            }while(FindNextFileW(search,&data));
        }catch(const std::bad_alloc &){FindClose(search);return;}
        FindClose(search);
        constexpr std::uint64_t budget=UINT64_C(4)*1024*1024*1024;
        if(total<=budget)return;
        std::sort(records.begin(),records.end(),[](const auto &a,const auto &b){return a.time<b.time;});
        for(const auto &record:records){
            if(total<=budget)break;
            if(DeleteFileW((directory+L"\\"+record.name).c_str()))total-=record.bytes;
        }
    }

    static bool read(const RuntimeShaderKey &key,std::vector<std::uint8_t> &value,std::size_t minimum,std::size_t limit)
    {
        const auto path=shaderCacheFile(key);
        if(path.empty())return false;
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        if(handle==INVALID_HANDLE_VALUE)return false;
        LARGE_INTEGER size{};DWORD received=0;BY_HANDLE_FILE_INFORMATION info{};
        bool ok=GetFileInformationByHandle(handle,&info)&&!(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))&&
            GetFileSizeEx(handle,&size)&&size.QuadPart>=static_cast<LONGLONG>(minimum)&&size.QuadPart<=static_cast<LONGLONG>(limit);
        try{
            if(ok){value.resize(static_cast<std::size_t>(size.QuadPart));
                ok=ReadFile(handle,value.data(),static_cast<DWORD>(value.size()),&received,nullptr)&&received==value.size();}
        }catch(...){CloseHandle(handle);throw;}
        CloseHandle(handle);
        return ok;
    }

    static HRESULT write(const RuntimeShaderKey &key,const std::vector<std::uint8_t> &value)
    {
        if(value.size()>MAXDWORD)return E_INVALIDARG;
        const auto path=shaderCacheFile(key);
        if(path.empty())return E_FAIL;
        static std::atomic<std::uint64_t> sequence{0};
        const auto temporary=path+L"."+std::to_wstring(GetCurrentProcessId())+L"."+
            std::to_wstring(GetCurrentThreadId())+L"."+std::to_wstring(sequence.fetch_add(1,std::memory_order_relaxed))+L".tmp";
        const auto file=CreateFileW(temporary.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_TEMPORARY,nullptr);
        if(file==INVALID_HANDLE_VALUE)return HRESULT_FROM_WIN32(GetLastError());
        DWORD written=0;
        const bool ok=WriteFile(file,value.data(),static_cast<DWORD>(value.size()),&written,nullptr)&&written==value.size();
        CloseHandle(file);
        if(!ok||!MoveFileExW(temporary.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)){
            DeleteFileW(temporary.c_str());return E_FAIL;
        }
        pruneShaderCache(value.size());
        return S_OK;
    }
};
#endif

}
