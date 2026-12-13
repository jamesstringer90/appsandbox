#pragma once

#include "gpu-rpc.h"
#include "dxil-compiler.h"
#if defined(_WIN32)
#include "../../vendor/dxilconv/DxbcConverter.h"
#include <objbase.h>
#endif
#include <mutex>
#include <cstdint>
#include <cstring>
#include <vector>
#include <utility>

namespace asb::dxil {

constexpr std::uint32_t dxbcMagic = 0x43425844, dxilMagic = 0x4c495844;
constexpr std::uint32_t maxShaderBytes = ASB_GPU_RPC_DATA_CAP;

inline bool inspectContainer(const std::uint32_t *code, std::uint32_t bytes, bool &hasDxil)
{
    hasDxil = false;
    if (bytes < 32 || bytes > maxShaderBytes || code[0] != dxbcMagic || code[6] != bytes || code[7] > (bytes - 32) / 4)
        return false;
    const auto *start = reinterpret_cast<const std::uint8_t *>(code);
    for (std::uint32_t i = 0; i < code[7]; ++i) {
        const auto offset = code[8 + i];
        if (offset > bytes - 8)
            return false;
        std::uint32_t kind, length;
        std::memcpy(&kind, start + offset, sizeof(kind));
        std::memcpy(&length, start + offset + 4, sizeof(length));
        if (length > bytes - offset - 8)
            return false;
        hasDxil |= kind == dxilMagic;
    }
    return true;
}

#if defined(_WIN32)
inline CreateInstance converterFactory()
{
    static const auto factory = [] {
        CreateInstance result = nullptr;
        HMODULE module = LoadLibraryExW(L"dxilconv.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module) {
            auto address = GetProcAddress(module, "DxcCreateInstance");
            static_assert(sizeof(result) == sizeof(address));
            std::memcpy(&result, &address, sizeof(result));
        }
        return result;
    }();
    return factory;
}

struct FreeTaskMemory {
    void operator()(void *memory) const { CoTaskMemFree(memory); }
};
#endif

inline bool deterministicShaderRejection(HRESULT status)
{
    switch(static_cast<std::uint32_t>(status)){
    case 0x80AA0009: case 0x80AA000E: case 0x80AA000F: case 0x80AA0010:
    case 0x80AA0011: case 0x80AA0012: case 0x80AA0013: case 0x80AA0014:
    case 0x80AA001F:
        return true;
    default:return false;
    }
}

template<bool Worker> bool assembleOriginalBitcode(const void *bitcode,std::uint32_t bytes,std::vector<std::uint8_t> &dxil,bool &identical,bool &reusable)
{
    identical=false;reusable=false;
    const auto factory=assemblerFactory<Worker>();if(!factory||!bitcode||!bytes)return false;
    IDxcUtils *utilsRaw=nullptr;IDxcAssembler *assemblerRaw=nullptr;
    auto status=factory(CLSID_DxcUtils,IID_PPV_ARGS(&utilsRaw));
    std::unique_ptr<IDxcUtils,ReleaseCom<IDxcUtils>> utils(utilsRaw);
    if(FAILED(status)||!utils)return false;
    status=factory(CLSID_DxcAssembler,IID_PPV_ARGS(&assemblerRaw));
    std::unique_ptr<IDxcAssembler,ReleaseCom<IDxcAssembler>> assembler(assemblerRaw);
    if(FAILED(status)||!assembler)return false;
    IDxcBlobEncoding *inputRaw=nullptr;status=utils->CreateBlob(bitcode,bytes,DXC_CP_ACP,&inputRaw);
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> input(inputRaw);
    if(FAILED(status)||!input)return false;
    IDxcOperationResult *operationRaw=nullptr;status=assembler->AssembleToContainer(input.get(),&operationRaw);
    std::unique_ptr<IDxcOperationResult,ReleaseCom<IDxcOperationResult>> operation(operationRaw);
    if(FAILED(status)||!operation||FAILED(operation->GetStatus(&status)))return false;
    if(FAILED(status)){reusable=status==E_FAIL||deterministicShaderRejection(status);return false;}
    IDxcBlob *blobRaw=nullptr;status=operation->GetResult(&blobRaw);
    std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> blob(blobRaw);
    if(FAILED(status)||!blob||blob->GetBufferSize()<32||blob->GetBufferSize()>maxShaderBytes)return false;
    const auto *data=static_cast<const std::uint8_t *>(blob->GetBufferPointer());const auto size=blob->GetBufferSize();
    auto read=[&](SIZE_T offset){std::uint32_t value;std::memcpy(&value,data+offset,4);return value;};
    if(read(0)!=dxbcMagic||read(24)!=size||read(28)>(size-32)/4)return false;
    for(UINT i=0;i<read(28);++i){
        const auto offset=read(32+4*i);if(offset>size-8)return false;
        const auto part=read(offset+4);if(part>size-offset-8)return false;
        if(read(offset)!=dxilMagic)continue;
        if(part<24)return false;
        const auto header=SIZE_T(offset)+8;const auto start=read(header+16);const auto length=read(header+20);
        if(start<16||start>part-8||length>part-8-start)return false;
        identical=length==bytes&&!std::memcmp(data+header+8+start,bitcode,bytes);
        dxil.assign(data,data+size);reusable=true;return true;
    }
    return false;
}


inline void put(std::vector<std::uint8_t> &data, std::size_t offset, std::uint32_t value)
{
    std::memcpy(data.data() + offset, &value, sizeof(value));
}

template<bool Worker = false> HRESULT wrapProgram(const void *program, std::uint32_t bytes, std::vector<std::uint8_t> &dxil,bool &reusable)
{
    reusable=false;
    if (!program || bytes < 24 || bytes > maxShaderBytes - 44)
        return E_INVALIDARG;
    const auto *source=static_cast<const std::uint8_t *>(program);
    auto read=[](const std::uint8_t *data,std::size_t offset){
        std::uint32_t value;std::memcpy(&value,data+offset,4);return value;
    };
    const auto bitcodeOffset=read(source,16),bitcodeBytes=read(source,20);
    if(bitcodeOffset<16||bitcodeOffset>bytes-8||bitcodeBytes>bytes-8-bitcodeOffset)return E_INVALIDARG;
    struct Part { const std::uint8_t *data;std::uint32_t bytes; };
    std::vector<Part> metadata;
    std::vector<std::uint8_t> assembled;
    bool identical=false;
    if(assembleOriginalBitcode<Worker>(source+8+bitcodeOffset,bitcodeBytes,assembled,identical,reusable)){
        if(identical){dxil=std::move(assembled);return S_OK;}
        const auto *data=assembled.data();
        for(std::uint32_t i=0;i<read(data,28);++i){
            const auto offset=read(data,32+4*i);
            if(offset>assembled.size()-8)return E_INVALIDARG;
            const auto kind=read(data,offset),length=read(data,offset+4);
            if(length>assembled.size()-offset-8)return E_INVALIDARG;
            if(kind==0x30494653u||kind==0x31475349u||kind==0x3147534fu||
                kind==0x31475350u||kind==0x30565350u||kind==0x4e475349u||
                kind==0x4e47534fu||kind==0x4e475350u||
                ((read(source,0)>>16)==6&&kind==0x54414452u)){
                if(length>UINT32_MAX-8)return E_INVALIDARG;
                metadata.push_back({data+offset,length+8});
            }
        }
    }
    std::uint64_t total=32+4*(metadata.size()+1)+8+bytes;
    for(const auto &part:metadata)total+=part.bytes;
    if(total>maxShaderBytes||total>UINT32_MAX)return E_INVALIDARG;
    dxil.assign(static_cast<std::size_t>(total),0);
    put(dxil,0,dxbcMagic);
    put(dxil,20,1);
    put(dxil,24,static_cast<std::uint32_t>(total));
    put(dxil,28,static_cast<std::uint32_t>(metadata.size()+1));
    std::uint32_t offset=32+4*static_cast<std::uint32_t>(metadata.size()+1);
    for(std::size_t i=0;i<metadata.size();++i){
        put(dxil,32+4*i,offset);
        std::memcpy(dxil.data()+offset,metadata[i].data,metadata[i].bytes);
        offset+=metadata[i].bytes;
    }
    put(dxil,32+4*metadata.size(),offset);
    put(dxil,offset,dxilMagic);
    put(dxil,offset+4,bytes);
    std::memcpy(dxil.data()+offset+8,program,bytes);
    return S_OK;
}

#if defined(_WIN32)
template<bool Worker> HRESULT wrapBitcode(const void *bitcode, std::uint32_t bytes, std::uint32_t shaderKind,
                    std::vector<std::uint8_t> &dxil,bool &reusable)
{
    reusable=false;
    if (!bitcode || !bytes || bytes > maxShaderBytes - 71)
        return E_INVALIDARG;
    std::vector<std::uint8_t> program(24 + ((bytes + 3u) & ~3u), 0);
    put(program, 0, (shaderKind << 16) | 0x60u);
    put(program, 4, static_cast<std::uint32_t>(program.size() / 4));
    put(program, 8, dxilMagic);
    put(program, 12, 0x100);
    put(program, 16, 16);
    put(program, 20, bytes);
    std::memcpy(program.data() + 24, bitcode, bytes);
    return wrapProgram<Worker>(program.data(), static_cast<std::uint32_t>(program.size()), dxil,reusable);
}

template<bool Worker> HRESULT convertLegacy(const UINT *code, std::uint32_t bytes, bool container,
    const void *input, UINT inputCount, const void *output, UINT outputCount, const void *patch, UINT patchCount,
    std::vector<std::uint8_t> &dxil, bool &reusable)
{
    reusable=false;
    const auto factory = converterFactory();
    if (!factory)
        return E_NOTIMPL;
    static std::mutex compilerMutex;
    std::lock_guard<std::mutex> guard(compilerMutex);
    IDxbcConverter *raw = nullptr;
    HRESULT status = factory(CLSID_DxbcConverter, __uuidof(IDxbcConverter), reinterpret_cast<void **>(&raw));
    std::unique_ptr<IDxbcConverter, ReleaseCom<IDxbcConverter>> converter(raw);
    if (FAILED(status) || !converter)
        return FAILED(status) ? status : E_UNEXPECTED;
    if (container) {
        void *converted = nullptr;
        UINT size = 0;
        status = converter->Convert(code, bytes, nullptr, &converted, &size, nullptr);
        std::unique_ptr<void, FreeTaskMemory> owner(converted);
        if (FAILED(status) || !converted || !size || size > maxShaderBytes)
            return FAILED(status) ? status : E_INVALIDARG;
        auto *start = static_cast<const std::uint8_t *>(converted);
        dxil.assign(start, start + size);
        reusable=true;
        return S_OK;
    }
    IDxcBlob *converted = nullptr;
    status = converter->ConvertInDriver(code, input, inputCount, output, outputCount,
        patch, patchCount, nullptr, &converted, nullptr);
    std::unique_ptr<IDxcBlob, ReleaseCom<IDxcBlob>> owner(converted);
    if (FAILED(status) || !converted || converted->GetBufferSize() > maxShaderBytes)
        return FAILED(status) ? status : E_INVALIDARG;
    return wrapBitcode<Worker>(converted->GetBufferPointer(), static_cast<UINT>(converted->GetBufferSize()),
        code[0] >> 16, dxil,reusable);
}
#endif

}
