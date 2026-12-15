#include "shader-ingress.h"
#include "dxil-query-instrumentation.h"
#include "ddi-trace.h"
#include "shader-cache-identity.h"
#if defined(_WIN32)
#include "../../vendor/dxilconv/DxbcConverter.h"
#include <objbase.h>
#include <bcrypt.h>
#else
struct IStream;
using BSTR = WCHAR *;
#undef __uuidof
#define LLVM_SUPPORT_WIN_ADAPTER_H
#define CROSS_PLATFORM_UUIDOF(interface, spec) struct __declspec(uuid(spec)) interface;
#include <dxc/dxcapi.h>
#undef CROSS_PLATFORM_UUIDOF
#undef LLVM_SUPPORT_WIN_ADAPTER_H
#include <dlfcn.h>
#include <openssl/evp.h>
#endif
#include <cstring>
#include <string>
#include <algorithm>
#include <iterator>
#include <list>
#include <initializer_list>
#include <utility>
#include <cwchar>
#include <condition_variable>
#include <exception>
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace asb::ddi {
namespace {
constexpr std::uint32_t dxbcMagic = 0x43425844, dxilMagic = 0x4c495844;
constexpr std::uint32_t maxShaderBytes = ASB_GPU_RPC_DATA_CAP;
thread_local const RuntimeShaderCacheScope *runtimeShaderCache=nullptr;

#if defined(_WIN32)
struct ShaderCompilerPool {
    PTP_POOL pool = nullptr;
    ShaderCompilerPool()
    {
        pool = CreateThreadpool(nullptr);
        if (!pool) return;
        TP_POOL_STACK_INFORMATION stack{};
        stack.StackReserve = 1024 * 1024;
        stack.StackCommit = 64 * 1024;
        if (!SetThreadpoolStackInformation(pool, &stack)) {
            CloseThreadpool(pool);
            pool = nullptr;
        }
    }
    ~ShaderCompilerPool() { if (pool) CloseThreadpool(pool); }
};

struct MipMetadataWork {
    std::string_view source;
    const std::vector<MipDescriptorRange> &ranges;
    const std::vector<std::uint64_t> &samplers;
    const std::vector<FeedbackStaticSampler> *feedback;
    UINT count;
    std::string &output;
    bool &comparison;
    bool result = false;
    std::exception_ptr failure{};
    void run()
    {
        result = legalizeMipMetadataModule(source, ranges, samplers, feedback, count, output, comparison);
    }
    static void CALLBACK dispatch(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK) noexcept
    {
        auto &work = *static_cast<MipMetadataWork *>(context);
        try { work.run(); }
        catch (...) { work.failure = std::current_exception(); }
    }
};

bool prepareMipMetadata(std::string_view source, const std::vector<MipDescriptorRange> &ranges,
    const std::vector<std::uint64_t> &samplers, const std::vector<FeedbackStaticSampler> *feedback,
    UINT count, std::string &output, bool &comparison)
{
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    const auto current = reinterpret_cast<ULONG_PTR>(&low);
    MipMetadataWork work{source, ranges, samplers, feedback, count, output, comparison};
    if (current >= low && current <= high && current - low >= 512 * 1024) {
        work.run();
        return work.result;
    }
    static ShaderCompilerPool compiler;
    if (!compiler.pool) throw std::bad_alloc();
    TP_CALLBACK_ENVIRON environment{};
    InitializeThreadpoolEnvironment(&environment);
    SetThreadpoolCallbackPool(&environment, compiler.pool);
    SetThreadpoolCallbackRunsLong(&environment);
    const auto job = CreateThreadpoolWork(MipMetadataWork::dispatch, &work, &environment);
    if (!job) {
        DestroyThreadpoolEnvironment(&environment);
        throw std::bad_alloc();
    }
    SubmitThreadpoolWork(job);
    WaitForThreadpoolWorkCallbacks(job, FALSE);
    CloseThreadpoolWork(job);
    DestroyThreadpoolEnvironment(&environment);
    if (work.failure) std::rethrow_exception(work.failure);
    return work.result;
}
#else
constexpr auto prepareMipMetadata = legalizeMipMetadataModule;
#endif

using CreateInstance = HRESULT (WINAPI *)(REFCLSID, REFIID, LPVOID *);

// Windows supplies both native personalities of this compiler. Retain the
// system module for the process lifetime, and serialize its compiler calls.
#if defined(_WIN32)
CreateInstance converterFactory()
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
#endif

// The Windows DDI may supply the raw DXIL program rather than a full DXBC
// container. The genuine Microsoft SDK assembler can recover the original
// signature/PSV metadata from its bitcode without translating the shader.
// Load the architecture-appropriate, signed SDK component staged beside
// the ARM64X UMD, never an arbitrary DLL from the process search path.
CreateInstance assemblerFactory()
{
    static int moduleAnchor;
    static const auto factory=[] {
        CreateInstance result=nullptr;
#if defined(_WIN32)
        HMODULE owner=nullptr;
        if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&moduleAnchor),&owner))return result;
        std::wstring path(32768,L'\0');
        const auto length=GetModuleFileNameW(owner,path.data(),static_cast<DWORD>(path.size()));
        if(!length||length>=path.size())return result;
        path.resize(length);const auto separator=path.find_last_of(L"\\/");
        if(separator==std::wstring::npos)return result;
        path.resize(separator+1);
#if defined(_M_ARM64EC) || defined(_M_X64)
        path+=L"asb-dxcompiler-x64.dll";
#else
        path+=L"asb-dxcompiler-arm64.dll";
#endif
        HMODULE module=LoadLibraryExW(path.c_str(),nullptr,LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
        if(module){const auto address=GetProcAddress(module,"DxcCreateInstance");
            static_assert(sizeof(result)==sizeof(address));std::memcpy(&result,&address,sizeof(result));}
#else
        Dl_info info{};
        if (!dladdr(&moduleAnchor, &info) || !info.dli_fname) return result;
        std::string path(info.dli_fname);
        const auto separator=path.find_last_of('/');
        if(separator==std::string::npos)return result;
        path.resize(separator+1);
        path+="libdxcompiler.so";
        auto module=dlopen(path.c_str(),RTLD_NOW|RTLD_LOCAL);
        if(module){const auto address=dlsym(module,"DxcCreateInstance");
            static_assert(sizeof(result)==sizeof(address));std::memcpy(&result,&address,sizeof(result));}
#endif
        return result;
    }();
    return factory;
}

template<class Interface> struct ReleaseCom {
    void operator()(Interface *object) const { if (object) object->Release(); }
};
#if defined(_WIN32)
struct FreeTaskMemory {
    void operator()(void *memory) const { CoTaskMemFree(memory); }
};
#endif

bool deterministicShaderRejection(HRESULT status)
{
    switch(static_cast<std::uint32_t>(status)){
    case 0x80AA0009: case 0x80AA000E: case 0x80AA000F: case 0x80AA0010:
    case 0x80AA0011: case 0x80AA0012: case 0x80AA0013: case 0x80AA0014:
    case 0x80AA001F:
        return true;
    default:return false;
    }
}
bool validateShaderContainer(CreateInstance factory,IDxcBlob *container,HRESULT *rejection=nullptr)
{
    if(rejection)*rejection=S_OK;
    IDxcValidator *validatorRaw=nullptr;
    auto status=factory(CLSID_DxcValidator,IID_PPV_ARGS(&validatorRaw));
    std::unique_ptr<IDxcValidator,ReleaseCom<IDxcValidator>> validator(validatorRaw);
    if(FAILED(status)||!validator)return false;
    IDxcOperationResult *validationRaw=nullptr;
    status=validator->Validate(container,DxcValidatorFlags_Default,&validationRaw);
    std::unique_ptr<IDxcOperationResult,ReleaseCom<IDxcOperationResult>> validation(validationRaw);
    if(FAILED(status)||!validation||FAILED(validation->GetStatus(&status)))return false;
    if(rejection&&deterministicShaderRejection(status))*rejection=status;
#if defined(_WIN32)
    if (FAILED(status) && TraceLoggingProviderEnabled(umdDiagnostics, 4, 1)) {
        IDxcBlobEncoding *errorsRaw = nullptr;
        if (SUCCEEDED(validation->GetErrorBuffer(&errorsRaw)) && errorsRaw) {
            std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> errors(errorsRaw);
            TraceLoggingWrite(umdDiagnostics, "ShaderValidationError", TraceLoggingLevel(4), TraceLoggingKeyword(1),
                TraceLoggingHexUInt32(static_cast<std::uint32_t>(status), "Status"),
                TraceLoggingCountedString(static_cast<const char *>(errors->GetBufferPointer()),
                    static_cast<USHORT>(std::min<SIZE_T>(errors->GetBufferSize(), 8192)), "Message"));
        }
    }
#endif
    return SUCCEEDED(status);
}


bool assembleOriginalBitcode(const void *bitcode,std::uint32_t bytes,std::vector<std::uint8_t> &dxil,bool &identical,bool &reusable)
{
    identical=false;reusable=false;
    const auto factory=assemblerFactory();if(!factory||!bitcode||!bytes)return false;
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

HRESULT disassembleShaderBlob(IDxcCompiler &compiler,IDxcBlob &input,
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> &text)
{
    IDxcBlobEncoding *raw=nullptr;
    const auto status=compiler.Disassemble(&input,&raw);text.reset(raw);
    if(FAILED(status))return status;
    if(!text||!text->GetBufferPointer()||!text->GetBufferSize()||text->GetBufferSize()>64u*1024u*1024u)return E_FAIL;
    return S_OK;
}

void put(std::vector<std::uint8_t> &data, std::size_t offset, std::uint32_t value)
{
    std::memcpy(data.data() + offset, &value, sizeof(value));
}

// The Microsoft's DxilContainer.h defines the 32-byte container header,
// one part offset and an 8-byte part header. The DDI supplies a DXIL program
// rather than the original application container on this path.
HRESULT wrapProgram(const void *program, std::uint32_t bytes, std::vector<std::uint8_t> &dxil,bool &reusable)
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
    std::vector<std::uint8_t> assembled;
    bool identical=false;
    struct Part { const std::uint8_t *data;std::uint32_t bytes; };
    std::vector<Part> metadata;
    if(assembleOriginalBitcode(source+8+bitcodeOffset,bitcodeBytes,assembled,identical,reusable)){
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

HRESULT wrapBitcode(const void *bitcode, std::uint32_t bytes, std::uint32_t shaderKind,
                    std::vector<std::uint8_t> &dxil,bool &reusable)
{
    reusable=false;
    if (!bitcode || !bytes || bytes > maxShaderBytes - 71)
        return E_INVALIDARG;
    // ConvertInDriver returns an LLVM DXIL bitcode module. Repackage that
    // genuine compiler output using the public DXIL program-header format.
    std::vector<std::uint8_t> program(24 + ((bytes + 3u) & ~3u), 0);
    put(program, 0, (shaderKind << 16) | 0x60u);
    put(program, 4, static_cast<std::uint32_t>(program.size() / 4));
    put(program, 8, dxilMagic);
    put(program, 12, 0x100); // DXIL 1.0
    put(program, 16, 16);    // relative to DxilBitcodeHeader
    put(program, 20, bytes);
    std::memcpy(program.data() + 24, bitcode, bytes);
    return wrapProgram(program.data(), static_cast<std::uint32_t>(program.size()), dxil,reusable);
}

struct LegacyShaderSignatures {
    const D3D12DDIARG_SIGNATURE_ENTRY_0012 *input=nullptr,*output=nullptr,*patch=nullptr;
    UINT inputCount=0,outputCount=0,patchCount=0;
};

LegacyShaderSignatures legacyShaderSignatures(const D3D12DDIARG_CREATE_SHADER_0026 &description,ShaderStage stage)
{
    LegacyShaderSignatures signatures;
    auto &[input,output,patch,inputCount,outputCount,patchCount]=signatures;
    if (stage == ShaderStage::Hull || stage == ShaderStage::Domain) {
        if (auto io = description.IOSignatures.Tessellation) {
            input = io->pInputSignature; inputCount = io->NumInputSignatureEntries;
            output = io->pOutputSignature; outputCount = io->NumOutputSignatureEntries;
            patch = io->pPatchConstantSignature; patchCount = io->NumPatchConstantSignatureEntries;
        }
    } else if (stage != ShaderStage::Compute) {
        if (auto io = description.IOSignatures.Standard) {
            input = io->pInputSignature; inputCount = io->NumInputSignatureEntries;
            output = io->pOutputSignature; outputCount = io->NumOutputSignatureEntries;
        }
    }
    return signatures;
}

HRESULT convertLegacy(const D3D12DDIARG_CREATE_SHADER_0026 &description, ShaderStage stage,
                      bool container, std::uint32_t bytes, std::vector<std::uint8_t> &dxil,bool &reusable)
{
    reusable=false;
#if defined(_WIN32)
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
        status = converter->Convert(description.pShaderCode, bytes, nullptr, &converted, &size, nullptr);
        std::unique_ptr<void, FreeTaskMemory> owner(converted);
        if (FAILED(status) || !converted || !size || size > maxShaderBytes)
            return FAILED(status) ? status : E_INVALIDARG;
        auto *start = static_cast<const std::uint8_t *>(converted);
        dxil.assign(start, start + size);
        reusable=true;
        return S_OK;
    }
    const auto [input,output,patch,inputCount,outputCount,patchCount]=legacyShaderSignatures(description,stage);
    IDxcBlob *converted = nullptr;
    status = converter->ConvertInDriver(description.pShaderCode, input, inputCount, output, outputCount,
        patch, patchCount, nullptr, &converted, nullptr);
    std::unique_ptr<IDxcBlob, ReleaseCom<IDxcBlob>> owner(converted);
    if (FAILED(status) || !converted || converted->GetBufferSize() > maxShaderBytes)
        return FAILED(status) ? status : E_INVALIDARG;
    return wrapBitcode(converted->GetBufferPointer(), static_cast<UINT>(converted->GetBufferSize()),
        description.pShaderCode[0] >> 16, dxil,reusable);
#else
    (void)description; (void)stage; (void)container; (void)bytes; (void)dxil;
    return E_NOTIMPL;
#endif
}
}

static HRESULT cachedShaderIngress(const UINT *code,UINT bytes,ShaderStage stage,
    const D3D12DDIARG_CREATE_SHADER_0026 *legacy,bool container,std::vector<std::uint8_t> &dxil);

static HRESULT shaderDxilImpl(const UINT *code,const D3D12DDIARG_CREATE_SHADER_0026 *description,
    ShaderStage stage,std::vector<std::uint8_t> &dxil)
{
    if (!code)
        return E_INVALIDARG;
    if (code[0] == dxbcMagic) {
        const UINT bytes = code[6], parts = code[7];
        if (bytes < 32 || bytes > maxShaderBytes || parts > (bytes - 32) / 4)
            return E_INVALIDARG;
        const auto *start = reinterpret_cast<const std::uint8_t *>(code);
        bool hasDxil = false;
        for (UINT i = 0; i < parts; ++i) {
            const UINT offset = code[8 + i];
            if (offset > bytes - 8)
                return E_INVALIDARG;
            UINT kind, length;
            std::memcpy(&kind, start + offset, sizeof(kind));
            std::memcpy(&length, start + offset + 4, sizeof(length));
            if (length > bytes - offset - 8)
                return E_INVALIDARG;
            hasDxil |= kind == dxilMagic;
        }
        if (hasDxil) {
            dxil.assign(start, start + bytes);
            return S_OK;
        }
        return description?cachedShaderIngress(code,bytes,stage,description,true,dxil):E_INVALIDARG;
    }
    const UINT dwords = code[1];
    if (dwords < 2 || dwords > maxShaderBytes / 4)
        return E_INVALIDARG;
    if (dwords >= 6 && code[2] == dxilMagic) {
        const UINT bytes = dwords * 4;
        if (code[4] < 16 || code[4] > bytes - 8 || code[5] > bytes - 8 - code[4])
            return E_INVALIDARG;
        return cachedShaderIngress(code,bytes,stage,nullptr,false,dxil);
    }
    return description?cachedShaderIngress(code,dwords*4,stage,description,false,dxil):E_INVALIDARG;
}

HRESULT shaderDxil(const D3D12DDIARG_CREATE_SHADER_0026 &description,ShaderStage stage,
    std::vector<std::uint8_t> &dxil)
{
    return shaderDxilImpl(description.pShaderCode,&description,stage,dxil);
}

HRESULT shaderDisassemblyText(const std::vector<std::uint8_t> &dxil,std::wstring &output)
{
    output.clear();
    const auto factory=assemblerFactory();
    if(!factory)return E_NOTIMPL;
    if(dxil.empty()||dxil.size()>maxShaderBytes)return E_INVALIDARG;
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
    std::unique_ptr<IDxcBlobUtf8,ReleaseCom<IDxcBlobUtf8>> utf8(utf8Raw);
    if(FAILED(status)||!utf8)return FAILED(status)?status:E_FAIL;
    const auto length=utf8->GetStringLength();
    if(!length||length>INT_MAX)return E_FAIL;
    const auto chars=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,utf8->GetStringPointer(),static_cast<int>(length),nullptr,0);
    if(!chars)
#if defined(_WIN32)
        return HRESULT_FROM_WIN32(GetLastError());
#else
        return E_INVALIDARG;
#endif
    output.resize(chars);
    if(MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,utf8->GetStringPointer(),static_cast<int>(length),output.data(),chars)!=chars)
#if defined(_WIN32)
        return HRESULT_FROM_WIN32(GetLastError());
#else
        return E_INVALIDARG;
#endif
    return S_OK;
}


static constexpr UINT libraryGraphNodes=1u<<29,libraryRecordScanValid=1u<<30,libraryRecordProjectionNeeded=1u<<31;
static bool shaderDoubleLibraryVariant(const std::vector<std::uint8_t> &,std::vector<std::uint8_t> &,UINT &);
HRESULT shaderLibraryDxil(const UINT *code,std::vector<std::uint8_t> &dxil,bool *recordProjectionNeeded,bool *workGraphNodes)
{
    const auto status=shaderDxilImpl(code,nullptr,ShaderStage::Compute,dxil);
    if(SUCCEEDED(status)){
        std::vector<std::uint8_t> variant;
        UINT flags=0;
        if(shaderDoubleLibraryVariant(dxil,variant,flags))dxil=std::move(variant);
        if(recordProjectionNeeded||workGraphNodes){
            if(!(flags&libraryRecordScanValid))return E_FAIL;
            if(recordProjectionNeeded)*recordProjectionNeeded=(flags&libraryRecordProjectionNeeded)!=0;
            if(workGraphNodes)*workGraphNodes=(flags&libraryGraphNodes)!=0;
        }
    }
    return status;
}

bool shaderLibraryLinkVariant(const std::vector<const std::vector<std::uint8_t> *> &libraries,
    LPCWSTR name,std::vector<std::uint8_t> &variant)
{
    variant.clear();
    if(!name||!*name||libraries.empty()||libraries.size()>UINT_MAX)return false;
    UINT minor=0;
    for(const auto *code:libraries){
        if(!code||code->size()<32||code->size()>maxShaderBytes)return false;
        const auto &dxil=*code;
        auto read=[&](std::size_t offset){std::uint32_t value;std::memcpy(&value,dxil.data()+offset,4);return value;};
        if(read(0)!=dxbcMagic||read(24)!=dxil.size()||read(28)>(dxil.size()-32)/4)return false;
        bool found=false;
        for(UINT i=0;i<read(28);++i){
            const auto offset=read(32+4*i);
            if(offset>dxil.size()-8||read(offset+4)>dxil.size()-offset-8)return false;
            if(read(offset)!=dxilMagic)continue;
            if(found||read(offset+4)<24)return false;
            const auto version=read(offset+8);
            if((version>>16)!=6||((version>>4)&15)!=6)return false;
            minor=std::max(minor,version&15);found=true;
        }
        if(!found)return false;
    }
    const auto profile=L"lib_6_"+std::to_wstring(minor);
    const auto factory=assemblerFactory();if(!factory)return false;
    IDxcUtils *utilsRaw=nullptr;auto status=factory(CLSID_DxcUtils,IID_PPV_ARGS(&utilsRaw));
    std::unique_ptr<IDxcUtils,ReleaseCom<IDxcUtils>> utils(utilsRaw);
    if(FAILED(status)||!utils)return false;
    IDxcLinker *linkerRaw=nullptr;status=factory(CLSID_DxcLinker,IID_PPV_ARGS(&linkerRaw));
    std::unique_ptr<IDxcLinker,ReleaseCom<IDxcLinker>> linker(linkerRaw);
    if(FAILED(status)||!linker)return false;
    std::vector<std::wstring> names;names.reserve(libraries.size());
    std::vector<LPCWSTR> registered;registered.reserve(libraries.size());
    std::vector<std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>>> inputs;
    inputs.reserve(libraries.size());
    for(const auto *code:libraries){
        IDxcBlobEncoding *inputRaw=nullptr;status=utils->CreateBlob(code->data(),static_cast<UINT>(code->size()),DXC_CP_ACP,&inputRaw);
        std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> input(inputRaw);
        if(FAILED(status)||!input)return false;
        names.push_back(L"asb"+std::to_wstring(names.size()));
        registered.push_back(names.back().c_str());
        status=linker->RegisterLibrary(registered.back(),input.get());
        if(FAILED(status))return false;
        inputs.push_back(std::move(input));
    }
    LPCWSTR arguments[]={L"-exports",name};
    IDxcOperationResult *resultRaw=nullptr;
    status=linker->Link(nullptr,profile.c_str(),registered.data(),static_cast<UINT>(registered.size()),arguments,
        static_cast<UINT>(std::size(arguments)),&resultRaw);
    std::unique_ptr<IDxcOperationResult,ReleaseCom<IDxcOperationResult>> result(resultRaw);
    if(FAILED(status)||!result||FAILED(result->GetStatus(&status))||FAILED(status))return false;
    IDxcBlob *blobRaw=nullptr;status=result->GetResult(&blobRaw);
    std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> blob(blobRaw);
    if(FAILED(status)||!blob||blob->GetBufferSize()<32||blob->GetBufferSize()>maxShaderBytes||!validateShaderContainer(factory,blob.get()))return false;
    const auto *data=static_cast<const std::uint8_t *>(blob->GetBufferPointer());
    variant.assign(data,data+blob->GetBufferSize());return true;
}
bool shaderLibraryExportVariant(const std::vector<std::uint8_t> &dxil,LPCWSTR name,std::vector<std::uint8_t> &variant)
{return shaderLibraryLinkVariant({&dxil},name,variant);}

enum class ModuleVariant { Query, DualSource, NativeLegalization, Atomic64, DoubleLibrary, RasterSamples, AttachmentOutputs, ComputeLod, CullDistance, GuardBand, MipMetadata, RasterInputPlan, RasterInput, HullInputCount, ViewInstance, StreamOutputMarker, StreamOutputInstance, FixedDepthBias, LineCoverage, WorkGraphRecords, ForcedTriangleCoverage, GeometryProjection, IntegerAttachment, DomainInputRows, MeshCullDistance, IngressProgram, GeneratedSource, LegacyRegisterLinkage, FramebufferLogic, PrimitiveIdLinkage, StreamOutputControlFlow, EarlyTypedUavStores, GeometryPatchInput, VertexInputs, TessellationPoints, Isoline };
static bool shaderModuleVariantImpl(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,UINT &flags,ModuleVariant mode,UINT samples=0,
    const std::vector<std::uint64_t> *samplers=nullptr,std::string_view semantic={},std::string_view clip={},
    std::vector<std::uint32_t> *order=nullptr,const std::vector<MipDescriptorRange> *mipRanges=nullptr,
    bool *hasMipFallback=nullptr,std::vector<RasterInputProjection> *rasterInputs=nullptr,
    std::vector<RasterInputInterpolation> *rasterInterpolation=nullptr,const std::vector<FeedbackStaticSampler> *feedbackSamplers=nullptr,bool *requiresView=nullptr,
    const ViewInstanceLocationWire *viewRouting=nullptr,UINT rasterStream=0,UINT linkage=0,std::string_view viewSemantic={},UINT *linkedIndices=nullptr,
    UINT fragmentIndices=0,std::string_view fragmentSemantic={},const StreamOutputWire *streamOutput=nullptr,bool *cacheable=nullptr,const std::vector<std::uint8_t> *composition=nullptr,const RasterSidecarPlan *sidecar=nullptr,bool *validated=nullptr,std::uint64_t scalarUavSlots=0)
{
    variant.clear();flags=0;
    if(validated)*validated=false;
    if(cacheable)*cacheable=false;
    if(hasMipFallback)*hasMipFallback=false;
    if(requiresView)*requiresView=true;
    if(linkedIndices)*linkedIndices=0;
    const auto rejected=[&](HRESULT status){
        if(deterministicShaderRejection(status)){
            if(cacheable)*cacheable=true;
            traceDdi("ShaderVariantRejected",static_cast<UINT>(mode),bytes,status);
        }
        return false;
    };
    const auto factory=assemblerFactory();
    if(!factory||!dxil||!bytes||bytes>maxShaderBytes)return false;
    IDxcUtils *utilsRaw=nullptr;IDxcCompiler *compilerRaw=nullptr;IDxcAssembler *assemblerRaw=nullptr;
    auto status=factory(CLSID_DxcUtils,IID_PPV_ARGS(&utilsRaw));
    std::unique_ptr<IDxcUtils,ReleaseCom<IDxcUtils>> utils(utilsRaw);
    if(FAILED(status)||!utils)return false;
    status=factory(CLSID_DxcCompiler,IID_PPV_ARGS(&compilerRaw));
    std::unique_ptr<IDxcCompiler,ReleaseCom<IDxcCompiler>> compiler(compilerRaw);
    if(FAILED(status)||!compiler)return false;
    status=factory(CLSID_DxcAssembler,IID_PPV_ARGS(&assemblerRaw));
    std::unique_ptr<IDxcAssembler,ReleaseCom<IDxcAssembler>> assembler(assemblerRaw);
    if(FAILED(status)||!assembler)return false;
    IDxcBlobEncoding *inputRaw=nullptr;
    status=utils->CreateBlob(dxil,bytes,DXC_CP_ACP,&inputRaw);
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> input(inputRaw);
    if(FAILED(status)||!input)return false;
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> text;
    status=disassembleShaderBlob(*compiler,*input,text);
    if(FAILED(status))return rejected(status);
    std::string_view disassembly(static_cast<const char *>(text->GetBufferPointer()),text->GetBufferSize());
    if(!disassembly.empty()&&disassembly.back()=='\0')disassembly.remove_suffix(1);
    if(hasMipFallback)*hasMipFallback=disassembly.find("@dx.op.textureLoad.")!=std::string_view::npos||
        disassembly.find("@dx.op.sampleLevel.")!=std::string_view::npos;
    if(requiresView)*requiresView=viewRouting||disassembly.find("@dx.op.viewID.i32")!=std::string_view::npos;
    std::string instrumented;
    std::uint32_t variantFlags=0;
    bool changed=false,inlineRecordHelpers=false;
    bool comparisonMipVariant=false;
    const bool legacyStreams=streamOutput&&stage==ShaderStage::Geometry&&
        (mode==ModuleVariant::LegacyRegisterLinkage||(mode==ModuleVariant::Query&&(samples&256u)));
    std::string linkedStreams;
    if(legacyStreams&&mode==ModuleVariant::Query){
        UINT layout=0;
        if(!projectLegacyRegisterLinkageModule(disassembly,stage,linkedStreams,layout)||layout)return false;
        disassembly=linkedStreams;
    }
    switch(mode){
    case ModuleVariant::IngressProgram:case ModuleVariant::GeneratedSource:return false;
    case ModuleVariant::LegacyRegisterLinkage:
        changed=projectLegacyRegisterLinkageModule(disassembly,stage,instrumented,variantFlags);
        if(changed&&stage==ShaderStage::Compute&&instrumented.empty()){
            flags=UINT_MAX;if(cacheable)*cacheable=true;return false;
        }
        break;
    case ModuleVariant::PrimitiveIdLinkage:
        changed=projectSystemLinkageModule(disassembly,samples&3u,semantic,instrumented,nullptr,nullptr,true,samples>>2)&&
            !instrumented.empty();break;
    case ModuleVariant::GeometryProjection:{
        if(!composition||composition->empty()||composition->size()>maxShaderBytes)return false;
        IDxcBlobEncoding *projectionRaw=nullptr;
        status=utils->CreateBlob(composition->data(),static_cast<UINT>(composition->size()),DXC_CP_ACP,&projectionRaw);
        std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> projection(projectionRaw);
        if(FAILED(status)||!projection)return false;
        IDxcBlobEncoding *projectionTextRaw=nullptr;status=compiler->Disassemble(projection.get(),&projectionTextRaw);
        std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> projectionText(projectionTextRaw);
        if(FAILED(status)||!projectionText||!projectionText->GetBufferPointer()||!projectionText->GetBufferSize()||
            projectionText->GetBufferSize()>64u*1024u*1024u)return false;
        std::string_view textView(static_cast<const char *>(projectionText->GetBufferPointer()),projectionText->GetBufferSize());
        if(!textView.empty()&&textView.back()=='\0')textView.remove_suffix(1);
        changed=composeGeometryProjectionModule(disassembly,textView,instrumented);break;
    }
    case ModuleVariant::Query:changed=instrumentQueryModule(disassembly,stage,instrumented,&variantFlags,(samples&1u)!=0,(samples&2u)==0,{},{},{},(samples&4u)!=0,(samples&8u)!=0,(samples&16u)!=0,streamOutput,(samples&32u)!=0,(samples&64u)!=0,(samples&128u)!=0);break;
    case ModuleVariant::RasterInputPlan:return rasterInputs&&rasterInterpolation&&
        rasterInputProjectionPlan(disassembly,*rasterInputs,*rasterInterpolation,samples==1,samples==2);
    case ModuleVariant::RasterInput:changed=rasterInputs&&(samples>=2?
        rebindRasterInputModule(disassembly,*rasterInputs,instrumented,samples==3):
        projectRasterInputModule(disassembly,*rasterInputs,instrumented,samples!=0));break;
    case ModuleVariant::FixedDepthBias:changed=projectFixedDepthBiasModule(disassembly,instrumented);break;
    case ModuleVariant::StreamOutputInstance:
        changed=samples?forwardStreamOutputInstanceModule(disassembly,instrumented):
            projectStreamOutputInstanceModule(disassembly,instrumented);
        if(changed&&instrumented.empty()){if(cacheable)*cacheable=true;return true;}
        break;
    case ModuleVariant::StreamOutputMarker:changed=markStreamOutputModule(disassembly,instrumented,variantFlags);break;
    case ModuleVariant::StreamOutputControlFlow:
        if(stage==ShaderStage::Geometry&&disassembly.find("@dx.op.emitStream")!=std::string_view::npos&&
            disassembly.find("br label %")!=std::string_view::npos){
            instrumented.assign(disassembly);changed=true;
        }
        break;
    case ModuleVariant::Isoline:
        changed=projectIsolineModule(disassembly,stage,samples,instrumented,variantFlags);
        if(changed&&stage==ShaderStage::Hull&&instrumented.empty()){
            flags=variantFlags;
            if(cacheable)*cacheable=true;
            return false;
        }
        break;
    case ModuleVariant::TessellationPoints:changed=projectTessellationPointsModule(disassembly,stage,samples&255u,samples>>8,instrumented);break;
    case ModuleVariant::HullInputCount:changed=projectHullInputCountModule(disassembly,samples,instrumented);break;
    case ModuleVariant::VertexInputs:
        changed=samples?projectVertexFetchModule(disassembly,samples,instrumented):pruneVertexInputModule(disassembly,instrumented,stage!=ShaderStage::Vertex);
        break;
    case ModuleVariant::GeometryPatchInput:changed=projectGeometryPatchInputModule(disassembly,samples,instrumented);break;
    case ModuleVariant::DomainInputRows:changed=projectDomainInputRowsModule(disassembly,instrumented);break;
    case ModuleVariant::GuardBand:changed=guardBandPositionModule(disassembly,instrumented);break;
    case ModuleVariant::DualSource:changed=pruneDualSourceModule(disassembly,instrumented);break;
    case ModuleVariant::Atomic64:{
        bool deviceLock=false;changed=legalizeAtomic64Module(disassembly,stage,instrumented,deviceLock);
        variantFlags=deviceLock?1u:0u;break;
    }
    case ModuleVariant::DoubleLibrary:{
        bool nodes=false,projection=false;
        if(inspectWorkGraphLibraryModule(disassembly,nodes,projection))
            flags=libraryRecordScanValid|(nodes?libraryGraphNodes:0)|(projection?libraryRecordProjectionNeeded:0);
        changed=legalizeDoubleArithmeticModule(disassembly,instrumented);
        variantFlags=flags|(changed?NativeDoubleArithmetic:0);
        break;
    }
    case ModuleVariant::WorkGraphRecords:{
        if(!legalizeWorkGraphSharingModule(disassembly,instrumented,inlineRecordHelpers))return false;
        changed=!instrumented.empty();
        variantFlags=libraryRecordScanValid;
        if(!changed)flags=variantFlags;
        break;
    }
    case ModuleVariant::NativeLegalization:{
        if(legalizeRawGatherModule(disassembly,instrumented))variantFlags|=NativeRawGather;
        std::string offsets;
        if(legalizeTextureOffsetsModule(variantFlags?std::string_view(instrumented):disassembly,offsets)){
            variantFlags|=NativeTextureOffsets;instrumented=std::move(offsets);
        }
        std::string components;
        if(scalarizeRawBufferModule(variantFlags?std::string_view(instrumented):disassembly,components)){
            variantFlags|=NativeRawComponents;instrumented=std::move(components);
        }
        std::string half;
        if(legalizeLegacyHalfModule(variantFlags?std::string_view(instrumented):disassembly,half)){
            variantFlags|=NativeLegacyHalf;instrumented=std::move(half);
        }
        std::string doubleArithmetic;
        if(legalizeDoubleArithmeticModule(variantFlags?std::string_view(instrumented):disassembly,doubleArithmetic)){
            variantFlags|=NativeDoubleArithmetic;instrumented=std::move(doubleArithmetic);
        }
        std::string preserved;
        bool preserveMultiply=false,preserveAdd=false;
        if(legalizePreservedArithmeticModule(variantFlags?std::string_view(instrumented):disassembly,preserved,preserveMultiply,preserveAdd)){
            if(preserveMultiply)variantFlags|=NativePreservedMultiply;
            if(preserveAdd)variantFlags|=NativePreservedAdd;
            instrumented=std::move(preserved);
        }
        std::string divisionMad;
        if(legalizePreservedDivisionMadModule(variantFlags?std::string_view(instrumented):disassembly,divisionMad)){
            variantFlags|=NativePreservedDivisionMad;instrumented=std::move(divisionMad);
        }
        std::string transcendental;
        bool normalRequired=false;
        const auto specialValues=legalizeTranscendentalSpecialValuesModule(
            variantFlags?std::string_view(instrumented):disassembly,transcendental,normalRequired);
        if(normalRequired){
            flags|=NativeNormalClassification;
            if(!specialValues)return false;
            variantFlags|=NativeNormalClassification;
        }
        if(specialValues){
            variantFlags|=NativeTranscendentalSpecialValues;instrumented=std::move(transcendental);
        }
        std::string derivatives;
        if(stage==ShaderStage::Fragment&&hoistInputDerivativeModule(variantFlags?std::string_view(instrumented):disassembly,derivatives)){
            variantFlags|=NativeInputDerivative;instrumented=std::move(derivatives);
        }
        std::string integerIntrinsics;
        if(legalizeIntegerIntrinsicsModule(variantFlags?std::string_view(instrumented):disassembly,integerIntrinsics)){
            variantFlags|=NativeIntegerIntrinsics;instrumented=std::move(integerIntrinsics);
        }
        std::string division;
        if(legalizeIntegerDivisionModule(variantFlags?std::string_view(instrumented):disassembly,division)){
            variantFlags|=NativeIntegerDivision;instrumented=std::move(division);
        }
        std::string singleView;
        if(specializeViewIdModule(variantFlags?std::string_view(instrumented):disassembly,stage,0,singleView)){
            variantFlags|=NativeSingleView;instrumented=std::move(singleView);
        }
        std::string emptyWave;
        if(stage==ShaderStage::Fragment&&legalizeEmptyWaveReadFirstModule(variantFlags?std::string_view(instrumented):disassembly,emptyWave)){
            variantFlags|=NativeEmptyWaveRead;instrumented=std::move(emptyWave);
        }
        std::string sampleHelper;
        if(stage==ShaderStage::Fragment&&legalizeSampleHelperModule(variantFlags?std::string_view(instrumented):disassembly,sampleHelper)){
            variantFlags|=NativeSampleHelper;instrumented=std::move(sampleHelper);
        }
        std::string meshRows;
        bool meshRowsRequired=false;
        if(stage==ShaderStage::Mesh){
            const auto lowered=projectMeshOutputRowsModule(variantFlags?std::string_view(instrumented):disassembly,meshRows,meshRowsRequired);
            if(meshRowsRequired){
                flags|=NativeMeshOutputRows;
                if(!lowered)return false;
                variantFlags|=NativeMeshOutputRows;instrumented=std::move(meshRows);
            }
        }
        if(stage==ShaderStage::Fragment){
            std::string earlyDepth;
            bool required=false;
            const auto pruned=pruneEarlyDepthOutputModule(variantFlags?std::string_view(instrumented):disassembly,earlyDepth,required);
            if(required){
                flags|=NativeEarlyDepthOutputs;
                if(!pruned)return false;
                variantFlags|=NativeEarlyDepthOutputs;instrumented=std::move(earlyDepth);
            }
        }
        std::string rov;
        if(stage==ShaderStage::Fragment&&legalizeLegacyRovLoopModule(variantFlags?std::string_view(instrumented):disassembly,rov)){
            variantFlags|=NativeRovLoop;instrumented=std::move(rov);
        }
        if(stage==ShaderStage::Fragment){
            std::string discarded;
            bool required=false;
            const auto legalized=legalizeDiscardedUavModule(variantFlags?std::string_view(instrumented):disassembly,discarded,required);
            if(required){
                flags|=NativeDiscardedUav;
                if(!legalized)return false;
                variantFlags|=NativeDiscardedUav;instrumented=std::move(discarded);
            }
        }
        if(stage==ShaderStage::Geometry){
            std::string limited;
            if(limitGeometryEmissionsModule(variantFlags?std::string_view(instrumented):disassembly,limited)){
                variantFlags|=NativeGeometryEmissionLimit;instrumented=std::move(limited);
            }
        }
        changed=variantFlags!=0;break;
    }
    case ModuleVariant::LineCoverage:{
        const auto coverage=static_cast<LineCoverageMode>(samples&7u);
        const bool logical=coverage==LineCoverageMode::LogicalColor||coverage==LineCoverageMode::LogicalOutputless;
        std::string samplePattern;
        if(logical){
            bool sampleFrequency=false;
            if(!projectForcedTriangleCoverageModule(disassembly,{},false,0,false,(samples&8u)!=0,false,
                samplePattern,sampleFrequency,(samples>>10)&63u))return false;
        }
        changed=projectLineCoverageModule(samplePattern.empty()?disassembly:std::string_view(samplePattern),semantic,
            logical||coverage==LineCoverageMode::NativeOutputless||coverage==LineCoverageMode::NativeBroadcastColor,
            coverage==LineCoverageMode::Native||coverage==LineCoverageMode::LogicalColor||coverage==LineCoverageMode::NativeBroadcastColor,
            coverage==LineCoverageMode::Aliased,instrumented);break;
    }
    case ModuleVariant::ForcedTriangleCoverage:{
        bool sampleFrequency=false;
        changed=projectForcedTriangleCoverageModule(disassembly,semantic,(samples&1u)!=0,(samples>>6)&15u,(samples&2u)!=0,
            (samples&4u)!=0,(samples&8u)!=0,instrumented,sampleFrequency,(samples>>10)&63u,(samples&16u)!=0,(samples&32u)!=0,
            (samples&0x80000000u)!=0,(samples&0x40000000u)!=0,(samples&0x20000000u)!=0,(samples&0x10000000u)!=0,sidecar);
        if(changed&&instrumented.empty())return true;
        variantFlags=sampleFrequency?1u:0u;break;
    }
    case ModuleVariant::RasterSamples:changed=specializeRasterSampleCountModule(disassembly,samples,instrumented);break;
    case ModuleVariant::EarlyTypedUavStores:changed=projectEarlyTypedUavStoresModule(disassembly,scalarUavSlots,instrumented);break;
    case ModuleVariant::AttachmentOutputs:changed=stage!=ShaderStage::Fragment?
        pruneStageOutputModule(disassembly,stage,instrumented,samples):
        pruneAttachmentOutputModule(disassembly,samples,instrumented,variantFlags);break;
    case ModuleVariant::IntegerAttachment:changed=projectOutputComponentModule(disassembly,samples,semantic,instrumented);break;
    case ModuleVariant::FramebufferLogic:changed=projectFramebufferLogicModule(disassembly,samples,semantic,instrumented);break;
    case ModuleVariant::ComputeLod:changed=samplers&&legalizeComputeLodModule(disassembly,*samplers,instrumented);break;
    case ModuleVariant::MipMetadata:{
        std::string gathers,offsets;
        const bool rawGather=legalizeRawGatherModule(disassembly,gathers);
        const auto source=rawGather?std::string_view(gathers):disassembly;
        const bool textureOffsets=legalizeTextureOffsetsModule(source,offsets);
        changed=mipRanges&&samplers&&prepareMipMetadata(textureOffsets?std::string_view(offsets):source,*mipRanges,*samplers,feedbackSamplers,samples,instrumented,comparisonMipVariant);
        if(!changed&&(rawGather||textureOffsets)){instrumented=textureOffsets?std::move(offsets):std::move(gathers);changed=true;}
        break;
    }
    case ModuleVariant::MeshCullDistance:
        changed=projectMeshCullDistanceModule(disassembly,stage,semantic,instrumented);break;
    case ModuleVariant::CullDistance:{
        changed=projectCullDistanceModule(disassembly,stage,semantic,clip,instrumented,samples);
        if(changed&&order&&!shaderSignatureOrder(disassembly,true,*order))return false;
        if(changed&&samples){
            std::string linked;
            if(!projectSystemLinkageModule(instrumented,samples,std::string(semantic)+"_ROUTING",linked))return false;
            if(!linked.empty())instrumented=std::move(linked);
        }
        break;
    }
    case ModuleVariant::ViewInstance:{
        changed=specializeViewIdModule(disassembly,stage,samples,instrumented);
        if(linkage){
            if(!changed&&disassembly.find("@dx.op.viewID.i32")!=std::string_view::npos)return false;
            std::string linked;
            if(order&&linkage==1&&!shaderSignatureOrder(disassembly,false,*order)){
                order->clear();if(requiresView)*requiresView=true;return false;
            }
            if(!projectSystemLinkageModule(changed?std::string_view(instrumented):disassembly,linkage,viewSemantic,linked,linkedIndices,
                linkage==2?order:nullptr)){
                if(requiresView)*requiresView=true;
                return false;
            }
            if(!linked.empty()){instrumented=std::move(linked);changed=true;if(requiresView)*requiresView=true;}
        }
        if(viewRouting){
            if(!changed&&disassembly.find("@dx.op.viewID.i32")!=std::string_view::npos)return false;
            std::string routed;
            if(!projectViewRoutingModule(changed?std::string_view(instrumented):disassembly,stage,*viewRouting,rasterStream,fragmentIndices,fragmentSemantic,streamOutput,routed))return false;
            instrumented=std::move(routed);changed=true;
        }
        break;
    }
    }
    if(!changed){if(cacheable)*cacheable=true;return false;}
    if(legacyStreams){
        std::string projected;
        const auto stream=streamOutput->rasterizedStream==UINT32_MAX?streamOutput->entry(0).stream:streamOutput->rasterizedStream;
        const auto rows=mode==ModuleVariant::Query&&streamOutput->rasterizedStream==UINT32_MAX?1u:0u;
        if(!pruneStageOutputModule(instrumented,stage,projected,rows,stream))return false;
        instrumented=std::move(projected);
    }
    const bool legacyModule=disassembly.find("!\"dxbc2dxil ")!=std::string_view::npos||
        (mode==ModuleVariant::MipMetadata&&stage==ShaderStage::Compute&&disassembly.find("target triple =")==std::string_view::npos);
    if(mode==ModuleVariant::LegacyRegisterLinkage||legacyStreams||legacyModule){
        if(disassembly.find("target triple =")==std::string_view::npos)
            instrumented.insert(0,"target triple = \"dxil-ms-dx\"\n");
        if(disassembly.find("target datalayout =")==std::string_view::npos)
            instrumented.insert(0,"target datalayout = \"e-m:e-p:32:32-i1:32-i8:32-i16:32-i32:32-i64:64-f16:32-f32:32-f64:64-n8:16:32:64\"\n");
    }
    if(instrumented.size()>UINT32_MAX)return false;
    IDxcBlobEncoding *moduleRaw=nullptr;
    status=utils->CreateBlob(instrumented.data(),static_cast<UINT>(instrumented.size()),DXC_CP_UTF8,&moduleRaw);
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> module(moduleRaw);
    if(FAILED(status)||!module)return false;
    std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> optimized;
    const bool multisampleVariant=mode==ModuleVariant::MipMetadata&&mipRanges&&
        std::any_of(mipRanges->begin(),mipRanges->end(),[](const auto &range){return range.multisample;})&&
        (disassembly.find("@dx.op.textureStoreSample.")!=std::string_view::npos||
            disassembly.find("RWTexture2DMS")!=std::string_view::npos);
    const bool sparseVariant=mode==ModuleVariant::MipMetadata&&mipRanges&&
        disassembly.find("@dx.op.checkAccessFullyMapped")!=std::string_view::npos&&
        std::any_of(mipRanges->begin(),mipRanges->end(),[](const auto &range){return range.sparse;});
    const bool comparisonVariant=mode==ModuleVariant::MipMetadata&&comparisonMipVariant;
    const bool integerRegisterVariant=mode==ModuleVariant::IntegerAttachment&&
        instrumented.find("%asb.integer.output.")!=std::string::npos;
    const bool legacyMetadataVariant=mode==ModuleVariant::LegacyRegisterLinkage||mode==ModuleVariant::FramebufferLogic||mode==ModuleVariant::PrimitiveIdLinkage||
        (mode==ModuleVariant::GeometryPatchInput&&samples)||mode==ModuleVariant::VertexInputs||
        (mode==ModuleVariant::AttachmentOutputs&&stage!=ShaderStage::Fragment&&samples)||
        (mode==ModuleVariant::MipMetadata&&legacyModule);
    const bool capturedQueryVariant=mode==ModuleVariant::Query&&((stage==ShaderStage::Mesh&&(variantFlags&QueryVariantMeshCapture))||
        (stage==ShaderStage::Domain&&streamOutput)||(stage==ShaderStage::Geometry&&(streamOutput||(variantFlags&QueryVariantGeometryPositionMask))));
    const bool rovLoop=mode==ModuleVariant::NativeLegalization&&(variantFlags&NativeRovLoop);
    const bool discardedUav=mode==ModuleVariant::NativeLegalization&&(variantFlags&NativeDiscardedUav);
    const bool meshOutputRows=mode==ModuleVariant::NativeLegalization&&(variantFlags&NativeMeshOutputRows);
    const bool geometryEmissionLimit=mode==ModuleVariant::NativeLegalization&&(variantFlags&NativeGeometryEmissionLimit);
    const bool atomicLibrary=mode==ModuleVariant::Atomic64&&samples!=0;
    const bool earlyTypedStores=mode==ModuleVariant::EarlyTypedUavStores;
    const bool aliasedLine=mode==ModuleVariant::LineCoverage&&(samples&7u)==static_cast<UINT>(LineCoverageMode::Aliased);
    if(mode==ModuleVariant::GeometryProjection||mode==ModuleVariant::MeshCullDistance||mode==ModuleVariant::Atomic64||mode==ModuleVariant::DoubleLibrary||mode==ModuleVariant::WorkGraphRecords||mode==ModuleVariant::RasterInput||mode==ModuleVariant::Isoline||mode==ModuleVariant::TessellationPoints||mode==ModuleVariant::HullInputCount||mode==ModuleVariant::DomainInputRows||mode==ModuleVariant::StreamOutputMarker||mode==ModuleVariant::StreamOutputControlFlow||mode==ModuleVariant::StreamOutputInstance||mode==ModuleVariant::FixedDepthBias||mode==ModuleVariant::LineCoverage||mode==ModuleVariant::ForcedTriangleCoverage||(mode==ModuleVariant::ViewInstance&&(viewRouting||linkage))||
        discardedUav||rovLoop||meshOutputRows||geometryEmissionLimit||sparseVariant||comparisonVariant||legacyMetadataVariant||integerRegisterVariant||earlyTypedStores||capturedQueryVariant||multisampleVariant||(mode==ModuleVariant::MipMetadata&&feedbackSamplers&&disassembly.find("@dx.op.writeSamplerFeedback")!=std::string_view::npos)){
        IDxcOptimizer *optimizerRaw=nullptr;status=factory(CLSID_DxcOptimizer,IID_PPV_ARGS(&optimizerRaw));
        std::unique_ptr<IDxcOptimizer,ReleaseCom<IDxcOptimizer>> optimizer(optimizerRaw);
        if(FAILED(status)||!optimizer)return false;
        LPCWSTR passes[]={L"-viewid-state",L"-hlsl-dxilemit"};
        IDxcBlob *optimizedRaw=nullptr;
        const auto start=(mode==ModuleVariant::DoubleLibrary||mode==ModuleVariant::WorkGraphRecords)?1u:0u;
        LPCWSTR atomicPasses[]={L"-always-inline",L"-globaldce",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilemit"};
        LPCWSTR recordPasses[]={L"-always-inline",L"-hlsl-dxilemit"};
        LPCWSTR atomicLibraryPasses[]={L"-always-inline",L"-strip-dead-prototypes",L"-hlsl-dxilemit"};
        LPCWSTR controlPointPasses[]={L"-dce",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilemit"};
        LPCWSTR metadataPasses[]={L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        LPCWSTR interfacePasses[]={L"-always-inline",L"-globaldce",L"-globalopt",L"-mem2reg",L"-simplifycfg",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        LPCWSTR rovPasses[]={L"-loop-rotate",L"-instcombine",L"-simplifycfg",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        LPCWSTR discardPasses[]={L"-loop-rotate",L"-instcombine",L"-always-inline",L"-mem2reg",L"-simplifycfg",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        LPCWSTR meshOutputPasses[]={L"-always-inline",L"-globaldce",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        LPCWSTR meshCullPasses[]={L"-mem2reg",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        LPCWSTR streamOutputPasses[]={L"-loop-rotate",L"-loop-unroll",L"-simplifycfg",L"-strip-dead-prototypes",L"-viewid-state",L"-hlsl-dxilfinalize",L"-hlsl-dxilemit"};
        status=mode==ModuleVariant::LegacyRegisterLinkage&&variantFlags?
            optimizer->RunOptimizer(module.get(),interfacePasses,static_cast<UINT>(std::size(interfacePasses)),&optimizedRaw,nullptr):
            ((mode==ModuleVariant::TessellationPoints&&stage==ShaderStage::Domain&&(samples>>8))||
                (mode==ModuleVariant::AttachmentOutputs&&stage==ShaderStage::Hull))?
            optimizer->RunOptimizer(module.get(),controlPointPasses,static_cast<UINT>(std::size(controlPointPasses)),&optimizedRaw,nullptr):
            mode==ModuleVariant::MeshCullDistance?optimizer->RunOptimizer(module.get(),meshCullPasses,static_cast<UINT>(std::size(meshCullPasses)),&optimizedRaw,nullptr):
            mode==ModuleVariant::StreamOutputControlFlow?optimizer->RunOptimizer(module.get(),streamOutputPasses,static_cast<UINT>(std::size(streamOutputPasses)),&optimizedRaw,nullptr):
            meshOutputRows?optimizer->RunOptimizer(module.get(),meshOutputPasses,static_cast<UINT>(std::size(meshOutputPasses)),&optimizedRaw,nullptr):
            geometryEmissionLimit?optimizer->RunOptimizer(module.get(),interfacePasses,static_cast<UINT>(std::size(interfacePasses)),&optimizedRaw,nullptr):
            discardedUav?optimizer->RunOptimizer(module.get(),discardPasses+(rovLoop?0u:2u),static_cast<UINT>(std::size(discardPasses))-(rovLoop?0u:2u),&optimizedRaw,nullptr):
            rovLoop?optimizer->RunOptimizer(module.get(),rovPasses,static_cast<UINT>(std::size(rovPasses)),&optimizedRaw,nullptr):
            (sparseVariant||comparisonVariant||legacyMetadataVariant||integerRegisterVariant||earlyTypedStores||aliasedLine||capturedQueryVariant||mode==ModuleVariant::DomainInputRows||mode==ModuleVariant::ForcedTriangleCoverage)?
            optimizer->RunOptimizer(module.get(),metadataPasses,static_cast<UINT>(std::size(metadataPasses)),&optimizedRaw,nullptr):
            atomicLibrary?optimizer->RunOptimizer(module.get(),atomicLibraryPasses,static_cast<UINT>(std::size(atomicLibraryPasses)),&optimizedRaw,nullptr):
            (mode==ModuleVariant::Atomic64||mode==ModuleVariant::GeometryProjection)?optimizer->RunOptimizer(module.get(),atomicPasses,static_cast<UINT>(std::size(atomicPasses)),&optimizedRaw,nullptr):
            mode==ModuleVariant::WorkGraphRecords&&inlineRecordHelpers?optimizer->RunOptimizer(module.get(),recordPasses,static_cast<UINT>(std::size(recordPasses)),&optimizedRaw,nullptr):
            optimizer->RunOptimizer(module.get(),passes+start,static_cast<UINT>(std::size(passes))-start,&optimizedRaw,nullptr);
        optimized.reset(optimizedRaw);
        if(FAILED(status))return rejected(status);
        if(!optimized||!optimized->GetBufferSize())return false;
    }
    IDxcOperationResult *resultRaw=nullptr;status=assembler->AssembleToContainer(optimized?optimized.get():module.get(),&resultRaw);
    std::unique_ptr<IDxcOperationResult,ReleaseCom<IDxcOperationResult>> result(resultRaw);
    if(FAILED(status))return rejected(status);
    if(!result||FAILED(result->GetStatus(&status)))return false;
    if(status==E_FAIL){
        if(cacheable)*cacheable=true;
        traceDdi("ShaderVariantRejected",static_cast<UINT>(mode),bytes,status);
        return false;
    }
    if(FAILED(status))return rejected(status);
    IDxcBlob *containerRaw=nullptr;status=result->GetResult(&containerRaw);
    std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> container(containerRaw);
    if(FAILED(status)||!container||container->GetBufferSize()<32||container->GetBufferSize()>maxShaderBytes)return false;
    if(earlyTypedStores||capturedQueryVariant||mode==ModuleVariant::LegacyRegisterLinkage||mode==ModuleVariant::FramebufferLogic||mode==ModuleVariant::PrimitiveIdLinkage||mode==ModuleVariant::MeshCullDistance||mode==ModuleVariant::GeometryProjection||mode==ModuleVariant::NativeLegalization||mode==ModuleVariant::Atomic64||mode==ModuleVariant::DoubleLibrary||mode==ModuleVariant::WorkGraphRecords||mode==ModuleVariant::RasterSamples||mode==ModuleVariant::AttachmentOutputs||mode==ModuleVariant::IntegerAttachment||mode==ModuleVariant::ComputeLod||mode==ModuleVariant::CullDistance||mode==ModuleVariant::GuardBand||mode==ModuleVariant::MipMetadata||mode==ModuleVariant::RasterInput||mode==ModuleVariant::Isoline||mode==ModuleVariant::TessellationPoints||mode==ModuleVariant::HullInputCount||mode==ModuleVariant::DomainInputRows||mode==ModuleVariant::ViewInstance||mode==ModuleVariant::StreamOutputMarker||mode==ModuleVariant::StreamOutputControlFlow||mode==ModuleVariant::StreamOutputInstance||mode==ModuleVariant::FixedDepthBias||mode==ModuleVariant::LineCoverage||mode==ModuleVariant::ForcedTriangleCoverage||mode==ModuleVariant::GeometryPatchInput||mode==ModuleVariant::VertexInputs){
        // The SDK's original validator checks SSA, DXIL resource operations
        // and shader metadata after component legalization. Never send a
        // rejected alternate to the Metal converter.
        HRESULT rejection=S_OK;
        if(!validateShaderContainer(factory,container.get(),&rejection))return rejected(rejection);
        if(validated)*validated=true;
    }
    const auto *data=static_cast<const std::uint8_t *>(container->GetBufferPointer());
    std::uint32_t magic=0,size=0;std::memcpy(&magic,data,4);std::memcpy(&size,data+24,4);
    if(magic!=dxbcMagic||size!=container->GetBufferSize())return false;
    variant.assign(data,data+size);flags=variantFlags;if(cacheable)*cacheable=true;return true;
}
RuntimeShaderCacheScope::RuntimeShaderCacheScope(Device *owner,D3D12DDI_HRTPIPELINESTATE handle)
    :previous(runtimeShaderCache)
{
    runtimeShaderCache=nullptr;
    if(!owner||!handle.handle)return;
    std::lock_guard<std::mutex> lock(owner->shaderCacheMutex);
    if(!owner->shaderCacheEnabled||!owner->shaderCacheCallbacks.pfnShaderCacheGetValueCb||
        !owner->shaderCacheCallbacks.pfnShaderCacheStoreValueCb)return;
    device=owner->runtime;pipeline=handle;callbacks=owner->shaderCacheCallbacks;
    runtimeShaderCache=this;
}

RuntimeShaderCacheScope::~RuntimeShaderCacheScope()
{
    runtimeShaderCache=previous;
}

namespace {
using RuntimeShaderKey=std::array<std::uint8_t,32>;
bool runtimeShaderDigest(std::initializer_list<std::pair<const void *,std::size_t>> parts,RuntimeShaderKey &key)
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
bool runtimeShaderKey(std::string_view source,RuntimeShaderKey &key)
{
    static constexpr char buildIdentity[]=ASB_SHADER_CACHE_IDENTITY;
    return runtimeShaderDigest({{buildIdentity,sizeof(buildIdentity)-1},{source.data(),source.size()}},key);
}
bool legacyConverterIdentity(RuntimeShaderKey &key)
{
#if defined(_WIN32)
    struct Identity {RuntimeShaderKey key{};bool valid=false;};
    static const auto identity=[]{
        Identity result;
        if(!converterFactory())return result;
        const auto module=GetModuleHandleW(L"dxilconv.dll");
        if(!module)return result;
        std::wstring path(32768,L'\0');
        const auto length=GetModuleFileNameW(module,path.data(),static_cast<DWORD>(path.size()));
        if(!length||length>=path.size())return result;
        path.resize(length);
        const auto file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
            FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
        if(file==INVALID_HANDLE_VALUE)return result;
        LARGE_INTEGER size{};DWORD read=0;
        try{
            if(GetFileSizeEx(file,&size)&&size.QuadPart>0&&size.QuadPart<=ULONG_MAX){
                std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
                if(ReadFile(file,bytes.data(),static_cast<DWORD>(bytes.size()),&read,nullptr)&&read==bytes.size())
                    result.valid=runtimeShaderDigest({{bytes.data(),bytes.size()}},result.key);
            }
        }catch(const std::bad_alloc &){}
        CloseHandle(file);
        return result;
    }();
    if(!identity.valid)return false;
    key=identity.key;return true;
#else
    (void)key;
    return false;
#endif
}
struct RuntimeShaderValue {
    UINT version=4,flags=0,resultBits=0,bytes=0;
};
struct ShaderViewResult {
    bool required=true;
    UINT indices=0;
    std::vector<std::uint32_t> order;
};
struct RuntimeShaderViewValue {
    UINT required,indices,orderCount;
};
std::uint32_t readWord(const std::uint8_t *);
bool validCachedShaderContainer(const std::uint8_t *data,UINT bytes)
{
    if(!data||bytes<32||bytes>maxShaderBytes)return false;
    if(readWord(data)!=dxbcMagic||readWord(data+24)!=bytes)return false;
    const auto count=readWord(data+28);
    if(count>(bytes-32)/4)return false;
    bool dxil=false;
    for(UINT i=0;i<count;++i){
        const auto offset=readWord(data+32+4*i);
        if(offset<32+4*count||offset>bytes-8||readWord(data+offset+4)>bytes-offset-8)return false;
        dxil|=readWord(data+offset)==dxilMagic;
    }
    return dxil;
}
bool validateCachedShader(const std::uint8_t *data,UINT bytes)
{
    if(!validCachedShaderContainer(data,bytes))return false;
    const auto factory=assemblerFactory();if(!factory)return false;
    IDxcUtils *utilsRaw=nullptr;auto status=factory(CLSID_DxcUtils,IID_PPV_ARGS(&utilsRaw));
    std::unique_ptr<IDxcUtils,ReleaseCom<IDxcUtils>> utils(utilsRaw);
    if(FAILED(status)||!utils)return false;
    IDxcBlobEncoding *blobRaw=nullptr;
    status=utils->CreateBlob(data,bytes,DXC_CP_ACP,&blobRaw);
    std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> blob(blobRaw);
    return SUCCEEDED(status)&&blob&&validateShaderContainer(factory,blob.get());
}
bool runtimeShaderValueDigest(const RuntimeShaderKey &key,const RuntimeShaderValue &header,const void *data,std::size_t bytes,RuntimeShaderKey &digest)
{
    return runtimeShaderDigest({{key.data(),key.size()},{&header,sizeof(header)},{data,bytes}},digest);
}

D3D12DDI_SHADERCACHE_HASH runtimeShaderHash(const RuntimeShaderKey &key)
{
    D3D12DDI_SHADERCACHE_HASH hash{};
    std::memcpy(hash.Hash,key.data(),sizeof(hash.Hash));
    return hash;
}

#if defined(_WIN32)
std::wstring shaderCacheDirectory()
{
    static const auto directory=[]{
        const auto length=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
        if(!length)return std::wstring{};
        std::wstring path(length,L'\0');
        const auto used=GetEnvironmentVariableW(L"LOCALAPPDATA",path.data(),length);
        if(!used||used>=length)return std::wstring{};
        path.resize(used);
        for(const auto *component:{L"\\AppSandbox",L"\\MetalGpu",L"\\ShaderCache"}){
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

std::wstring shaderCacheFile(const RuntimeShaderKey &key)
{
    auto path=shaderCacheDirectory();
    if(path.empty())return {};
    static constexpr wchar_t hex[]=L"0123456789abcdef";
    path+=L'\\';
    for(auto byte:key){path+=hex[byte>>4];path+=hex[byte&15];}
    path+=L".shader";
    return path;
}
void pruneShaderCache(std::uint64_t storedBytes)
{
    constexpr std::uint64_t budget=UINT64_C(4)*1024*1024*1024;
    constexpr auto interval=budget/16;
    static std::atomic<std::uint64_t> written{0};
    const auto previous=written.fetch_add(storedBytes,std::memory_order_relaxed);
    if(previous&&previous/interval==(previous+storedBytes)/interval)return;
    const auto directory=shaderCacheDirectory();
    if(directory.empty())return;
    WIN32_FIND_DATAW data{};
    const auto search=FindFirstFileExW((directory+L"\\*.shader").c_str(),FindExInfoBasic,&data,
        FindExSearchNameMatch,nullptr,FIND_FIRST_EX_LARGE_FETCH);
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
    if(total<=budget)return;
    std::sort(records.begin(),records.end(),[](const auto &a,const auto &b){return a.time<b.time;});
    for(const auto &record:records){
        if(total<=budget)break;
        if(DeleteFileW((directory+L"\\"+record.name).c_str()))total-=record.bytes;
    }
}

#endif

bool readShaderCache(const RuntimeShaderCacheScope *scope,const RuntimeShaderKey &key,std::vector<std::uint8_t> &value)
{
    constexpr auto limit=sizeof(RuntimeShaderValue)+sizeof(RuntimeShaderKey)+sizeof(RuntimeShaderViewValue)+std::size_t(maxShaderBytes)*2;
    if(scope){
        const auto hash=runtimeShaderHash(key);
        SIZE_T bytes=0;
        auto status=scope->callbacks.pfnShaderCacheGetValueCb(scope->device,scope->pipeline,&hash,
            key.data(),key.size(),nullptr,&bytes);
        if(status!=S_OK||bytes<sizeof(RuntimeShaderValue)||bytes>limit)return false;
        value.resize(bytes);
        status=scope->callbacks.pfnShaderCacheGetValueCb(scope->device,scope->pipeline,&hash,
            key.data(),key.size(),value.data(),&bytes);
        return status==S_OK&&bytes==value.size();
    }
#if defined(_WIN32)
    const auto path=shaderCacheFile(key);
    if(path.empty())return false;
    const auto handle=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
    if(handle==INVALID_HANDLE_VALUE)return false;
    LARGE_INTEGER size{};DWORD read=0;BY_HANDLE_FILE_INFORMATION info{};
    bool ok=GetFileInformationByHandle(handle,&info)&&!(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))&&
        GetFileSizeEx(handle,&size)&&size.QuadPart>=static_cast<LONGLONG>(sizeof(RuntimeShaderValue))&&size.QuadPart<=static_cast<LONGLONG>(limit);
    try{
        if(ok){value.resize(static_cast<std::size_t>(size.QuadPart));
            ok=ReadFile(handle,value.data(),static_cast<DWORD>(value.size()),&read,nullptr)&&read==value.size();}
    }catch(...){CloseHandle(handle);throw;}
    CloseHandle(handle);
    return ok;
#else
    return false;
#endif
}

HRESULT writeShaderCache(const RuntimeShaderCacheScope *scope,const RuntimeShaderKey &key,const std::vector<std::uint8_t> &value)
{
    if(scope){
        const auto hash=runtimeShaderHash(key);
        return scope->callbacks.pfnShaderCacheStoreValueCb(scope->device,scope->pipeline,&hash,
            key.data(),key.size(),value.data(),value.size());
    }
#if defined(_WIN32)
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
#else
    return E_NOTIMPL;
#endif
}

void storeRuntimeShader(const RuntimeShaderCacheScope *,const RuntimeShaderKey &,ModuleVariant,
    const std::vector<std::uint8_t> &,UINT,bool,bool,bool,const ShaderViewResult *);

bool loadRuntimeShader(const RuntimeShaderCacheScope *scope,const RuntimeShaderKey &key,
    ModuleVariant mode,std::vector<std::uint8_t> &variant,UINT &flags,bool &mipFallback,bool &changed,ShaderViewResult *view)
{
    try{
        std::vector<std::uint8_t> value;
        if(!readShaderCache(scope,key,value))return false;
        const auto bytes=value.size();
        RuntimeShaderValue header{};
        std::memcpy(&header,value.data(),sizeof(header));
        if(header.version<1||header.version>5||header.resultBits>(header.version>=4?3u:1u)||
            (header.version==1&&!header.bytes))return false;
        const auto prefix=sizeof(header)+(header.version>=3?sizeof(RuntimeShaderKey):0u);
        if(bytes<prefix||header.bytes>bytes-prefix||header.bytes>maxShaderBytes)return false;
        if((header.version==5)!=(view!=nullptr)||(!view&&header.bytes!=bytes-prefix))return false;
        const auto *payload=value.data()+prefix;
        if(header.bytes&&!validCachedShaderContainer(payload,header.bytes))return false;
        if(header.version>=3){
            RuntimeShaderKey digest{};
            if(!runtimeShaderValueDigest(key,header,payload,bytes-prefix,digest)||
                std::memcmp(value.data()+sizeof(header),digest.data(),digest.size()))return false;
        }else if(header.bytes&&!validateCachedShader(payload,header.bytes))return false;
        ShaderViewResult decoded;
        if(view){
            const auto extra=bytes-prefix-header.bytes;
            RuntimeShaderViewValue auxiliary{};
            if(extra<sizeof(auxiliary))return false;
            std::memcpy(&auxiliary,payload+header.bytes,sizeof(auxiliary));
            if(auxiliary.required>1||auxiliary.indices>3||auxiliary.orderCount>(extra-sizeof(auxiliary))/sizeof(UINT)||
                extra!=sizeof(auxiliary)+std::size_t(auxiliary.orderCount)*sizeof(UINT))return false;
            decoded.required=auxiliary.required!=0;decoded.indices=auxiliary.indices;
            decoded.order.resize(auxiliary.orderCount);
            if(auxiliary.orderCount)std::memcpy(decoded.order.data(),payload+header.bytes+sizeof(auxiliary),decoded.order.size()*sizeof(UINT));
        }
        const bool result=header.version>=4?bool(header.resultBits&2u):header.bytes!=0;
        if((header.bytes&&!result)||(result&&!header.bytes&&mode!=ModuleVariant::StreamOutputInstance))return false;
        variant.assign(payload,payload+header.bytes);flags=header.flags;mipFallback=(header.resultBits&1u)!=0;
        changed=result;if(view)*view=std::move(decoded);
        traceDdi(scope?"ShaderRuntimeCacheLoad":"ShaderDiskCacheLoad",static_cast<UINT>(mode),header.bytes,S_OK);
        if(header.version<4)storeRuntimeShader(scope,key,mode,variant,flags,mipFallback,changed,true,nullptr);
        return true;
    }catch(const std::bad_alloc &){return false;}
}

void storeRuntimeShader(const RuntimeShaderCacheScope *scope,const RuntimeShaderKey &key,
    ModuleVariant mode,const std::vector<std::uint8_t> &variant,UINT flags,bool mipFallback,bool changed,bool validated,const ShaderViewResult *view)
{
    if(changed&&!variant.empty()){
        if(variant.size()<32||variant.size()>maxShaderBytes||!validCachedShaderContainer(variant.data(),static_cast<UINT>(variant.size())))return;
        if(mode!=ModuleVariant::IngressProgram&&!validated&&!validateCachedShader(variant.data(),static_cast<UINT>(variant.size())))return;
    }else if(!variant.empty()||(changed&&mode!=ModuleVariant::StreamOutputInstance))return;
    if(view&&view->order.size()>maxShaderBytes/sizeof(UINT))return;
    const RuntimeShaderValue header{view?5u:4u,flags,(mipFallback?1u:0u)|(changed?2u:0u),static_cast<UINT>(variant.size())};
    RuntimeShaderKey digest{};
    try{
        const auto extra=view?sizeof(RuntimeShaderViewValue)+view->order.size()*sizeof(UINT):0;
        std::vector<std::uint8_t> value(sizeof(header)+digest.size()+variant.size()+extra);
        std::memcpy(value.data(),&header,sizeof(header));
        auto *payload=value.data()+sizeof(header)+digest.size();
        if(!variant.empty())std::memcpy(payload,variant.data(),variant.size());
        if(view){
            const RuntimeShaderViewValue auxiliary{view->required?1u:0u,view->indices,static_cast<UINT>(view->order.size())};
            auto *at=payload+variant.size();
            std::memcpy(at,&auxiliary,sizeof(auxiliary));
            if(!view->order.empty())std::memcpy(at+sizeof(auxiliary),view->order.data(),view->order.size()*sizeof(UINT));
        }
        if(!runtimeShaderValueDigest(key,header,payload,variant.size()+extra,digest))return;
        std::memcpy(value.data()+sizeof(header),digest.data(),digest.size());
        const auto status=writeShaderCache(scope,key,value);
        traceDdi(scope?"ShaderRuntimeCacheStore":"ShaderDiskCacheStore",static_cast<UINT>(mode),variant.size(),status);
    }catch(const std::bad_alloc &){}
}

struct ShaderVariantCacheEntry {
    std::vector<std::uint8_t> bytes;
    ShaderViewResult view;
    std::condition_variable ready;
    UINT flags=0;
    bool complete=false,reusable=false,changed=false,mipFallback=false;
    std::list<RuntimeShaderKey>::iterator position;
    std::size_t cost() const{
        return sizeof(*this)+sizeof(RuntimeShaderKey)*2+bytes.size()+view.order.size()*sizeof(UINT);
    }
};
struct ShaderVariantCache {
    struct Hash {
        std::size_t operator()(const RuntimeShaderKey &key) const noexcept{
            std::size_t hash;
            std::memcpy(&hash,key.data(),sizeof(hash));
            return hash;
        }
    };
    std::mutex mutex;
    std::unordered_map<RuntimeShaderKey,std::shared_ptr<ShaderVariantCacheEntry>,Hash> entries;
    std::list<RuntimeShaderKey> order;
    std::size_t bytes=0;
    std::size_t budget=0;
    ShaderVariantCache(){
        budget=shaderMemoryBudget();
    }
    void trim(){
        while(bytes>budget&&!order.empty()){
            const auto oldest=entries.find(order.front());
            bytes-=oldest->second->cost();
            oldest->second->position=order.end();
            order.pop_front();
            entries.erase(oldest);
        }
    }
};
bool cacheableShaderVariant(ModuleVariant mode)
{
    switch(mode){
    case ModuleVariant::Query:case ModuleVariant::DualSource:case ModuleVariant::NativeLegalization:
    case ModuleVariant::Atomic64:case ModuleVariant::DoubleLibrary:case ModuleVariant::WorkGraphRecords:case ModuleVariant::RasterSamples:
    case ModuleVariant::AttachmentOutputs:case ModuleVariant::IntegerAttachment:case ModuleVariant::ComputeLod:case ModuleVariant::GuardBand:
    case ModuleVariant::MipMetadata:case ModuleVariant::Isoline:case ModuleVariant::TessellationPoints:case ModuleVariant::HullInputCount:case ModuleVariant::DomainInputRows:case ModuleVariant::VertexInputs:case ModuleVariant::FixedDepthBias:case ModuleVariant::LineCoverage:case ModuleVariant::GeometryPatchInput:
    case ModuleVariant::StreamOutputInstance:case ModuleVariant::StreamOutputMarker:case ModuleVariant::StreamOutputControlFlow:case ModuleVariant::MeshCullDistance:case ModuleVariant::LegacyRegisterLinkage:case ModuleVariant::FramebufferLogic:case ModuleVariant::PrimitiveIdLinkage:case ModuleVariant::EarlyTypedUavStores:
        return true;
    default:return false;
    }
}
std::string shaderVariantCacheKey(const void *dxil,UINT bytes,ShaderStage stage,ModuleVariant mode,UINT samples,
    const std::vector<std::uint64_t> *samplers,const std::vector<MipDescriptorRange> *ranges,
    const std::vector<FeedbackStaticSampler> *feedback,std::string_view semantic)
{
    std::string key;
    const auto append=[&](auto value){key.append(reinterpret_cast<const char *>(&value),sizeof(value));};
    append(static_cast<std::uint32_t>(stage));append(static_cast<std::uint32_t>(mode));append(samples);append(bytes);
    if((mode==ModuleVariant::MipMetadata&&stage==ShaderStage::Compute)||
        (mode==ModuleVariant::Isoline&&(stage==ShaderStage::Hull||samples>=3)))append(std::uint8_t(1));
    key.append(static_cast<const char *>(dxil),bytes);
    append(std::uint64_t(semantic.size()));if(!semantic.empty())key.append(semantic);
    append(std::uint8_t(samplers!=nullptr));
    if(samplers){append(std::uint64_t(samplers->size()));for(auto sampler:*samplers)append(sampler);}
    append(std::uint8_t(ranges!=nullptr));
    if(ranges){
        if(std::any_of(ranges->begin(),ranges->end(),[](const auto &range){return range.structuredTriple;}))append(std::uint8_t(1));
        if(std::any_of(ranges->begin(),ranges->end(),[](const auto &range){return !range.sampler&&extendedViewMetadataStride(range.stride);}))
            append(std::uint8_t(DescriptorViewSampleShift));
        append(std::uint64_t(ranges->size()));
        for(const auto &range:*ranges){
            append(range.table);append(range.space);append(range.first);append(range.count);append(range.offset);
            append(range.stride);append(std::uint8_t(range.sampler));append(std::uint8_t(range.border));
            append(std::uint8_t(range.uav));append(std::uint8_t(range.multisample));append(std::uint8_t(range.packedBorder));append(std::uint8_t(range.pointReduction));append(range.unclampedViewSpace);
            append(std::uint8_t(range.structuredTriple));append(std::uint8_t(range.sparse));append(std::uint8_t(range.root));append(std::uint8_t(range.local));
            if(range.border)append(std::uint8_t(range.nativeSampling?26:25));
        }
    }
    append(std::uint8_t(feedback!=nullptr));
    if(feedback){
        append(std::uint64_t(feedback->size()));
        for(const auto &sampler:*feedback){
            append(sampler.binding);append(sampler.filterAddress);append(sampler.bias);
            append(sampler.minLOD);append(sampler.maxLOD);append(sampler.packedStaticRegister);append(sampler.aliasFlags);
        }
    }
    return key;
}
}

namespace {
ShaderVariantCache &shaderVariantCache()
{
    static ShaderVariantCache cache;
    return cache;
}

template<class Generate>
bool cachedShaderVariant(std::string_view source,ModuleVariant mode,UINT bytes,std::vector<std::uint8_t> &variant,UINT &flags,
    bool *hasMipFallback,bool &mipFallback,bool &validated,bool allowPersistent,Generate &&run,bool *resultReusable=nullptr,ShaderViewResult *view=nullptr)
{
    if(resultReusable)*resultReusable=false;
    RuntimeShaderKey key{};
    if(!runtimeShaderKey(source,key))return run(resultReusable);
    auto &cache=shaderVariantCache();
    std::shared_ptr<ShaderVariantCacheEntry> entry;
    {
        std::unique_lock<std::mutex> lock(cache.mutex);
        const auto found=cache.entries.find(key);
        if(found!=cache.entries.end()){
            entry=found->second;
            entry->ready.wait(lock,[&]{return entry->complete;});
            if(!entry->reusable){lock.unlock();return run(resultReusable);}
            if(entry->position!=cache.order.end())cache.order.splice(cache.order.end(),cache.order,entry->position);
            lock.unlock();
            variant=entry->bytes;flags=entry->flags;
            if(view)*view=entry->view;
            if(hasMipFallback)*hasMipFallback=entry->mipFallback;
            traceDdi("ShaderVariantCacheHit",static_cast<UINT>(mode),bytes,S_OK);
            if(resultReusable)*resultReusable=true;
            return entry->changed;
        }
        try{
            entry=std::make_shared<ShaderVariantCacheEntry>();
            cache.entries.emplace(key,entry);
        }catch(const std::bad_alloc &){lock.unlock();return run(resultReusable);}
    }
    bool reusable=false,result=false;
    const auto finish=[&]{
        if(reusable){
            try{entry->bytes=variant;if(view)entry->view=*view;}catch(const std::bad_alloc &){reusable=false;}
        }
        std::lock_guard<std::mutex> lock(cache.mutex);
        if(reusable){
            try{
                cache.order.push_back(key);
                entry->position=std::prev(cache.order.end());
            }catch(const std::bad_alloc &){reusable=false;}
        }
        entry->changed=result;entry->flags=flags;entry->mipFallback=hasMipFallback?*hasMipFallback:mipFallback;
        entry->reusable=reusable;entry->complete=true;
        if(reusable){
            cache.bytes+=entry->cost();
            cache.trim();
        }else cache.entries.erase(key);
        entry->ready.notify_all();
    };
    try{
        const auto *scope=runtimeShaderCache;
        if(allowPersistent&&loadRuntimeShader(scope,key,mode,variant,flags,mipFallback,result,view)){
            if(hasMipFallback)*hasMipFallback=mipFallback;
            reusable=true;
        }else{
            result=run(&reusable);
            if(allowPersistent&&reusable)
                storeRuntimeShader(scope,key,mode,variant,flags,hasMipFallback?*hasMipFallback:mipFallback,result,validated,view);
        }
    }catch(...){reusable=false;finish();throw;}
    finish();
    if(resultReusable)*resultReusable=reusable;
    return result;
}
}

static HRESULT cachedShaderIngress(const UINT *code,UINT bytes,ShaderStage stage,
    const D3D12DDIARG_CREATE_SHADER_0026 *legacy,bool container,std::vector<std::uint8_t> &dxil)
{
    HRESULT status=S_OK;
    UINT flags=0;
    bool mipFallback=false,validated=false;
    const auto run=[&](bool *reusable=nullptr){
        bool normalized=false;
        status=legacy?convertLegacy(*legacy,stage,container,bytes,dxil,normalized):wrapProgram(code,bytes,dxil,normalized);
        const bool success=SUCCEEDED(status);
        if(reusable)*reusable=success&&normalized;
        return success;
    };
    std::string key;
    bool persistent=true;
    try{
        key=shaderVariantCacheKey(code,bytes,stage,ModuleVariant::IngressProgram,legacy?(container?2u:1u):0u,nullptr,nullptr,nullptr,{});
        if(legacy){
            RuntimeShaderKey converter{};
            persistent=legacyConverterIdentity(converter);
            if(persistent)key.append(reinterpret_cast<const char *>(converter.data()),converter.size());
        }
        if(legacy&&!container){
            const auto signatures=legacyShaderSignatures(*legacy,stage);
            const auto append=[&](auto value){key.append(reinterpret_cast<const char *>(&value),sizeof(value));};
            const auto signature=[&](const D3D12DDIARG_SIGNATURE_ENTRY_0012 *entries,UINT count){
                if(count&&!entries)return false;
                append(count);
                for(UINT i=0;i<count;++i){
                    const auto &entry=entries[i];
                    append(entry.SystemValue);append(entry.Register);append(entry.Mask);append(entry.Stream);
                    append(entry.RegisterComponentType);append(entry.MinPrecision);
                }
                return true;
            };
            if(!signature(signatures.input,signatures.inputCount)||!signature(signatures.output,signatures.outputCount)||
                !signature(signatures.patch,signatures.patchCount)){
                run();return status;
            }
        }
    }catch(const std::bad_alloc &){run();return status;}
    cachedShaderVariant(key,ModuleVariant::IngressProgram,bytes,dxil,flags,nullptr,mipFallback,validated,persistent,run);
    return status;
}

static bool shaderModuleVariant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,UINT &flags,ModuleVariant mode,UINT samples=0,
    const std::vector<std::uint64_t> *samplers=nullptr,std::string_view semantic={},std::string_view clip={},
    std::vector<std::uint32_t> *order=nullptr,const std::vector<MipDescriptorRange> *mipRanges=nullptr,
    bool *hasMipFallback=nullptr,std::vector<RasterInputProjection> *rasterInputs=nullptr,
    std::vector<RasterInputInterpolation> *rasterInterpolation=nullptr,const std::vector<FeedbackStaticSampler> *feedbackSamplers=nullptr,bool *requiresView=nullptr,
    const ViewInstanceLocationWire *viewRouting=nullptr,UINT rasterStream=0,UINT linkage=0,std::string_view viewSemantic={},UINT *linkedIndices=nullptr,
    UINT fragmentIndices=0,std::string_view fragmentSemantic={},const StreamOutputWire *streamOutput=nullptr,
    const std::vector<std::uint8_t> *composition=nullptr,const RasterSidecarPlan *sidecar=nullptr,bool *resultReusable=nullptr,std::uint64_t scalarUavSlots=0)
{
    bool mipFallback=false,validated=false;
    auto run=[&](bool *cacheable=nullptr){
        return shaderModuleVariantImpl(dxil,bytes,stage,variant,flags,mode,samples,samplers,semantic,clip,order,
            mipRanges,hasMipFallback?hasMipFallback:&mipFallback,rasterInputs,rasterInterpolation,feedbackSamplers,requiresView,viewRouting,
            rasterStream,linkage,viewSemantic,linkedIndices,fragmentIndices,fragmentSemantic,streamOutput,cacheable,composition,sidecar,&validated,scalarUavSlots);
    };
    const bool view=mode==ModuleVariant::ViewInstance;
    if(sidecar||!dxil||!bytes||bytes>maxShaderBytes||(!view&&!cacheableShaderVariant(mode))||rasterInputs||rasterInterpolation||
        (!view&&(order||requiresView||viewRouting||linkedIndices||streamOutput||!viewSemantic.empty()||
        !fragmentSemantic.empty()||rasterStream||linkage||fragmentIndices))||
        (mode!=ModuleVariant::LineCoverage&&mode!=ModuleVariant::MeshCullDistance&&mode!=ModuleVariant::FramebufferLogic&&mode!=ModuleVariant::IntegerAttachment&&!semantic.empty())||!clip.empty())return run(resultReusable);
    std::string key;
    ShaderViewResult viewResult;
    try{
        key=shaderVariantCacheKey(dxil,bytes,stage,mode,samples,samplers,mipRanges,feedbackSamplers,semantic);
        if(mode==ModuleVariant::EarlyTypedUavStores)key.append(reinterpret_cast<const char *>(&scalarUavSlots),sizeof(scalarUavSlots));
        if(view){
            const auto append=[&](auto value){key.append(reinterpret_cast<const char *>(&value),sizeof(value));};
            const auto string=[&](std::string_view value){append(std::uint64_t(value.size()));if(!value.empty())key.append(value);};
            append(std::uint8_t(requiresView!=nullptr));append(std::uint8_t(linkedIndices!=nullptr));
            append(std::uint8_t(order!=nullptr));
            if(order){append(std::uint64_t(order->size()));for(auto row:*order)append(row);}
            append(std::uint8_t(viewRouting!=nullptr));
            if(viewRouting){append(viewRouting->viewport);append(viewRouting->layer);}
            append(rasterStream);append(linkage);string(viewSemantic);append(fragmentIndices);string(fragmentSemantic);
            append(std::uint8_t(streamOutput!=nullptr));
            if(streamOutput){
                const auto &so=*streamOutput;
                if(!so.validCounts())
                    return run(resultReusable);
                append(so.count);append(so.strideCount);append(so.rasterizedStream);append(so.signatureCount);
                for(UINT i=0;i<so.strideCount;++i)append(so.strides[i]);
                for(UINT i=0;i<so.count;++i){const auto entry=so.entry(i);append(entry.stream);append(entry.slot);append(entry.reg);append(entry.mask);}
                for(UINT i=0;i<so.signatureCount;++i){const auto &entry=so.signature[i];append(entry.systemValue);append(entry.reg);append(entry.mask);append(entry.stream);}
            }
        }
    }catch(const std::bad_alloc &){return run(resultReusable);}
    const auto generate=[&](bool *reusable){
        const auto result=run(reusable);
        if(view){
            if(requiresView)viewResult.required=*requiresView;
            if(linkedIndices)viewResult.indices=*linkedIndices;
            if(order)viewResult.order=*order;
        }
        return result;
    };
    const auto result=cachedShaderVariant(key,mode,bytes,variant,flags,hasMipFallback,mipFallback,validated,true,generate,resultReusable,view?&viewResult:nullptr);
    if(view){
        if(requiresView)*requiresView=viewResult.required;
        if(linkedIndices)*linkedIndices=viewResult.indices;
        if(order)*order=std::move(viewResult.order);
    }
    return result;
}

static bool shaderDoubleLibraryVariant(const std::vector<std::uint8_t> &dxil,std::vector<std::uint8_t> &variant,UINT &flags)
{
    return shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Compute,variant,flags,ModuleVariant::DoubleLibrary);
}
HRESULT projectWorkGraphLibrary(std::vector<std::uint8_t> &dxil)
{
    std::vector<std::uint8_t> variant;
    UINT flags=0;
    if(shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Compute,variant,flags,ModuleVariant::WorkGraphRecords))
        dxil=std::move(variant);
    return (flags&libraryRecordScanValid)?S_OK:E_FAIL;
}

HRESULT shaderLegacyRegisterLinkage(std::vector<std::uint8_t> &dxil,ShaderStage stage,UINT &interfaceLayout,const StreamOutputWire *streams)
{
    interfaceLayout=0;
    std::vector<std::uint8_t> variant;
    UINT flags=0;
    const UINT revision=stage==ShaderStage::Hull||stage==ShaderStage::Fragment?12u:11u;
    if(!shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),stage,variant,flags,ModuleVariant::LegacyRegisterLinkage,revision,nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,0,0,{},nullptr,0,{},streams))
        return stage==ShaderStage::Compute&&flags==UINT_MAX?S_OK:E_NOTIMPL;
    interfaceLayout=flags;
    dxil=std::move(variant);
    return S_OK;
}

bool shaderQueryVariant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,UINT &flags,
    bool afterCoverage,bool capturePosition,bool indexedCapture,bool meshCapture,bool geometryCapture,bool meshCullCapture,bool geometryClip)
{
    const auto options=(afterCoverage?1u:0u)|(capturePosition?0u:2u)|(indexedCapture?4u:0u);
    if(geometryCapture&&stage==ShaderStage::Geometry&&
        shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::Query,options|16u|(geometryClip?128u:0u)))return true;
    if(meshCapture&&(stage==ShaderStage::Mesh||stage==ShaderStage::Amplification)&&
        shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::Query,options|8u|((stage==ShaderStage::Mesh&&meshCullCapture)?32u:0u)))return true;
    return shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::Query,options);
}
bool shaderDualSourceVariant(const void *dxil,UINT bytes,std::vector<std::uint8_t> &variant)
{UINT flags=0;return shaderModuleVariant(dxil,bytes,ShaderStage::Fragment,variant,flags,ModuleVariant::DualSource);}
bool shaderAttachmentVariant(const void *dxil,UINT bytes,std::uint32_t omitted,std::vector<std::uint8_t> &variant,UINT &removed)
{return shaderModuleVariant(dxil,bytes,ShaderStage::Fragment,variant,removed,ModuleVariant::AttachmentOutputs,omitted);}
bool shaderPruneVertexInputsVariant(const std::vector<std::uint8_t> &vertex,std::vector<std::uint8_t> &variant)
{UINT flags=0;return shaderModuleVariant(vertex.data(),static_cast<UINT>(vertex.size()),ShaderStage::Vertex,variant,flags,ModuleVariant::VertexInputs);}
bool shaderVertexFetchVariant(const std::vector<std::uint8_t> &vertex,GpuPvTransport &transport,
    GraphicsPipelineDescription &wire,std::vector<std::uint8_t> &variant)
{
    if(wire.elementCount!=VertexInputElements)return false;
    std::array<VertexElementWire,VertexInputElements> elements;
    std::copy_n(wire.elements,elements.size(),elements.begin());
    const bool append=std::any_of(elements.begin(),elements.end(),[](const auto &v){return v.offset==UINT_MAX;});
    std::array<UINT,VertexInputSlots> slotEnd{};
    const bool capture=wire.streamOutput.count&&(wire.streamOutput.rasterizedStream!=UINT32_MAX||
        (wire.streamOutput.requiresCapture()&&transport.instancedStreamOutputCaptureSupported()));
    UINT layout=0,otherLayout=0;
    auto selected=elements.end(),other=elements.end();
    for(auto it=elements.begin();it!=elements.end();++it){
        auto &element=*it;
        if(element.slot>=VertexInputSlots||element.classification>1||element.inputRegister>=VertexInputElements)return false;
        if(append){
            FormatInfo info{};
            if(FAILED(transport.queryFormatInfo(element.format,info))||!info.vertexFormatBytes)return false;
            auto &end=slotEnd[element.slot];
            if(element.offset==UINT_MAX)element.offset=end;
            if(element.offset>UINT_MAX-info.vertexFormatBytes)return false;
            end=std::max(end,element.offset+info.vertexFormatBytes);
        }
        if(element.offset%4||element.offset>(UINT_MAX>>10))continue;
        UINT lanes=0;
        switch(element.format){
        case DXGI_FORMAT_R32_FLOAT:case DXGI_FORMAT_R32_UINT:case DXGI_FORMAT_R32_SINT:lanes=1;break;
        case DXGI_FORMAT_R32G32_FLOAT:case DXGI_FORMAT_R32G32_UINT:case DXGI_FORMAT_R32G32_SINT:lanes=2;break;
        case DXGI_FORMAT_R32G32B32_FLOAT:case DXGI_FORMAT_R32G32B32_UINT:case DXGI_FORMAT_R32G32B32_SINT:lanes=3;break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT:case DXGI_FORMAT_R32G32B32A32_UINT:case DXGI_FORMAT_R32G32B32A32_SINT:lanes=4;break;
        default:continue;
        }
        if(capture&&selected!=elements.end()&&selected->classification&&!element.classification)continue;
        other=selected;otherLayout=layout;
        selected=it;
        layout=element.inputRegister|(lanes<<5)|(element.classification<<8)|(element.offset<<9);
    }
    UINT flags=0;
    if(selected==elements.end()||!shaderModuleVariant(vertex.data(),static_cast<UINT>(vertex.size()),ShaderStage::Vertex,
        variant,flags,ModuleVariant::VertexInputs,layout))return false;
    std::rotate(selected,selected+1,elements.end());
    if(capture&&other!=elements.end()&&!elements.back().classification){
        std::vector<std::uint8_t> paired;
        if(shaderModuleVariant(variant.data(),static_cast<UINT>(variant.size()),ShaderStage::Vertex,
            paired,flags,ModuleVariant::VertexInputs,otherLayout|0x80000000u)){
            variant=std::move(paired);
            std::rotate(other,other+1,elements.end()-1);
            wire.pipelineFlags|=NativeVertexFetchPair;
        }
    }
    std::copy(elements.begin(),elements.end(),wire.elements);
    return true;
}
bool shaderDiscardVertexOutputsVariant(const std::vector<std::uint8_t> &vertex,std::vector<std::uint8_t> &variant)
{UINT flags=0;return shaderModuleVariant(vertex.data(),static_cast<UINT>(vertex.size()),ShaderStage::Vertex,variant,flags,ModuleVariant::AttachmentOutputs);}
bool shaderAliasedLineCoverageVariant(const std::vector<std::uint8_t> &fragment,bool dynamicPattern,unsigned rasterSamples,bool polygonFacing,
    std::vector<std::uint8_t> &variant)
{
    UINT flags=0;
    return shaderModuleVariant(fragment.data(),static_cast<UINT>(fragment.size()),ShaderStage::Fragment,variant,flags,
        ModuleVariant::ForcedTriangleCoverage,(rasterSamples<<10)|(dynamicPattern?4u:0u)|(polygonFacing?8u:0u));
}
bool shaderSampleBroadcastVariant(const std::vector<std::uint8_t> &fragment,bool polygonFacing,bool suppressFragments,
    std::vector<std::uint8_t> &variant)
{
    UINT flags=0;
    return shaderModuleVariant(fragment.data(),static_cast<UINT>(fragment.size()),ShaderStage::Fragment,variant,flags,
        ModuleVariant::ForcedTriangleCoverage,16u|(polygonFacing?8u:0u)|(suppressFragments?32u:0u));
}

bool shaderEarlyTypedUavStoresVariant(const std::vector<std::uint8_t> &dxil,std::uint64_t slots,std::vector<std::uint8_t> &variant)
{
    UINT flags=0;
    return shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Fragment,variant,flags,ModuleVariant::EarlyTypedUavStores,
        0,nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,0,0,{},nullptr,0,{},
        nullptr,nullptr,nullptr,nullptr,slots);
}

bool shaderRasterSampleCountVariant(const void *dxil,UINT bytes,UINT samples,std::vector<std::uint8_t> &variant)
{UINT flags=0;return shaderModuleVariant(dxil,bytes,ShaderStage::Fragment,variant,flags,ModuleVariant::RasterSamples,samples);}
bool shaderMipMetadataVariant(const void *dxil,UINT bytes,ShaderStage stage,
    const std::vector<std::byte> &root,std::uint32_t metadataKinds,bool extendedMetadata,std::uint32_t viewMetadataStride,std::uint32_t companionCount,std::vector<std::uint8_t> &variant,
    const std::vector<std::byte> *globalRoot,std::uint32_t globalMetadataKinds,bool nativeSampling)
{
    variant.clear();
    if(!dxil||bytes<32)return false;
    const auto stageVisibility=[&](){
        switch(stage){
        case ShaderStage::Vertex:return D3D12_SHADER_VISIBILITY_VERTEX;
        case ShaderStage::Fragment:return D3D12_SHADER_VISIBILITY_PIXEL;
        case ShaderStage::Compute:return D3D12_SHADER_VISIBILITY_ALL;
        case ShaderStage::Geometry:return D3D12_SHADER_VISIBILITY_GEOMETRY;
        case ShaderStage::Hull:return D3D12_SHADER_VISIBILITY_HULL;
        case ShaderStage::Domain:return D3D12_SHADER_VISIBILITY_DOMAIN;
        case ShaderStage::Mesh:return D3D12_SHADER_VISIBILITY_MESH;
        case ShaderStage::Amplification:return D3D12_SHADER_VISIBILITY_AMPLIFICATION;
        }
        return D3D12_SHADER_VISIBILITY_ALL;
    }();
    const auto visible=[&](UINT visibility){return visibility==static_cast<UINT>(D3D12_SHADER_VISIBILITY_ALL)||visibility==static_cast<UINT>(stageVisibility);};
    std::vector<MipDescriptorRange> ranges;
    std::vector<std::uint64_t> samplers;
    std::vector<FeedbackStaticSampler> feedbackSamplers;
    const auto appendRoot=[&](const std::vector<std::byte> &root,std::uint32_t metadataKinds){
        if(root.size()<sizeof(RootSignatureHeader))return false;
        RootSignatureHeader header{};
        std::memcpy(&header,root.data(),sizeof(header));
        std::size_t samplerOffset=0,flagsOffset=0;
        if(!rootSamplerOffsets(header,root.size(),samplerOffset,flagsOffset))return false;
        const auto first=ranges.size();
        std::vector<std::uint32_t> aliasSpaces;
        if((metadataKinds&DescriptorMetadataUnclampedViews)&&!unclampedViewBindingSpaces(root.data(),root.size(),aliasSpaces))return false;
        const bool local=(header.flags&D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)!=0;
        LocalDescriptorMetadataLayout localLayout;
        if(local&&!localDescriptorMetadataLayout(root.data(),root.size(),localLayout))return false;
        const auto rangeOffset=sizeof(header)+std::size_t(header.parameterCount)*sizeof(RootParameterWire);
        for(UINT i=0;i<header.parameterCount;++i){
            RootParameterWire parameter{};
            std::memcpy(&parameter,root.data()+sizeof(header)+std::size_t(i)*sizeof(parameter),sizeof(parameter));
            if(!visible(parameter.visibility))continue;
            if((metadataKinds&DescriptorMetadataSparse)&&(parameter.type==D3D12_ROOT_PARAMETER_TYPE_SRV||parameter.type==D3D12_ROOT_PARAMETER_TYPE_UAV)){
                ranges.push_back({i,parameter.registerSpace,parameter.shaderRegister,1,0,false,viewMetadataStride,
                    false,parameter.type==D3D12_ROOT_PARAMETER_TYPE_UAV});
                ranges.back().root=true;
                continue;
            }
            if(parameter.type!=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE||
                parameter.firstRange>header.rangeCount||parameter.rangeCount>header.rangeCount-parameter.firstRange)continue;
            const auto table=local?localLayout.registers[i]:i;
            if(table==UINT32_MAX)continue;
            std::uint64_t next=0;
            for(UINT j=0;j<parameter.rangeCount;++j){
                RootRangeWire range{};
                std::memcpy(&range,root.data()+rangeOffset+std::size_t(parameter.firstRange+j)*sizeof(range),sizeof(range));
                const auto offset=range.offset==D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND?next:range.offset;
                if(offset>UINT32_MAX||!range.count)break;
                if(range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SRV&&(metadataKinds&DescriptorMetadataViews))
                    ranges.push_back({table,range.registerSpace,range.shaderRegister,range.count,static_cast<UINT>(offset),false,
                        viewMetadataStride,
                        false,false,false,false,false,aliasSpaces.empty()?UINT32_MAX:aliasSpaces[parameter.firstRange+j]});
                else if(!local&&range.type==D3D12_DESCRIPTOR_RANGE_TYPE_UAV&&(metadataKinds&(DescriptorMetadataFeedback|DescriptorMetadataSparse)))
                    ranges.push_back({table,range.registerSpace,range.shaderRegister,range.count,static_cast<UINT>(offset),false,
                        viewMetadataStride,false,true,(metadataKinds&DescriptorMetadataWritableMultisample)!=0});
                else if(range.type==D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER&&(metadataKinds&DescriptorMetadataSamplers))
                    ranges.push_back({table,range.registerSpace,range.shaderRegister,range.count,static_cast<UINT>(offset),true,
                        static_cast<UINT>(metadataKinds&DescriptorMetadataFeedback?sizeof(DescriptorFeedbackSamplerMetadata):
                            extendedMetadata?sizeof(DescriptorBorderMetadata):sizeof(DescriptorSamplerMetadata)),
                        extendedMetadata&&(metadataKinds&DescriptorMetadataBorder)!=0,false,false,(metadataKinds&DescriptorMetadataPackedBorder)!=0,(metadataKinds&DescriptorMetadataPointMipReduction)!=0});
                next=range.count==UINT32_MAX?UINT64_MAX:offset+range.count;
            }
        }
        if(metadataKinds&(DescriptorMetadataFeedback|DescriptorMetadataSparse)){
            if(header.flags&D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)
                ranges.push_back({directViewMetadataRegister,directDescriptorMetadataBinding,0,UINT32_MAX,0,false,
                    viewMetadataStride,false,true,(metadataKinds&DescriptorMetadataWritableMultisample)!=0,false,false,
                    (metadataKinds&DescriptorMetadataUnclampedViews)?directDescriptorMetadataBinding:UINT32_MAX});
            if((metadataKinds&DescriptorMetadataFeedback)&&(header.flags&D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED))
                ranges.push_back({directSamplerMetadataRegister,directDescriptorMetadataBinding,0,UINT32_MAX,0,true,
                    sizeof(DescriptorFeedbackSamplerMetadata),extendedMetadata&&(metadataKinds&DescriptorMetadataBorder)!=0,false,false,(metadataKinds&DescriptorMetadataPackedBorder)!=0,(metadataKinds&DescriptorMetadataPointMipReduction)!=0});
        }
        for(auto i=first;i<ranges.size();++i){
            auto &range=ranges[i];
            range.local=local;
            range.nativeSampling=nativeSampling&&range.sampler;
            range.sparse=(metadataKinds&DescriptorMetadataSparse)&&!range.sampler&&range.stride==sizeof(DescriptorSparseViewMetadata);
            range.structuredTriple=(metadataKinds&DescriptorMetadataStructuredTriple)&&!range.root&&!range.sampler&&
                extendedViewMetadataStride(range.stride)&&(!range.uav||range.space==directDescriptorMetadataBinding);
        }
        for(UINT i=0;!local&&i<header.samplerCount;++i){
            D3D12_STATIC_SAMPLER_DESC sampler{};
            std::memcpy(&sampler,root.data()+samplerOffset+std::size_t(i)*sizeof(sampler),sizeof(sampler));
            UINT flags=0;
            if(flagsOffset)std::memcpy(&flags,root.data()+flagsOffset+std::size_t(i)*sizeof(flags),sizeof(flags));
            if(visible(sampler.ShaderVisibility)){
                const auto packed=(metadataKinds&DescriptorMetadataPackedStaticBorder)&&
                    staticPackedOpaqueBlack(sampler.Filter,sampler.AddressU,sampler.AddressV,sampler.AddressW,sampler.BorderColor,flags);
                const auto reduction=(metadataKinds&DescriptorMetadataPointMipReduction)&&pointMipReductionFilter(sampler.Filter);
                if((metadataKinds&(DescriptorMetadataFeedback|DescriptorMetadataSparse))||packed||reduction)
                    feedbackSamplers.push_back({(std::uint64_t(sampler.RegisterSpace)<<32)|sampler.ShaderRegister,
                        samplerFeedbackFilterAddress(sampler.Filter,sampler.AddressU,sampler.AddressV,sampler.MaxAnisotropy,
                            (flags&SamplerNonNormalized)!=0),sampler.MipLODBias,sampler.MinLOD,sampler.MaxLOD,
                        packed||reduction?i*2:UINT32_MAX,(packed?SamplerMetadataPackedOpaqueBlack:0u)|(reduction?SamplerMetadataPointMipReduction:0u)});
            }
            if(visible(sampler.ShaderVisibility)&&!(flags&SamplerNonNormalized)&&
                sampler.MinLOD<=0&&sampler.MaxLOD>=D3D12_REQ_MIP_LEVELS&&
                (static_cast<UINT>(sampler.Filter)&~0x55u)==0)
                samplers.push_back((std::uint64_t(sampler.RegisterSpace)<<32)|sampler.ShaderRegister);
        }
        return true;
    };
    if(!appendRoot(root,metadataKinds)||(globalRoot&&!appendRoot(*globalRoot,globalMetadataKinds))||ranges.empty())return false;
    metadataKinds|=globalRoot?globalMetadataKinds:0u;
    UINT flags=0;bool hasMipFallback=false;
    if(shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::MipMetadata,companionCount,
        &samplers,{},{},nullptr,&ranges,&hasMipFallback,nullptr,nullptr,
        metadataKinds&(DescriptorMetadataFeedback|DescriptorMetadataSparse|DescriptorMetadataPackedStaticBorder|DescriptorMetadataPointMipReduction)?&feedbackSamplers:nullptr))return true;
    if(!hasMipFallback||std::none_of(ranges.begin(),ranges.end(),[](const auto &range){return range.border;}))return false;
    for(auto &range:ranges)range.border=range.packedBorder=range.pointReduction=false;
    return shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::MipMetadata,companionCount,
        &samplers,{},{},nullptr,&ranges,nullptr,nullptr,nullptr,
        metadataKinds&(DescriptorMetadataFeedback|DescriptorMetadataSparse|DescriptorMetadataPackedStaticBorder|DescriptorMetadataPointMipReduction)?&feedbackSamplers:nullptr);
}

bool shaderComputeLodVariant(const void *dxil,UINT bytes,const std::vector<std::byte> &root,std::vector<std::uint8_t> &variant)
{
    variant.clear();
    if(!dxil||bytes<32||root.size()<sizeof(RootSignatureHeader))return false;
    const auto *data=static_cast<const std::uint8_t *>(dxil);
    auto read=[&](std::size_t offset){std::uint32_t v=0;std::memcpy(&v,data+offset,4);return v;};
    if(read(0)!=dxbcMagic||read(24)!=bytes||read(28)>(bytes-32)/4)return false;
    bool derivatives=false;
    for(UINT i=0;i<read(28);++i){
        const auto offset=read(32+4*i);
        if(offset>bytes-8||read(offset+4)>bytes-offset-8)return false;
        if(read(offset)!=dxilMagic)continue;
        if(read(offset+4)<24)return false;
        const auto version=read(offset+8);
        derivatives=(version>>16)==5&&(version&0xffu)>=0x66u;
        break;
    }
    if(!derivatives)return false;
    RootSignatureHeader header{};
    std::memcpy(&header,root.data(),sizeof(header));
    std::size_t start=0,flagsOffset=0;
    if(!rootSamplerOffsets(header,root.size(),start,flagsOffset))return false;
    std::vector<std::uint64_t> samplers;
    for(UINT i=0;i<header.samplerCount;++i){
        D3D12_STATIC_SAMPLER_DESC sampler{};
        std::memcpy(&sampler,root.data()+start+std::uint64_t(i)*sizeof(sampler),sizeof(sampler));
        UINT samplerFlags=0;
        if(flagsOffset)std::memcpy(&samplerFlags,root.data()+flagsOffset+std::size_t(i)*sizeof(samplerFlags),sizeof(samplerFlags));
        if(!(samplerFlags&SamplerNonNormalized)&&(static_cast<UINT>(sampler.Filter)&~0x15u)==0&&sampler.MipLODBias==0&&
            sampler.ShaderVisibility==D3D12_SHADER_VISIBILITY_ALL)
            samplers.push_back((std::uint64_t(sampler.RegisterSpace)<<32)|sampler.ShaderRegister);
    }
    UINT flags=0;
    return !samplers.empty()&&shaderModuleVariant(dxil,bytes,ShaderStage::Compute,variant,flags,ModuleVariant::ComputeLod,0,&samplers);
}
namespace {bool containerPart(const std::uint8_t *,std::size_t,std::uint32_t,const std::uint8_t *&,std::size_t &);}
bool projectRaytracingAtomic64Library(std::vector<std::uint8_t> &dxil)
{
    const std::uint8_t *part=nullptr;std::size_t size=0;std::uint32_t features=0;
    if(!containerPart(dxil.data(),dxil.size(),0x30494653u,part,size)||size<8)return false;
    std::memcpy(&features,part,sizeof(features));if(!(features&0x8000u))return false;
    std::vector<std::uint8_t> variant;UINT flags=0;
    if(!shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Compute,variant,flags,ModuleVariant::Atomic64,1)||!flags)return false;
    dxil=std::move(variant);return true;
}
bool shaderAtomic64Variant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,bool &deviceLock,bool *reusable)
{
    deviceLock=false;
    if(reusable)*reusable=true;
    const std::uint8_t *part=nullptr;std::size_t size=0;std::uint32_t features=0;
    if(!containerPart(static_cast<const std::uint8_t *>(dxil),bytes,0x30494653u,part,size)||size<8)return false;
    std::memcpy(&features,part,sizeof(features));if(!(features&0x8000u))return false;
    UINT flags=0;const auto result=shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::Atomic64,
        0,nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,0,0,{},nullptr,0,{},nullptr,nullptr,nullptr,reusable);
    deviceLock=result&&flags!=0;return result;
}
bool shaderNativeLegalizationVariant(const void *dxil,UINT bytes,ShaderStage stage,std::vector<std::uint8_t> &variant,UINT &flags,bool *reusable)
{
    return shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::NativeLegalization,
        stage==ShaderStage::Geometry?1u:0u,nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,0,0,{},nullptr,0,{},nullptr,nullptr,nullptr,reusable);
}
HRESULT shaderViewInstanceVariant(const void *dxil,UINT bytes,ShaderStage stage,UINT viewId,std::vector<std::uint8_t> &variant,
    const ViewInstanceLocationWire *routing,UINT rasterStream,UINT linkage,std::string_view semantic,UINT *linkedIndices,
    UINT fragmentIndices,std::string_view fragmentSemantic,const StreamOutputWire *streamOutput,
    std::vector<std::uint32_t> *signatureOrder)
{
    UINT flags=0;bool required=true;
    const bool changed=shaderModuleVariant(dxil,bytes,stage,variant,flags,ModuleVariant::ViewInstance,viewId,nullptr,{},{},signatureOrder,nullptr,nullptr,nullptr,nullptr,nullptr,&required,routing,rasterStream,linkage,semantic,linkedIndices,fragmentIndices,fragmentSemantic,streamOutput);
    return changed?S_OK:required?E_NOTIMPL:S_FALSE;
}

namespace {
struct SignatureField {
    std::uint32_t stream,index,systemValue,component,reg,mask,minPrecision;
    std::string name;
    bool native16=false;
};
const char *signatureFieldType(const SignatureField &f)
{
    if(f.component<1||f.component>3)return nullptr;
    if(f.native16)return f.component==1?"uint16_t":f.component==2?"int16_t":"float16_t";
    switch(f.minPrecision){
    case 0:return f.component==1?"uint":f.component==2?"int":"float";
    case 1:return f.component==3?"min16float":nullptr;
    case 2:return f.component==3?"min10float":nullptr;
    case 4:return f.component==2?"min16int":nullptr;
    case 5:return f.component==1?"min16uint":nullptr;
    default:return nullptr;
    }
}
std::uint32_t readWord(const std::uint8_t *p){std::uint32_t v=0;std::memcpy(&v,p,4);return v;}
bool containerPart(const std::uint8_t *bytes,std::size_t length,std::uint32_t kind,const std::uint8_t *&data,std::size_t &size)
{
    if(!bytes||length<32||readWord(bytes)!=dxbcMagic||readWord(bytes+24)!=length)return false;
    const auto count=readWord(bytes+28);if(count>(length-32)/4)return false;
    for(std::uint32_t i=0;i<count;++i){
        const auto at=readWord(bytes+32+4*i);
        if(at>length-8)return false;
        const auto partLength=readWord(bytes+at+4);if(partLength>length-at-8)return false;
        if(readWord(bytes+at)==kind){data=bytes+at+8;size=partLength;return true;}
    }
    return false;
}
bool containerPart(const std::vector<std::uint8_t> &bytes,std::uint32_t kind,const std::uint8_t *&data,std::size_t &size)
{return containerPart(bytes.data(),bytes.size(),kind,data,size);}
bool signature(const std::vector<std::uint8_t> &bytes,std::uint32_t kind,std::vector<SignatureField> &fields,
    bool ignorePrimitiveId=false,bool rasterStreamOnly=false,bool allowNative16=false,bool allowEmpty=false)
{
    const std::uint8_t *part=nullptr;std::size_t size=0;
    if(!containerPart(bytes,kind,part,size)||size<8)return false;
    const auto count=readWord(part),first=readWord(part+4);
    if(count>128||first>size||count>(size-first)/32)return false;
    for(std::uint32_t i=0;i<count;++i){
        const auto *row=part+first+32*i;const auto nameOffset=readWord(row+4);
        if(nameOffset>=size)return false;
        const auto *name=reinterpret_cast<const char *>(part+nameOffset);
        const auto *end=static_cast<const char *>(std::memchr(name,0,size-nameOffset));
        if(!end||end==name)return false;
        SignatureField field{readWord(row),readWord(row+8),readWord(row+12),readWord(row+16),
            readWord(row+20),readWord(row+24)&15u,readWord(row+28),std::string(name,end)};
        if((ignorePrimitiveId&&field.systemValue==7)||(rasterStreamOnly&&field.stream))continue;
        if(allowNative16&&field.component>=4&&field.component<=6){
            if(field.minPrecision&&
                (field.component==4?field.minPrecision!=5:
                 field.component==5?field.minPrecision!=4:
                 field.minPrecision!=1&&field.minPrecision!=2))return false;
            field.native16=!field.minPrecision;field.component-=3;
        }
        if(field.stream||!field.mask||field.component<1||field.component>3||field.reg>=32)return false;
        fields.push_back(std::move(field));
    }
    std::sort(fields.begin(),fields.end(),[](const auto &a,const auto &b){
        return a.reg!=b.reg?a.reg<b.reg:a.mask<b.mask;
    });
    return allowEmpty||!fields.empty();
}
bool sameName(std::string_view a,std::string_view b)
{
    if(a.size()!=b.size())return false;
    auto lower=[](char c){return c>='A'&&c<='Z'?char(c-'A'+'a'):c;};
    for(std::size_t i=0;i<a.size();++i)if(lower(a[i])!=lower(b[i]))return false;
    return true;
}
bool sameSignature(const std::vector<SignatureField> &a,const std::vector<SignatureField> &b)
{
    if(a.size()!=b.size())return false;
    for(std::size_t i=0;i<a.size();++i){
        const auto &x=a[i],&y=b[i];
        if(!sameName(x.name,y.name)||x.index!=y.index||x.component!=y.component||x.reg!=y.reg||x.mask!=y.mask||
            x.minPrecision!=y.minPrecision||x.native16!=y.native16)
            return false;
    }
    return true;
}
bool orderSignature(std::vector<SignatureField> &fields,const std::vector<std::uint32_t> &order)
{
    if(fields.size()!=order.size())return false;
    for(std::size_t i=0;i<order.size();++i){
        auto first=fields.begin()+i;
        auto at=std::find_if(first,fields.end(),[&](const auto &f){return f.reg*16+f.mask==order[i];});
        if(at==fields.end())return false;
        std::iter_swap(first,at);
    }
    return true;
}
bool compatibleSignature(const std::vector<SignatureField> &a,const std::vector<SignatureField> &b,bool bySemantic=false)
{
    if(a.size()!=b.size())return false;
    auto width=[](std::uint32_t mask){unsigned n=0;for(;mask;mask>>=1)n+=mask&1u;return n;};
    std::vector<bool> matched(bySemantic?b.size():0);
    for(std::size_t i=0;i<a.size();++i){
        const auto &x=a[i];
        const auto it=bySemantic?std::find_if(b.begin(),b.end(),[&](const auto &v){
            return x.index==v.index&&sameName(x.name,v.name);
        }):b.begin()+i;
        if(it==b.end()||(bySemantic&&matched[it-b.begin()]))return false;
        const auto &y=*it;if(bySemantic)matched[it-b.begin()]=true;
        if(!sameName(x.name,y.name)||x.index!=y.index||x.component!=y.component||width(x.mask)!=width(y.mask)||
            x.minPrecision!=y.minPrecision||x.native16!=y.native16)return false;
    }
    return true;
}
bool identifier(std::string_view name)
{
    if(name.empty()||name.size()>128||(name.front()>='0'&&name.front()<='9'))return false;
    for(char c:name)
        if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'))return false;
    return true;
}
}

HRESULT shaderProgramDxil(const UINT *code,ShaderStage &stage,std::vector<std::uint8_t> &dxil,
    std::vector<ShaderOutputWire> &outputs,std::string *entryName)
{
    auto status=shaderDxilImpl(code,nullptr,ShaderStage::Compute,dxil);
    if(FAILED(status))return status;
    const std::uint8_t *part=nullptr;std::size_t size=0;
    if(!containerPart(dxil,dxilMagic,part,size)||size<4)return E_INVALIDARG;
    switch(readWord(part)>>16){
    case 0:stage=ShaderStage::Fragment;break;
    case 1:stage=ShaderStage::Vertex;break;
    case 2:stage=ShaderStage::Geometry;break;
    case 3:stage=ShaderStage::Hull;break;
    case 4:stage=ShaderStage::Domain;break;
    case 5:stage=ShaderStage::Compute;break;
    case 13:stage=ShaderStage::Mesh;break;
    case 14:stage=ShaderStage::Amplification;break;
    default:return E_NOTIMPL;
    }
    outputs.clear();
    if(containerPart(dxil,0x3147534fu,part,size)){
        if(size<8)return E_INVALIDARG;
        const auto count=readWord(part),first=readWord(part+4);
        if(count>128||first<8||first>size||count>(size-first)/32)return E_INVALIDARG;
        for(UINT i=0;i<count;++i){
            const auto *row=part+first+32*i;
            outputs.push_back({readWord(row+12),readWord(row+20),readWord(row+24)&15u,readWord(row)});
        }
    }
    if(entryName){
        std::wstring text;
        status=shaderDisassemblyText(dxil,text);if(FAILED(status))return status;
        if(text.size()>INT_MAX)return E_INVALIDARG;
        const auto length=WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.data(),int(text.size()),nullptr,0,nullptr,nullptr);
        if(length<=0)return E_INVALIDARG;
        std::string utf8(length,'\0');
        if(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,text.data(),int(text.size()),utf8.data(),length,nullptr,nullptr)!=length||
            !shaderEntryPointName(utf8,*entryName))return E_INVALIDARG;
    }
    return S_OK;
}

bool shaderAttachmentOutputs(const void *dxil,UINT bytes,std::uint32_t &outputs)
{
    outputs=0;const std::uint8_t *part=nullptr;std::size_t length=0;
    if(!containerPart(static_cast<const std::uint8_t *>(dxil),bytes,0x3147534fu,part,length)||length<8)return false;
    const auto count=readWord(part),first=readWord(part+4);
    if(first<8||first>length||count>(length-first)/32)return false;
    for(std::uint32_t i=0;i<count;++i){
        const auto kind=readWord(part+first+32*i+12);
        if(kind==65||kind==67||kind==68)outputs|=FragmentOmitDepth;
        else if(kind==69)outputs|=FragmentOmitStencil;
    }
    return true;
}

void shaderNullInputLayout(const std::vector<std::uint8_t> &vertex,GraphicsPipelineDescription &wire)
{
    std::vector<SignatureField> inputs;
    if(wire.elementCount||!signature(vertex,0x31475349u,inputs))return;
    constexpr DXGI_FORMAT formats[]={DXGI_FORMAT_R32G32B32A32_UINT,DXGI_FORMAT_R32G32B32A32_SINT,DXGI_FORMAT_R32G32B32A32_FLOAT};
    for(const auto &input:inputs){
        if(input.systemValue)continue;
        if(wire.elementCount==VertexInputElements){wire.elementCount=0;return;}
        wire.elements[wire.elementCount++]={0,0,static_cast<std::uint32_t>(formats[input.component-1]),
            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0,input.reg};
    }
}

HRESULT shaderLegacyVertexOutputs(const std::vector<std::uint8_t> &vertex,const std::vector<std::uint8_t> &fragment,
    std::vector<std::uint8_t> &variant)
{
    std::vector<SignatureField> outputs,inputs;
    if(!signature(vertex,0x3147534fu,outputs)||!signature(fragment,0x31475349u,inputs))return S_FALSE;
    std::string registers;
    for(const auto &input:inputs){
        if(input.systemValue||input.minPrecision)continue;
        const auto output=std::find_if(outputs.begin(),outputs.end(),[&](const auto &field){
            return !field.systemValue&&!field.minPrecision&&field.reg==input.reg&&field.mask==input.mask&&
                field.index==input.index&&sameName(field.name,input.name);
        });
        if(output==outputs.end()||output->component==input.component)continue;
        if(registers.empty())registers.resize(128);
        unsigned col=0;
        while(!(input.mask&(1u<<col)))++col;
        registers[input.reg*4+col]=static_cast<char>(input.component);
    }
    if(registers.empty())return S_FALSE;
    UINT flags=0;
    return shaderModuleVariant(vertex.data(),static_cast<UINT>(vertex.size()),ShaderStage::Vertex,variant,flags,
        ModuleVariant::IntegerAttachment,0,nullptr,registers)?S_OK:E_NOTIMPL;
}

HRESULT shaderIntegerAttachmentVariant(const std::vector<std::uint8_t> &dxil,const GraphicsPipelineDescription &description,
    std::vector<std::uint8_t> &variant,bool legacyRegisterOutput)
{
    variant.clear();
    if(description.colorCount>8)return E_INVALIDARG;
    std::uint32_t types=0,narrowSigned=0;
    for(unsigned i=0;i<description.colorCount;++i){
        switch(description.colorFormats[i]){
        case DXGI_FORMAT_R32_UINT:case DXGI_FORMAT_R32G32_UINT:case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32A32_UINT:types|=1u<<(2*i);break;
        case DXGI_FORMAT_R8_SINT:case DXGI_FORMAT_R8G8_SINT:case DXGI_FORMAT_R8G8B8A8_SINT:
            narrowSigned|=1u<<(2*i);types|=2u<<(2*i);break;
        case DXGI_FORMAT_R16_SINT:case DXGI_FORMAT_R16G16_SINT:case DXGI_FORMAT_R16G16B16A16_SINT:
            narrowSigned|=2u<<(2*i);types|=2u<<(2*i);break;
        case DXGI_FORMAT_R32_SINT:case DXGI_FORMAT_R32G32_SINT:case DXGI_FORMAT_R32G32B32_SINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:types|=2u<<(2*i);break;
        default:break;
        }
    }
    if(!types)return S_FALSE;
    const std::uint8_t *part=nullptr;std::size_t length=0;
    if(!containerPart(dxil,0x3147534fu,part,length)||length<8)return S_FALSE;
    const auto count=readWord(part),first=readWord(part+4);
    if(first<8||first>length||count>(length-first)/32)return E_INVALIDARG;
    std::uint32_t mismatch=0,signedWidths=0;
    for(std::uint32_t i=0;i<count;++i){
        const auto *row=part+first+32*i;
        if(readWord(row+12)!=D3D_NAME_TARGET)continue;
        const auto slot=readWord(row+8),component=readWord(row+16),precision=readWord(row+28);
        if(slot>=8)return E_INVALIDARG;
        const auto type=(types>>(2*slot))&3u;
        if(type&&((component==1||component==2)||(legacyRegisterOutput&&component==3))&&!precision){
            if(type!=component)mismatch|=type<<(2*slot);
            signedWidths|=narrowSigned&(3u<<(2*slot));
        }
    }
    if(!mismatch&&!signedWidths)return S_FALSE;
    UINT flags=0;
    return shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Fragment,variant,flags,
        ModuleVariant::IntegerAttachment,mismatch|(signedWidths<<16))?S_OK:E_NOTIMPL;
}

HRESULT shaderFramebufferLogicVariant(const std::vector<std::uint8_t> &dxil,
    const GraphicsPipelineDescription &description,std::vector<std::uint8_t> &variant)
{
    variant.clear();
    if(!description.colorCount||description.colorCount>8||description.sampleCount!=1||
        description.blend.independent||!description.blend.targets[0].logicEnabled)return S_FALSE;
    const auto operation=description.blend.targets[0].logicOp;
    if(operation>D3D12_LOGIC_OP_OR_INVERTED)return E_INVALIDARG;
    std::string widths(8*4,'\0');
    bool packed=false;
    for(unsigned i=0;i<description.colorCount;++i){
        std::array<unsigned,4> bits{};
        switch(description.colorFormats[i]){
        case DXGI_FORMAT_UNKNOWN:continue;
        case DXGI_FORMAT_R32G32B32A32_UINT:bits={32,32,32,32};break;
        case DXGI_FORMAT_R32G32B32_UINT:bits={32,32,32,0};break;
        case DXGI_FORMAT_R16G16B16A16_UINT:bits={16,16,16,16};break;
        case DXGI_FORMAT_R32G32_UINT:bits={32,32,0,0};break;
        case DXGI_FORMAT_R10G10B10A2_UINT:bits={10,10,10,2};packed=true;break;
        case DXGI_FORMAT_R8G8B8A8_UINT:bits={8,8,8,8};break;
        case DXGI_FORMAT_R16G16_UINT:bits={16,16,0,0};break;
        case DXGI_FORMAT_R32_UINT:bits={32,0,0,0};break;
        case DXGI_FORMAT_R8G8_UINT:bits={8,8,0,0};break;
        case DXGI_FORMAT_R16_UINT:bits={16,0,0,0};break;
        case DXGI_FORMAT_R8_UINT:bits={8,0,0,0};break;
        default:return S_FALSE;
        }
        for(unsigned c=0;c<4;++c)widths[i*4+c]=static_cast<char>(bits[c]);
    }
    if(!packed)return S_FALSE;
    UINT flags=0;
    return shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Fragment,
        variant,flags,ModuleVariant::FramebufferLogic,operation,nullptr,widths)?S_OK:E_NOTIMPL;
}

std::uint32_t shaderTessellationOutputPrimitive(const std::vector<std::uint8_t> &hull,std::uint32_t *domain)
{
    const std::uint8_t *psv=nullptr;std::size_t psvBytes=0;
    if(!containerPart(hull,0x30565350u,psv,psvBytes)||psvBytes<20||readWord(psv)<16||
        readWord(psv)>psvBytes-4)return 0;
    if(domain)*domain=readWord(psv+12);
    return readWord(psv+16);
}
namespace {
bool signatureSystemValue(const std::vector<std::uint8_t> &bytes,std::uint32_t kind,std::uint32_t value,std::uint32_t stream=UINT32_MAX)
{
    const std::uint8_t *p=nullptr;std::size_t size=0;
    if(!containerPart(bytes,kind,p,size)||size<8)return false;
    const auto count=readWord(p),first=readWord(p+4);
    if(first<8||first>size||count>(size-first)/32)return false;
    for(std::uint32_t i=0;i<count;++i){
        const auto *row=p+first+32*i;
        if(readWord(row+12)==value&&(stream==UINT32_MAX||readWord(row)==stream))return true;
    }
    return false;
}
bool signatureSemanticName(const std::vector<std::uint8_t> &bytes,std::uint32_t kind,std::string_view semantic)
{
    const std::uint8_t *p=nullptr;std::size_t size=0;
    if(!containerPart(bytes,kind,p,size)||size<8)return false;
    const auto count=readWord(p),first=readWord(p+4);
    if(first<8||first>size||count>(size-first)/32)return false;
    for(std::uint32_t i=0;i<count;++i){
        const auto nameOffset=readWord(p+first+32*i+4);
        if(nameOffset>=size)return false;
        const auto *name=reinterpret_cast<const char *>(p+nameOffset);
        const auto *end=static_cast<const char *>(std::memchr(name,0,size-nameOffset));
        if(!end)return false;
        if(sameName(std::string_view(name,end-name),semantic))return true;
    }
    return false;
}
void appendLineClip(std::string &source,bool depthClip,const std::vector<std::string> &clipPlanes)
{
    source+="if (any(isnan(a)) || any(isnan(b)) || any(isinf(a)) || any(isinf(b))) return;\n"
        "float lo=0, hi=1;\n";
    const auto clip=[&](const std::string &a,const std::string &b){
        source+="{float da="+a+", db="+b+"; if(da<0 && db<0) return; "
            "if(da<0) lo=max(lo,da/(da-db)); else if(db<0) hi=min(hi,da/(da-db)); }\n";
    };
    clip("a.w+a.x","b.w+b.x");clip("a.w-a.x","b.w-b.x");
    clip("a.w+a.y","b.w+b.y");clip("a.w-a.y","b.w-b.y");
    if(depthClip){clip("a.z","b.z");clip("a.w-a.z","b.w-b.z");}
    for(const auto &plane:clipPlanes)clip("("+plane+").x","("+plane+").y");
    source+="if(lo>=hi) return; float4 p=lerp(a,b,lo), q=lerp(a,b,hi);\n"
        "if(p.w<=0 || q.w<=0) return;\n";
}

void appendForcedRasterCoverage(std::string &source,std::string_view position,std::string_view viewport,
    const std::string &interpolants,const std::vector<std::string> &clipPlanes,bool point,bool line,float lineWidth,
    bool depthClip,bool primitiveId,bool sampleFrequency,bool conservative,bool frontCCW,bool drawableProjection,bool deferredOutput)
{
    const ForcedRasterClipLayout layout(conservative?0u:static_cast<unsigned>(clipPlanes.size()),point||line);
    const auto maxVertices=std::to_string(layout.vertices);
    const auto canonical=depthClip?ForcedRasterCanonicalPlanes:ForcedRasterCanonicalPlanes-2;
    if(point){
        source+="float4 originalPoint=v[0]."+std::string(position)+";\n"
            "if(any(isnan(originalPoint))||any(isinf(originalPoint))||!(originalPoint.w>0))return;\n";
        source+="[unroll] for(uint plane=0;plane<"+std::to_string(canonical)+";++plane)"
            "if(asbClipDistance(originalPoint,plane)<0)return;\n";
        for(const auto &plane:clipPlanes)source+="if(!("+plane+">=0))return;\n";
    }else if(line){
        source+="float4 a=v[0]."+std::string(position)+", b=v[1]."+std::string(position)+";\n";
        appendLineClip(source,depthClip,clipPlanes);
    }else{
    source+="float4 original[3]={v[0]."+std::string(position)+",v[1]."+std::string(position)+",v[2]."+std::string(position)+"};\n"
        "if(any(isnan(original[0]))||any(isnan(original[1]))||any(isnan(original[2]))||"
        "any(isinf(original[0]))||any(isinf(original[1]))||any(isinf(original[2])))return;\n";
    source+="const uint capacity="+maxVertices+"; ASB_ClipVertex clipped[capacity], scratch[capacity];\n";
    source+=R"hlsl(
[unroll] for(uint vtx=0;vtx<3;++vtx){
    clipped[vtx].clip=original[vtx];
    clipped[vtx].weights=float3(vtx==0,vtx==1,vtx==2);
}
uint count=3;
)hlsl";
    const auto canonicalText=std::to_string(canonical);
    if(!conservative&&!clipPlanes.empty()){
        source+="float3 userPlanes["+std::to_string(clipPlanes.size())+"]={";
        for(std::size_t i=0;i<clipPlanes.size();++i){if(i)source+=",";source+=clipPlanes[i];}
        source+="};\n";
    }
    const auto distance=[&](const char *vertex){
        const auto fixed="asbClipDistance("+std::string(vertex)+".clip,plane)";
        return conservative||clipPlanes.empty()?fixed:"(plane<"+canonicalText+"?"+fixed+":dot("+vertex+
            ".weights,userPlanes[max(plane,"+canonicalText+")-"+canonicalText+"]))";
    };
    source+="[loop] for(uint plane=0;plane<"+std::to_string(canonical+(conservative?0u:clipPlanes.size()))+";++plane){\n";
    source+=R"hlsl(
    uint written=0;
    ASB_ClipVertex a=clipped[count-1];
)hlsl";
    source+="float da="+distance("a")+";\n";
    source+=R"hlsl(
    [loop] for(uint next=0;next<count;++next){
        ASB_ClipVertex b=clipped[next];
)hlsl";
    source+="float db="+distance("b")+";\n";
    source+=R"hlsl(
        if((da<0 && db>0)||(da>0 && db<0)){
            float t=da/(da-db);
            ASB_ClipVertex intersection;
            intersection.clip=lerp(a.clip,b.clip,t);
            intersection.weights=lerp(a.weights,b.weights,t);
            if(written>=capacity)return;
            scratch[written++]=intersection;
        }
        if(db>=0){
            if(written>=capacity)return;
            scratch[written++]=b;
        }
        a=b;da=db;
    }
    )hlsl";
    source+=conservative?"if(!written)return;\n":"if(written<3)return;\n";
    source+=R"hlsl(
    count=written;
    [loop] for(uint copy=0;copy<count;++copy)clipped[copy]=scratch[copy];
}
)hlsl";
    }
    source+="uint viewport="+(viewport.empty()?std::string("0"):"v[0]."+std::string(viewport))+";\n";
    source+="int2 screen["+maxVertices+"];\n";
    source+=R"hlsl(
if(viewport>=16)viewport=0;
float2 extent=asbViewports[viewport].xy*float2(1,-1);
if(any(extent==0))return;
float2 origin=asbViewports[viewport].zw+asbViewports[viewport].xy*0.5f;
float2 depthRange=asbViewportDepth[viewport].xy;
)hlsl";
    if(point)source+=R"hlsl(
precise float pointReciprocal=1.0f/originalPoint.w;
float2 rasterPoint=origin+originalPoint.xy*pointReciprocal*extent*0.5f;
int2 lower=int2(round((rasterPoint-0.5f)*256.0f)),upper=lower+256;
screen[0]=lower;
screen[1]=int2(upper.x,lower.y);
screen[2]=upper;
screen[3]=int2(lower.x,upper.y);
uint count=4;
int64_t area=1;
)hlsl";
    else if(line){
        source+=R"hlsl(
precise float2 reciprocalEnds=1.0f/float2(p.w,q.w);
float2 pScreen=origin+p.xy*reciprocalEnds.x*extent*0.5f;
float2 qScreen=origin+q.xy*reciprocalEnds.y*extent*0.5f;
float2 axial=qScreen-pScreen;
float length2=dot(axial,axial);
if(!(length2>0))return;
)hlsl";
        source+="float2 halfWidth=float2(-axial.y,axial.x)*rsqrt(length2)*("+std::to_string(lineWidth)+"*0.5f);\n";
        source+=R"hlsl(
screen[0]=int2(round((pScreen-halfWidth)*256.0f));
screen[1]=int2(round((qScreen-halfWidth)*256.0f));
screen[2]=int2(round((qScreen+halfWidth)*256.0f));
screen[3]=int2(round((pScreen+halfWidth)*256.0f));
int2 lower=min(min(screen[0],screen[1]),min(screen[2],screen[3]));
int2 upper=max(max(screen[0],screen[1]),max(screen[2],screen[3]));
uint count=4;
int64_t area=0;
[unroll] for(uint edge=0;edge<4;++edge)area+=asbCross(screen[edge],screen[(edge+1)%4]);
if(!area)return;
pScreen=(float2(screen[0])+float2(screen[3]))/512.0f;
qScreen=(float2(screen[1])+float2(screen[2]))/512.0f;
axial=qScreen-pScreen;
length2=dot(axial,axial);
if(!(length2>0))return;
)hlsl";
    }else source+=R"hlsl(
uint projected=0;
int2 lower=int2(0,0),upper=int2(0,0);
[loop] for(uint vertexIndex=0;vertexIndex<count;++vertexIndex){
    ASB_ClipVertex vtx=clipped[vertexIndex];
    if(!(vtx.clip.w>0))continue;
    float2 pixel=origin+vtx.clip.xy/vtx.clip.w*extent*0.5f;
    int2 grid=int2(round(pixel*256.0f));
    screen[projected]=grid;
    clipped[projected]=vtx;
    lower=projected?min(lower,grid):grid;
    upper=projected?max(upper,grid):grid;
    ++projected;
}
count=projected;
)hlsl";
    if(!point&&!line){
        source+=conservative?"if(!count)return;\n":"if(count<3)return;\n";
        source+=R"hlsl(
int64_t area=0;
[loop] for(uint edge=0;edge<count;++edge)
    area+=asbCross(screen[edge],screen[(edge+1)%count]);
 )hlsl";
        if(!conservative)source+="if(!area)return;\n";
        source+=R"hlsl(
uint i1=0,i2=0;
int64_t best=0;
[loop] for(uint first=1;first<count;++first)
    [loop] for(uint second=first+1;second<count;++second){
        int64_t a=asbCross(screen[first]-screen[0],screen[second]-screen[0]);
        if(a<0)a=-a;
        if(a>best){best=a;i1=first;i2=second;}
    }
 )hlsl";
        source+=conservative?"bool degenerate=!best;\n":"if(!best)return;\n";
        source+=R"hlsl(
float2 a=float2(screen[0])/256.0f,b=float2(screen[i1])/256.0f,c=float2(screen[i2])/256.0f;
float2 ab=b-a,ac=c-a;
float det=ab.x*ac.y-ab.y*ac.x;
precise float3 reciprocalW=1.0f/float3(clipped[0].clip.w,clipped[i1].clip.w,clipped[i2].clip.w);
float3 clipZ=float3(clipped[0].clip.z,clipped[i1].clip.z,clipped[i2].clip.z);
float3 originalW=float3(original[0].w,original[1].w,original[2].w);
)hlsl";
        if(conservative)source+="if(degenerate){det=1.0f; ab=ac=0.0f;}\n";
    }
    if(point)source+=R"hlsl(
precise float viewportDepth=depthRange.x+originalPoint.z*pointReciprocal*(depthRange.y-depthRange.x);
float3 depthPlane=float3(viewportDepth,0,0);
float3 reciprocalPlane=float3(pointReciprocal,0,0);
)hlsl";
    else if(line)source+=R"hlsl(
precise float2 gradient=axial/length2;
precise float startU=dot(float2(screen[0])/256.0f-pScreen,gradient);
precise float2 projectedDepth=float2(p.z,q.z)*reciprocalEnds;
precise float depthDelta=projectedDepth.y-projectedDepth.x;
precise float recipDelta=reciprocalEnds.y-reciprocalEnds.x;
precise float depthExtent=depthRange.y-depthRange.x;
precise float3 depthPlane=float3(depthRange.x+(projectedDepth.x+startU*depthDelta)*depthExtent,gradient*depthDelta*depthExtent);
precise float3 reciprocalPlane=float3(reciprocalEnds.x+startU*recipDelta,gradient*recipDelta);
)hlsl";
    else source+=R"hlsl(
precise float2 uGradient=float2(ac.y,-ac.x)/det;
precise float2 vGradient=float2(-ab.y,ab.x)/det;
precise float3 projectedDepth=clipZ*reciprocalW;
precise float2 depthDelta=projectedDepth.yz-projectedDepth.xx;
precise float2 recipDelta=reciprocalW.yz-reciprocalW.xx;
precise float depthExtent=depthRange.y-depthRange.x;
precise float3 depthPlane=float3(depthRange.x+projectedDepth.x*depthExtent,(uGradient*depthDelta.x+vGradient*depthDelta.y)*depthExtent);
precise float3 reciprocalPlane=float3(reciprocalW.x,uGradient*recipDelta.x+vGradient*recipDelta.y);
)hlsl";
    if(conservative)source+=R"hlsl(
if(degenerate){
    precise float w=original[0].w!=0.0f?original[0].w:clipped[0].clip.w;
    precise float z=original[0].w!=0.0f?original[0].z:clipped[0].clip.z;
    depthPlane=float3(depthRange.x+(z/w)*depthExtent,0,0);
    reciprocalPlane=float3(1.0f/w,0,0);
}
if(asbConservativeDepthBias.x!=0.0f||asbConservativeDepthBias.y!=0.0f){
    precise float unit=asbConservativeDepthBias.w;
    if(unit==0.0f){
        precise float maximum=0.0f;
        [loop] for(uint i=0;i<count;++i){
            precise float z=depthRange.x+(clipped[i].clip.z/clipped[i].clip.w)*depthExtent;
            maximum=max(maximum,abs(z));
        }
        uint exponent=max(1u,(asuint(maximum)>>23)&255u);
        unit=exponent>23u?asfloat((exponent-23u)<<23):asfloat(1u<<(exponent-1u));
    }
    precise float bias=asbConservativeDepthBias.x!=0.0f?asbConservativeDepthBias.x*unit:0.0f;
    if(asbConservativeDepthBias.y!=0.0f)
        bias+=asbConservativeDepthBias.y*max(abs(depthPlane.y),abs(depthPlane.z));
    if(asbConservativeDepthBias.z>0.0f)bias=min(bias,asbConservativeDepthBias.z);
    else if(asbConservativeDepthBias.z<0.0f)bias=max(bias,asbConservativeDepthBias.z);
    depthPlane.x+=bias;
}
)hlsl";
    if(conservative)for(unsigned i=0;i<clipPlanes.size();++i){
        const auto index=std::to_string(i);
        source+="float3 clipDistance"+index+"="+clipPlanes[i]+";\n";
        source+="precise float3 clipNumerator"+index+"=float3(dot(clipped[0].weights,clipDistance"+index+
            "),dot(clipped[i1].weights,clipDistance"+index+"),dot(clipped[i2].weights,clipDistance"+index+"))*reciprocalW;\n";
        source+="precise float2 clipDelta"+index+"=clipNumerator"+index+".yz-clipNumerator"+index+".xx;\n";
        source+="float3 clipPlane"+index+"=float3(clipNumerator"+index+".x,uGradient*clipDelta"+index+
            ".x+vGradient*clipDelta"+index+".y);\n";
        source+="if(degenerate)clipPlane"+index+"=float3(clipDistance"+index+".x*reciprocalPlane.x,0,0);\n";
    }
    source+=R"hlsl(
float2 low=float2(lower>>8)-1.0f,high=float2((upper+255)>>8)+1.0f;
)hlsl";
    if(drawableProjection)source+=R"hlsl(
float2 drawable=asbViewportDepth[viewport].zw;
if(any(drawable<=0))return;
low=max(low,0.0f); high=min(high,drawable);
if(any(high<=low))return;
)hlsl";
    if(sampleFrequency)source+="[unroll] for(uint bank=0;bank<"+
        std::to_string(projectedRasterSamples/projectedNativeSampleGroup)+";++bank){\n";
    if(conservative){
        source+="[unroll] for(uint corner=0;corner<3;++corner){\n";
        source+=std::string("uint ordered=")+(frontCCW?"(area>=0)":"(area>0)")+"?corner:(corner?3-corner:0);\n";
        source+="float2 pixel=low+2.0f*(high-low)*float2(ordered==1,ordered==2);\n";
    }else source+=R"hlsl(
[unroll] for(uint corner=0;corner<4;++corner){
    uint ordered=(area>0)?corner:(corner^1);
    float2 pixel=float2((ordered&1)?high.x:low.x,(ordered&2)?high.y:low.y);
)hlsl";
    if(point)source+=R"hlsl(
    float reciprocal=pointReciprocal;
)hlsl";
    else if(line)source+=R"hlsl(
    float u=dot(pixel-pScreen,axial)/length2;
    float2 nativeWeights=float2(1.0f-u,u)*reciprocalEnds;
    float2 homogeneous=float2(dot(nativeWeights,float2(1.0f-lo,1.0f-hi)),
        dot(nativeWeights,float2(lo,hi)));
    float2 affine=homogeneous*float2(a.w,b.w);
)hlsl";
    else source+=R"hlsl(
    float2 local=pixel-a;
    float u=(local.x*ac.y-local.y*ac.x)/det;
    float vWeight=(ab.x*local.y-ab.y*local.x)/det;
    float3 nativeWeights=float3(1.0f-u-vWeight,u,vWeight)*reciprocalW;
    float3 homogeneous=nativeWeights.x*clipped[0].weights+
        nativeWeights.y*clipped[i1].weights+nativeWeights.z*clipped[i2].weights;
    float3 affine=homogeneous*originalW;
)hlsl";
    if(conservative)source+=R"hlsl(
if(degenerate){homogeneous=float3(reciprocalPlane.x,0,0);affine=float3(1,0,0);}
)hlsl";
    source+=deferredOutput?"ASB_Output o=(ASB_Output)0;\n":"ASB_Output o;\n";
    source+=interpolants;
    if(conservative){
        source+="float z=depthExtent!=0.0f?(depthPlane.x+dot(depthPlane.yz,pixel-a)-depthRange.x)/depthExtent:0.5f;\n";
        source+="o."+std::string(position)+"=float4("+
            (drawableProjection?std::string("pixel/drawable*float2(1,-1)+float2(-1,1)"):
                std::string("(pixel-origin)*2.0f/extent*asbViewportDepth[viewport].zw"))+",z,1.0f);\n";
    }
    else source+="o."+std::string(position)+"=float4((pixel-origin)*2.0f/extent,0.5f,1.0f);\n";
    source+="o.asbDepthPlane=depthPlane; o.asbReciprocalPlane=reciprocalPlane;\n";
    for(unsigned row=0;row<layout.rows;++row){
        const auto fields=std::min(4u,layout.components+unsigned(sampleFrequency)-row*4);
        source+="o.asbClipPolygon"+std::to_string(row)+"=int"+std::to_string(fields)+"(";
        for(unsigned field=0;field<fields;++field){
            const auto element=row*4+field;
            if(field)source+=",";
            if(element==2*layout.vertices)source+="int(count)";
            else if(element==layout.components)source+="int(bank*"+std::to_string(projectedNativeSampleGroup)+")";
            else{
                const auto index=std::to_string(element/2);
                source+="(count>"+index+"?screen["+index+"]."+std::string(element%2?"y":"x")+":0)";
            }
        }
        source+=");\n";
    }
    if(conservative)for(unsigned row=0;row<(3*clipPlanes.size()+3)/4;++row){
        const auto columns=std::min<unsigned>(4,static_cast<unsigned>(3*clipPlanes.size())-row*4);
        source+="o.asbClipPlane"+std::to_string(row)+"="+(columns==1?std::string(""):"float"+std::to_string(columns))+"(";
        for(unsigned column=0;column<columns;++column){
            if(column)source+=",";
            const auto element=row*4+column;
            source+="clipPlane"+std::to_string(element/3)+"["+std::to_string(element%3)+"]";
        }
        source+=");\n";
    }
    if(primitiveId)source+="o.asbPrimitive=primitive;\n";
    if(deferredOutput)source+=sampleFrequency?"asbProjectedOutputs[bank*3+corner]=o;\n}\n":"asbProjectedOutputs[corner]=o;\n}\n";
    else source+="s.Append(o);\n}\ns.RestartStrip();\n";
    if(sampleFrequency)source+="}\n";
}

std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> compileGeneratedShader(CreateInstance factory,
    std::string_view source,const std::wstring &profile,bool validate,bool native16=false,bool optimizedPacking=false)
{
    const auto compile=[&]()->std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> {
        IDxcCompiler3 *raw=nullptr;auto status=factory(CLSID_DxcCompiler,IID_PPV_ARGS(&raw));
        std::unique_ptr<IDxcCompiler3,ReleaseCom<IDxcCompiler3>> compiler(raw);
        if(FAILED(status)||!compiler)return {};
        const DxcBuffer inputBuffer{source.data(),source.size(),DXC_CP_UTF8};
        std::vector<LPCWSTR> args={L"-T",profile.c_str(),L"-E",L"main",L"-O3"};
        if(native16)args.push_back(L"-enable-16bit-types");
        if(optimizedPacking)args.push_back(L"-pack-optimized");
        if(!validate)args.push_back(L"-Vd");
        IDxcResult *resultRaw=nullptr;status=compiler->Compile(&inputBuffer,args.data(),static_cast<UINT>(args.size()),
            nullptr,IID_PPV_ARGS(&resultRaw));
        std::unique_ptr<IDxcResult,ReleaseCom<IDxcResult>> result(resultRaw);
        if(FAILED(status)||!result||FAILED(result->GetStatus(&status))||FAILED(status))return {};
        IDxcBlob *blobRaw=nullptr;status=result->GetOutput(DXC_OUT_OBJECT,IID_PPV_ARGS(&blobRaw),nullptr);
        std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> blob(blobRaw);
        if(FAILED(status)||!blob||!blob->GetBufferSize()||blob->GetBufferSize()>maxShaderBytes)return {};
        return blob;
    };
    if(source.size()>UINT_MAX)return compile();
    std::string key;
    try{
        const auto options=(validate?1u:0u)|(native16?2u:0u)|(optimizedPacking?4u:0u);
        const auto target=std::string_view(reinterpret_cast<const char *>(profile.data()),profile.size()*sizeof(wchar_t));
        key=shaderVariantCacheKey(source.data(),static_cast<UINT>(source.size()),ShaderStage::Vertex,
            ModuleVariant::GeneratedSource,options,nullptr,nullptr,nullptr,target);
    }catch(const std::bad_alloc &){return compile();}
    std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> compiled;
    std::vector<std::uint8_t> bytes;
    UINT flags=0;bool mipFallback=false,validated=false;
    const auto run=[&](bool *reusable=nullptr){
        compiled=compile();
        if(!compiled){if(reusable)*reusable=false;return false;}
        try{
            const auto *data=static_cast<const std::uint8_t *>(compiled->GetBufferPointer());
            bytes.assign(data,data+compiled->GetBufferSize());
            if(reusable)*reusable=true;
        }catch(const std::bad_alloc &){if(reusable)*reusable=false;}
        validated=validate;
        return true;
    };
    if(!cachedShaderVariant(key,ModuleVariant::GeneratedSource,static_cast<UINT>(source.size()),
        bytes,flags,nullptr,mipFallback,validated,true,run))return {};
    if(compiled)return compiled;
    if(bytes.empty()||bytes.size()>UINT_MAX)return compile();
    IDxcUtils *utilsRaw=nullptr;auto status=factory(CLSID_DxcUtils,IID_PPV_ARGS(&utilsRaw));
    std::unique_ptr<IDxcUtils,ReleaseCom<IDxcUtils>> utils(utilsRaw);
    if(FAILED(status)||!utils)return compile();
    IDxcBlobEncoding *raw=nullptr;
    status=utils->CreateBlob(bytes.data(),static_cast<UINT>(bytes.size()),DXC_CP_ACP,&raw);
    if(FAILED(status)||!raw){if(raw)raw->Release();return compile();}
    return std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>>(raw);
}

struct ConservativeStreamCapture {
    std::size_t field=0;
    std::uint32_t mask=0;
    std::string semantic;
    SignatureField output{};
};

bool conservativeStreamCapturePlan(const StreamOutputWire &wire,const std::vector<SignatureField> &fields,
    const std::vector<std::uint8_t> &producer,const std::vector<std::uint8_t> *fragment,
    std::vector<ConservativeStreamCapture> &captures)
{
    if(!wire.count||wire.count>std::size(wire.entries)||wire.rasterizedStream!=0)return false;
    std::vector<std::uint32_t> masks(fields.size());
    for(unsigned i=0;i<wire.count;++i){
        const auto &entry=wire.entries[i];unsigned covered=0;
        if(entry.stream||entry.slot>=4||entry.reg>=32||!entry.mask||entry.mask>15)return false;
        for(std::size_t f=0;f<fields.size();++f){
            const auto &field=fields[f];
            if(field.reg!=entry.reg)continue;
            const auto mask=field.mask&entry.mask;
            if(covered&mask)return false;
            masks[f]|=mask;covered|=mask;
        }
        if(covered!=entry.mask)return false;
    }
    for(std::size_t i=0;i<fields.size();++i)if(masks[i]){
        auto name="ASB_SO_RAW_"+std::to_string(i)+"X";
        while(signatureSemanticName(producer,0x3147534fu,name)||
            (fragment&&signatureSemanticName(*fragment,0x31475349u,name)))name+="X";
        captures.push_back({i,masks[i],std::move(name),{}});
    }
    return !captures.empty();
}

bool projectConservativeStreamOutput(StreamOutputWire &wire,const std::vector<SignatureField> &fields,
    const std::vector<ConservativeStreamCapture> &captures,const std::vector<SignatureField> &outputFields)
{
    StreamOutputWire projected=wire;
    projected.count=0;projected.signatureCount=0;
    std::memset(projected.entries,0,sizeof(projected.entries));
    std::memset(projected.signature,0,sizeof(projected.signature));
    if(outputFields.size()>std::size(projected.signature))return false;
    for(const auto &field:outputFields)
        projected.signature[projected.signatureCount++]={field.systemValue,field.reg,field.mask,field.stream};
    for(unsigned i=0;i<wire.count;++i){
        const auto &entry=wire.entries[i];
        StreamOutputEntryWire segment{};bool active=false;
        unsigned last=0;
        const auto flush=[&](){
            if(!active)return true;
            if(projected.count>=std::size(projected.entries))return false;
            projected.entries[projected.count++]=segment;active=false;return true;
        };
        for(unsigned bit=0;bit<4;++bit)if(entry.mask&(1u<<bit)){
            const auto capture=std::find_if(captures.begin(),captures.end(),[&](const auto &c){
                return fields[c.field].reg==entry.reg&&(c.mask&(1u<<bit));
            });
            if(capture==captures.end())return false;
            unsigned ordinal=0;for(unsigned b=0;b<bit;++b)ordinal+=(capture->mask>>b)&1u;
            unsigned target=0;
            for(;target<4;++target)if(capture->output.mask&(1u<<target)){
                if(!ordinal)break;--ordinal;
            }
            if(target>=4)return false;
            if(active&&(segment.reg!=capture->output.reg||target!=last+1)&&!flush())return false;
            if(!active){segment={entry.stream,entry.slot,capture->output.reg,0};active=true;}
            segment.mask|=1u<<target;last=target;
        }
        if(!flush())return false;
    }
    if(!projected.count)return false;
    wire=projected;return true;
}

bool geometryStreamVariant(const std::vector<std::uint8_t> &producer,std::uint32_t primitive,
    std::string_view cullSemantic,const std::vector<std::uint8_t> *fragment,std::vector<std::uint8_t> &geometry,
    std::string_view clipSemantic={},const std::vector<std::uint32_t> *producerOrder=nullptr,ShaderOutputWire *validity=nullptr,std::uint32_t pointDomain=0,
    std::vector<RasterInputProjection> *rasterInputs=nullptr,const std::vector<RasterInputInterpolation> *rasterInterpolation=nullptr,
    bool lineExpansion=false,bool depthClip=true,float lineWidth=1.0f,std::string_view lineSemantic={},
    std::string_view coverageSemantic={},bool sampleFrequency=false,unsigned applicationClipPlanes=0,bool applicationGeometry=false,bool conservative=false,bool frontCCW=false,bool drawableProjection=false,
    StreamOutputWire *projectedStreamOutput=nullptr,bool fixedCapture=false,RasterSidecarPlan *sidecar=nullptr)
{
    geometry.clear();
    if(sidecar){*sidecar={};sidecar->keySemantic=std::string(coverageSemantic)+"_KEY";}
    const bool cull=!cullSemantic.empty(),forcedCoverage=!coverageSemantic.empty();
    const bool deferred=projectedStreamOutput||fixedCapture||sidecar;
    const bool adjacency=primitive==6||primitive==7;
    const bool point=primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT,line=primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE||primitive==6;
    if(adjacency&&(cull||validity||rasterInputs||lineExpansion||forcedCoverage||deferred||applicationGeometry))return false;
    const ForcedRasterClipLayout layout(conservative?0u:applicationClipPlanes,point||line);
    std::vector<std::string> coveragePlanes;
    if((cull&&validity)||(rasterInputs&&(validity||!rasterInterpolation||(!conservative&&(cull||(primitive!=3&&!line)))))||
        (lineExpansion&&(cull||validity||rasterInputs||primitive!=2||!rasterInterpolation))||
        (forcedCoverage&&(lineExpansion||validity||(rasterInputs&&!conservative)||(!point&&!line&&primitive!=3&&primitive!=4)||!rasterInterpolation))||
        (sampleFrequency&&!forcedCoverage)||(drawableProjection&&(!forcedCoverage||!conservative))||
        (deferred&&(!conservative||!forcedCoverage||point||line))||
        (sidecar&&(!fixedCapture||projectedStreamOutput||applicationGeometry||validity)))return false;
    if(validity)*validity={};
    const char *input=nullptr,*stream=nullptr;unsigned vertices=0;
    switch(primitive){
    case 1:input="point";stream="PointStream";vertices=1;break;
    case 2:input="line";stream="LineStream";vertices=2;break;
    case 3:case 4:input="triangle";stream="TriangleStream";vertices=3;break;
    case 6:input="lineadj";stream="LineStream";vertices=2;break;
    case 7:input="triangleadj";stream="TriangleStream";vertices=3;break;
    default:return false;
    }
    std::vector<SignatureField> fields;
    if(!signature(producer,0x3147534fu,fields,false,applicationGeometry,conservative))return false;
    const bool tessellatedPoints=pointDomain!=0;
    if(tessellatedPoints){
        if(pointDomain>3||primitive!=(pointDomain==1?2u:3u)||fields.empty()||!sameName(fields.back().name,"ASB_TESS_LOCATION")||
            fields.back().component!=3||fields.back().mask!=3||fields.back().index)return false;
        stream="PointStream";
    }
    std::string validityName="ASB_SO_VALID";
    if(validity)while(signatureSemanticName(producer,0x3147534fu,validityName))validityName+="X";
    if(producerOrder&&!applicationGeometry&&!orderSignature(fields,*producerOrder))return false;
    std::vector<ConservativeStreamCapture> streamCaptures;
    if(projectedStreamOutput&&!conservativeStreamCapturePlan(*projectedStreamOutput,fields,producer,fragment,streamCaptures))return false;
    if(cull&&(!producerOrder||(!forcedCoverage&&
        !std::any_of(fields.begin(),fields.end(),[&](const auto &f){
            return sameName(f.name,cullSemantic)||(!clipSemantic.empty()&&sameName(f.name,clipSemantic));
        }))))return false;
    const bool primitiveId=!applicationGeometry&&fragment&&signatureSystemValue(*fragment,0x31475349u,7);
    if(sidecar&&primitiveId)return false;
    const bool fragmentClip=cull&&fragment&&signatureSystemValue(*fragment,0x31475349u,2);
    const bool fragmentCull=cull&&fragment&&signatureSystemValue(*fragment,0x31475349u,3);
    const auto cullRouting=std::string(cullSemantic)+"_ROUTING";
    std::uint32_t routedOutputs=0;
    std::string members,outputMembers,conditions,assignments,lineInterpolate,linePosition,lineViewport,coverageInterpolate;
    std::vector<SignatureField> fragmentInputs,rasterFields;
    const auto recordField=[&](const std::string &name,unsigned index,unsigned systemValue,unsigned component,unsigned columns,const std::string &member,bool metadata=false){
        if(!sidecar)return;
        auto &offset=sidecar->replay.recordStride;
        sidecar->fields.push_back({name,member,index,systemValue,component,columns,offset,metadata});
        offset+=columns*4;
    };
    if(conservative&&(!fragment||!signature(*fragment,0x31475349u,fragmentInputs,false,false,true,sidecar!=nullptr)))return false;
    unsigned clipCount=0;
    const bool native16=std::any_of(fields.begin(),fields.end(),[](const auto &f){return f.native16;});
    constexpr const char *interpolationModes[]={"","nointerpolation ","linear ","centroid ","noperspective ",
        "noperspective centroid ","sample ","noperspective sample "};
    for(std::size_t i=0;i<fields.size();++i){
        const auto &f=fields[i];if(!identifier(f.name))return false;
        if(tessellatedPoints&&i+1==fields.size()){
            members+="    float2 asbLocation : ASB_TESS_LOCATION0;\n";continue;
        }
        const bool rasterOutput=!conservative||f.systemValue||
            std::any_of(fragmentInputs.begin(),fragmentInputs.end(),[&](const auto &input){
                return input.index==f.index&&sameName(input.name,f.name);
            });
        if(rasterOutput)rasterFields.push_back(f);
        unsigned components=0;for(auto mask=f.mask;mask;mask>>=1)components+=mask&1u;
        const char *type=signatureFieldType(f);if(!type)return false;
        const auto member="member"+std::to_string(i);
        const bool routedLayer=cull&&!forcedCoverage&&sameName(f.name,cullRouting+"_LAYER");
        const bool routedViewport=cull&&!forcedCoverage&&sameName(f.name,cullRouting+"_VIEWPORT");
        const bool routed=routedLayer||routedViewport;
        if(routed&&(f.systemValue||f.component!=1||components!=1||f.index))return false;
        if(routed)routedOutputs|=routedLayer?1u:2u;
        std::uint32_t interpolation=routed?1u:0u;
        if(rasterInterpolation){
            const auto it=std::find_if(rasterInterpolation->begin(),rasterInterpolation->end(),[&](const auto &v){return v.index==f.index&&sameName(v.name,f.name);});
            if(it!=rasterInterpolation->end())interpolation=it->mode;
            if(interpolation>=std::size(interpolationModes))return false;
        }
        const bool widenInterpolant=conservative&&!f.systemValue&&interpolation>=2&&f.component==3&&
            (f.minPrecision||f.native16);
        if(widenInterpolant&&rasterOutput){rasterFields.back().minPrecision=0;rasterFields.back().native16=false;}
        if(lineExpansion){
            if(f.systemValue==1){
                if(f.component!=3||components!=4||f.minPrecision||!linePosition.empty())return false;
                linePosition=member;
            }
            if(f.systemValue==5)lineViewport=member;
            if(f.systemValue==3)return false;
            const bool flat=f.component!=3||interpolation==1||f.systemValue==4||f.systemValue==5;
            lineInterpolate+="o."+member+"=";
            if(flat)lineInterpolate+="v[0]."+member;
            else lineInterpolate+="lerp(v[0]."+member+", v[1]."+member+", "+
                std::string(interpolation==4||interpolation==5||interpolation==7?"n":"t")+")";
            lineInterpolate+=";\n";
        }
        if(forcedCoverage){
            if(f.systemValue==1){
                if(f.component!=3||components!=4||f.minPrecision||!linePosition.empty())return false;
                linePosition=member;
            }else if(f.systemValue==2||f.systemValue==3)return false;
            else if(rasterOutput){
                if(f.systemValue==5)lineViewport=member;
                const bool flat=point||f.component!=3||interpolation==1||f.systemValue==4||f.systemValue==5;
                const auto field=[&](unsigned vertex){
                    const auto value="v["+std::to_string(vertex)+"]."+member;
                    return widenInterpolant?"float"+(components==1?std::string{}:std::to_string(components))+"("+value+")":value;
                };
                coverageInterpolate+="o."+member+"=";
                if(flat){
                    coverageInterpolate+=field(0);
                    if(point&&(interpolation==2||interpolation==3||interpolation==6))coverageInterpolate+="*reciprocal";
                }
                else{
                    const std::string weights=interpolation==4||interpolation==5||interpolation==7?"affine":"homogeneous";
                    coverageInterpolate+=field(0)+"*"+weights+".x+"+field(1)+"*"+weights+".y";
                    if(!line)coverageInterpolate+="+"+field(2)+"*"+weights+".z";
                }
                coverageInterpolate+=";\n";
            }
        }
        auto declaration=std::string(type)+(components==1?"":std::to_string(components))+
            " "+member+" : "+f.name;
        if(f.index||!f.systemValue)declaration+=std::to_string(f.index);
        declaration+=";\n";
        if(applicationGeometry)
            members+="    "+std::string(type)+(components==1?"":std::to_string(components))+" "+member+" : ASB_GS_CAPTURE"+std::to_string(i)+";\n";
        else members+="    "+std::string(interpolationModes[interpolation])+declaration;
        const bool isClip=cull&&sameName(f.name,clipSemantic),isCull=cull&&sameName(f.name,cullSemantic);
        if(rasterOutput&&(forcedCoverage||!cull||(!isClip&&!isCull)||(isClip&&fragmentClip)||(isCull&&fragmentCull))){
            auto outputInterpolation=interpolation;
            auto outputDeclaration=declaration;
            if(routed){
                outputInterpolation=0;
                outputDeclaration=std::string(type)+" "+member+" : "+
                    (routedLayer?"SV_RenderTargetArrayIndex":"SV_ViewportArrayIndex")+";\n";
            }
            if(forcedCoverage&&!f.systemValue&&interpolation>=2){
                if(f.component!=3||((f.minPrecision||f.native16)&&!widenInterpolant))return false;
                if(widenInterpolant)outputDeclaration.replace(0,std::strlen(type),"float");
                outputInterpolation=4;
            }
            outputMembers+="    "+std::string(interpolationModes[outputInterpolation])+outputDeclaration;
            recordField(f.name,f.index,f.systemValue,f.component,components,member);
            assignments+="o."+member+(routed?"=v[0].":"=input.")+member+";\n";
        }
        if(isClip){
            if(f.component!=3||f.minPrecision)return false;
            for(unsigned component=0;component<components;++component){
                if(forcedCoverage){
                    const auto suffix=components>1?"["+std::to_string(component)+"]":"";
                    const auto field=[&](unsigned vertex){return "v["+std::to_string(vertex)+"]."+member+suffix;};
                    conditions+="if(";
                    for(unsigned vertex=0;vertex<vertices;++vertex){
                        if(vertex)conditions+="||";
                        conditions+="isnan("+field(vertex)+")";
                    }
                    conditions+=")return;\n";
                    if(point)coveragePlanes.push_back(field(0));
                    else if(line)coveragePlanes.push_back("float2("+field(0)+", "+field(1)+")");
                    else coveragePlanes.push_back("float3("+field(0)+", "+field(1)+", "+field(2)+")");
                    continue;
                }
                const auto scalar="asbClip"+std::to_string(clipCount);
                outputMembers+="    float "+scalar+" : SV_ClipDistance"+std::to_string(clipCount++)+";\n";
                assignments+="o."+scalar+"=input."+member;
                if(components>1)assignments+="["+std::to_string(component)+"]";
                assignments+=";\n";
            }
        }
        if(isCull){
            if(f.component!=3)return false;
            for(unsigned component=0;component<components;++component){
                conditions+="if (";
                for(unsigned vertex=0;vertex<vertices;++vertex){
                    if(vertex)conditions+=" && ";
                    conditions+="!(v["+std::to_string(vertex)+"]."+member;
                    if(components>1)conditions+="["+std::to_string(component)+"]";
                    conditions+=" >= 0.0f)";
                }
                conditions+=") return;\n";
            }
        }
    }
    if(coveragePlanes.size()!=applicationClipPlanes)return false;
    std::string soMembers,soAssignments;
    for(std::size_t i=0;i<streamCaptures.size();++i){
        const auto &capture=streamCaptures[i];const auto &field=fields[capture.field];
        const auto type=field.component==1?"uint":field.component==2?"int":"float";
        unsigned width=0,sourceWidth=0;
        for(unsigned mask=capture.mask;mask;mask>>=1)width+=mask&1u;
        for(unsigned mask=field.mask;mask;mask>>=1)sourceWidth+=mask&1u;
        const auto member="asbSO"+std::to_string(i);
        const auto vectorType=std::string(type)+(width==1?std::string{}:std::to_string(width));
        soMembers+="    nointerpolation "+vectorType+" "+member+" : "+capture.semantic+"0;\n";
        soAssignments+="o."+member+"="+(width==1?std::string{}:vectorType+"(");
        unsigned relative=0,written=0;
        for(unsigned bit=0;bit<4;++bit)if(field.mask&(1u<<bit)){
            if(capture.mask&(1u<<bit)){
                if(written++)soAssignments+=",";
                soAssignments+="v[corner].member"+std::to_string(capture.field);
                if(sourceWidth>1)soAssignments+="["+std::to_string(relative)+"]";
            }
            ++relative;
        }
        soAssignments+=(width==1?";\n":");\n");
    }
    std::string source="struct ASB_Output {\n"+outputMembers+soMembers;
    if(primitiveId)source+="    uint asbPrimitive : SV_PrimitiveID;\n";
    if(lineExpansion&&!lineSemantic.empty())source+="    nointerpolation float4 asbLineEndpoints : "+std::string(lineSemantic)+"0;\n";
    if(forcedCoverage){
        for(unsigned row=0;row<layout.rows;++row){
            const auto columns=std::min(4u,layout.components+unsigned(sampleFrequency)-row*4);
            const auto member="asbClipPolygon"+std::to_string(row);
            source+="    nointerpolation int"+std::to_string(columns)+" "+member+" : "+std::string(coverageSemantic)+std::to_string(row)+";\n";
            recordField(std::string(coverageSemantic),row,0,2,columns,member,true);
        }
        source+="    nointerpolation float3 asbDepthPlane : "+std::string(coverageSemantic)+"_ZW0;\n";
        source+="    nointerpolation float3 asbReciprocalPlane : "+std::string(coverageSemantic)+"_ZW1;\n";
        recordField(std::string(coverageSemantic)+"_ZW",0,0,3,3,"asbDepthPlane",true);
        recordField(std::string(coverageSemantic)+"_ZW",1,0,3,3,"asbReciprocalPlane",true);
        if(conservative)for(unsigned row=0;row<(3*applicationClipPlanes+3)/4;++row){
            const auto columns=std::min(4u,3*applicationClipPlanes-row*4);
            source+="    nointerpolation "+std::string(columns==1?"float":"float"+std::to_string(columns))+
                " asbClipPlane"+std::to_string(row)+" : "+std::string(coverageSemantic)+"_CLIP"+std::to_string(row)+";\n";
            recordField(std::string(coverageSemantic)+"_CLIP",row,0,3,columns,"asbClipPlane"+std::to_string(row),true);
        }
    }
    if(validity)source+="    uint asbValidity : "+validityName+"0;\n";
    std::vector<std::string> rasterAssignments;
    std::string replayMembers=outputMembers;
    if(rasterInputs){
        for(std::size_t n=0;n<rasterInputs->size();++n){
            auto &p=(*rasterInputs)[n];const auto member="asbRaster"+std::to_string(n);
            if(p.interpolation>=std::size(interpolationModes)||!identifier(p.targetName))return false;
            const bool low=p.componentType==8||p.componentType==2||p.componentType==3;
            const auto expectedComponent=p.componentType==9||p.componentType==8?3u:
                p.componentType==4||p.componentType==2?2u:p.componentType==5||p.componentType==3?1u:0u;
            if(!expectedComponent||(!conservative&&low))return false;
            const char *type=nullptr;
            if(p.barycentric){
                if(p.componentType!=9||p.interpolation<2||(!conservative&&line))return false;
                type="float";
                if(forcedCoverage){
                    const bool affine=p.interpolation==4||p.interpolation==5||p.interpolation==7;
                    rasterAssignments.push_back("o."+member+"="+(affine?"affine":"homogeneous")+";\n");
                }else rasterAssignments.push_back("o."+member+"=float3(");
            }else{
                const auto it=std::find_if(fields.begin(),fields.end(),[&](const auto &f){return f.index==p.sourceIndex&&sameName(f.name,p.sourceName);});
                if(it==fields.end()||p.vertex>=vertices||(!conservative&&it->minPrecision)||
                    bool(it->minPrecision||it->native16)!=low)return false;
                unsigned components=0;for(auto mask=it->mask;mask;mask>>=1)components+=mask&1u;
                if(p.column>=components||it->component!=expectedComponent)return false;
                type=signatureFieldType(*it);if(!type)return false;
                std::string assignment="o."+member+"=v["+std::to_string(p.vertex)+"].member"+std::to_string(it-fields.begin());
                if(components>1)assignment+="["+std::to_string(p.column)+"]";
                rasterAssignments.push_back(assignment+";\n");
            }
            const auto mode=forcedCoverage&&p.barycentric?4u:p.interpolation;
            const auto declaration="    "+std::string(interpolationModes[mode])+type+(p.barycentric?"3":"")+" "+member+" : "+p.targetName+"0;\n";
            source+=declaration;replayMembers+=declaration;
            recordField(p.targetName,0,0,expectedComponent,p.barycentric?3u:1u,member);
            if(forcedCoverage)coverageInterpolate+=rasterAssignments.back();
        }
    }
    source+="};\n";
    std::string replaySource,recordStores;
    if(sidecar){
        if(sidecar->fields.empty()||linePosition.empty()||!sidecar->replay.recordStride)return false;
        const auto storage="RWByteAddressBuffer asbProjectionRecords : register(u0, space"+std::to_string(conservativeRecordSpace)+");\n";
        if(sidecar->keySemantic.empty())return false;
        replaySource="struct ASB_ReplayOutput {\n"+replayMembers+"    nointerpolation uint asbRecordKey : "+sidecar->keySemantic+"0;\n};\n"+storage+
            "ASB_ReplayOutput main(uint record : ASB_REPLAY0) { ASB_ReplayOutput o=(ASB_ReplayOutput)0;\n"
            "if(record==0xffffffffu){o."+linePosition+"=float4(2,2,0.5f,1); return o;}\n"
            "uint recordAddress=16u+record*"+std::to_string(sidecar->replay.recordStride)+"u;\n";
        for(const auto &field:sidecar->fields){
            const auto suffix=field.columns==1?std::string{}:std::to_string(field.columns);
            const auto member="o."+field.member;
            const auto address="recordAddress+"+std::to_string(field.offset)+"u";
            const auto type=std::string(field.component==3?"float":field.component==2?"int":"uint")+suffix;
            const auto value=type+"("+member+")";
            recordStores+="asbProjectionRecords.Store"+suffix+"("+address+","+
                (field.component==1?value:"asuint("+value+")")+");\n";
            if(!field.metadata){
                const auto load="asbProjectionRecords.Load"+suffix+"("+address+")";
                replaySource+=member+"="+(field.component==3?"asfloat("+load+")":field.component==2?"asint("+load+")":load)+";\n";
            }
        }
        replaySource+="o.asbRecordKey=record/3u; return o; }\n";
        source+=storage+"struct ASB_Token { float4 position : SV_Position; nointerpolation uint record : ASB_CAPTURE_TOKEN0; };\n";
    }
    const bool separateInputs=cull||validity||rasterInputs||lineExpansion||forcedCoverage||primitiveId||tessellatedPoints;
    if(separateInputs)source+="struct ASB_Input {\n"+members+"};\n";
    if(lineExpansion||forcedCoverage){
        if(linePosition.empty())return false;
        const auto viewportCount=std::to_string(rasterViewportCount);
        source+="cbuffer ASB_LineViewport : register(b0, space"+std::to_string(lineRasterSpace)+") { float4 asbViewports["+viewportCount+"];";
        if(forcedCoverage)source+=" float4 asbViewportDepth["+viewportCount+"];";
        if(conservative)source+=" uint4 asbReservedSamplePattern; float4 asbConservativeDepthBias;";
        source+=" };\n";
        stream="TriangleStream";
    }
    if(forcedCoverage)source+=R"hlsl(
struct ASB_ClipVertex {float4 clip;float3 weights;};
float asbClipDistance(float4 p,uint plane)
{
    switch(plane){
        case 0:return p.w+p.x;
        case 1:return p.w-p.x;
        case 2:return p.w+p.y;
        case 3:return p.w-p.y;
        case 4:return p.z;
        default:return p.w-p.z;
    }
}
)hlsl";
    if(forcedCoverage||(tessellatedPoints&&!line))source+=R"hlsl(
int64_t asbCross(int2 a,int2 b)
{
    return int64_t(a.x)*int64_t(b.y)-int64_t(a.y)*int64_t(b.x);
}
)hlsl";
    if(pointDomain==2)source+=R"hlsl(
bool asbOwnsBoundaryPoint(int2 a,int2 b,int2 c)
{
    int3 x=int3(a.x,b.x,c.x),y=int3(a.y,b.y,c.y);
    int3 edge;
    if(all(x==0))edge=65536-y;
    else if(all(y==0))edge=x;
    else if(all(x+y==65536))edge=y;
    else return false;
    return edge.x<edge.y&&((edge.z==0&&(edge.y<65536||edge.x==0))||(edge.z==65536&&edge.x>0));
}
)hlsl";
    if(tessellatedPoints&&!line)source+=R"hlsl(
bool asbPositive(int2 edge,int2 p)
{
    int64_t side=asbCross(p,edge);
    return side!=0?side>0:(edge.y!=0?edge.y<0:edge.x>0);
}
bool asbOwnsPoint(float2 a,float2 b,float2 c)
{
    int2 p=int2(round(a*65536.0f));
    int2 u=int2(round(b*65536.0f))-p,v=int2(round(c*65536.0f))-p;
    int64_t area=asbCross(u,v);
)hlsl";
    if(pointDomain==2)source+="    if(area==0)return asbOwnsBoundaryPoint(p,p+u,p+v);\n";
    if(tessellatedPoints&&!line)source+="    return area!=0&&asbPositive(u,p)==(area>0)&&asbPositive(v,p)==(area<0);\n}\n";
    if(tessellatedPoints&&line)source+="bool asbOwnsPoint(float2 a,float2 b){return a.x<b.x||(a.x==1.0f&&b.x<a.x);}\n";
    const auto outputVertices=sampleFrequency?(conservative?3:4)*projectedRasterSamples/projectedNativeSampleGroup:
        conservative?3:lineExpansion||forcedCoverage?4:vertices;
    const auto mainDeclaration="[maxvertexcount("+std::to_string(outputVertices)+")]\nvoid main("+std::string(input)+
        (separateInputs?" ASB_Input v[":" ASB_Output v[")+std::to_string(adjacency?vertices*2:vertices)+"]"+
        (primitiveId?", uint primitive : SV_PrimitiveID":"")+", inout "+std::string(stream)+(sidecar?"<ASB_Token>":"<ASB_Output>")+" s) {\n";
    if(deferred){
        source+="void asbProject(ASB_Input v[3]"+std::string(primitiveId?", uint primitive":"")+
            ", out ASB_Output asbProjectedOutputs["+std::to_string(outputVertices)+"], out bool emitted) {\nemitted=false;\n"+conditions;
    }else source+=mainDeclaration+conditions;
    if(forcedCoverage)appendForcedRasterCoverage(source,linePosition,lineViewport,coverageInterpolate,coveragePlanes,point,line,lineWidth,
        depthClip,primitiveId,sampleFrequency,conservative,frontCCW,drawableProjection,deferred);
    else if(lineExpansion){
        source+="float4 a=v[0]."+linePosition+", b=v[1]."+linePosition+";\n";
        appendLineClip(source,depthClip,{});
        source+="uint viewport="+(lineViewport.empty()?std::string("0"):"v[0]."+lineViewport)+";\n"
            "if(viewport>=16) viewport=0; float2 extent=asbViewports[viewport].xy * float2(1,-1);\n"
            "if(any(extent==0)) return; float2 delta=(q.xy/q.w - p.xy/p.w)*extent;\n"
            "float length2=dot(delta,delta); if(!(length2>0)) return;\n"
            "float2 offset=float2(-delta.y,delta.x)*rsqrt(length2)/extent*"+std::to_string(lineWidth)+";\n";
        if(!lineSemantic.empty()){
            source+="float2 origin=asbViewports[viewport].zw+asbViewports[viewport].xy*0.5f;\n"
                "float2 pa=origin+p.xy/p.w*extent*0.5f, pb=origin+q.xy/q.w*extent*0.5f;\n"
                "float2 direction=normalize(delta), normal=float2(-direction.y,direction.x);\n"
                "float axial=dot(abs(direction),float2(0.5f,0.5f))+"+std::to_string(0.5f*(lineWidth-1.0f))+"f;\n"
                "float radial=0.5f+dot(abs(normal),float2(0.5f,0.5f));\n"
                "float lineLength=sqrt(length2)*0.5f;\n"
                "offset=normal*radial*2.0f/extent;\n"
                "[unroll] for(uint k=0; k<4; ++k) { float u=k<2?-axial/lineLength:1.0f+axial/lineLength; "
                "float denominator=q.w+u*(p.w-q.w); float projected=denominator>0?u*p.w/denominator:(k<2?0.0f:1.0f); "
                "float t=lerp(lo,hi,projected); float4 pos=lerp(a,b,t); "
                "if(pos.w<=0){t=k<2?lo:hi;pos=k<2?p:q;} "
                "pos.xy=(lerp(pa,pb,u)-origin)*2.0f/extent*pos.w; "
                "float n=t*b.w/pos.w; ASB_Output o;\n"+lineInterpolate;
            source+="o.asbLineEndpoints=float4(pa,pb);\n";
        }else source+="[unroll] for(uint k=0; k<4; ++k) { float t=k<2?lo:hi; float4 pos=k<2?p:q; "
            "float n=t*b.w/pos.w; ASB_Output o;\n"+lineInterpolate;
        if(primitiveId)source+="o.asbPrimitive=primitive;\n";
        source+="o."+linePosition+"=pos; o."+linePosition+".xy+=offset*pos.w*(k&1 ? -1.0f : 1.0f); s.Append(o); }\n";
        source+="s.RestartStrip();\n";
    }else for(unsigned i=0;i<vertices;++i){
        const auto inputVertex=adjacency?(line?i+1:i*2):i;
        if(tessellatedPoints){
            source+="if(asbOwnsPoint(";
            for(unsigned j=0;j<vertices;++j)source+=(j?",v[":"v[")+std::to_string((i+j)%vertices)+"].asbLocation";
            source+="))";
        }
        if(!separateInputs)source+="s.Append(v["+std::to_string(inputVertex)+"]);\n";
        else {
            source+="{ ASB_Input input=v["+std::to_string(inputVertex)+"]; ASB_Output o;\n"+assignments;
            if(primitiveId)source+="o.asbPrimitive=primitive;\n";
            if(validity)source+="o.asbValidity=1;\n";
            if(rasterInputs)for(std::size_t n=0;n<rasterInputs->size();++n){
                source+=rasterAssignments[n];
                if((*rasterInputs)[n].barycentric)
                    source+=(i==0?"1,0,0);\n":i==1?"0,1,0);\n":"0,0,1);\n");
            }
            source+="s.Append(o); }\n";
        }
    }
    if(vertices>1&&!lineExpansion&&!forcedCoverage&&!tessellatedPoints)source+="s.RestartStrip();\n";
    if(deferred){
        source+="emitted=true;\n}\n"+mainDeclaration+"ASB_Output projected["+std::to_string(outputVertices)+"]; bool emitted; asbProject(v"+
            std::string(primitiveId?",primitive":"")+",projected,emitted);\n";
        if(sampleFrequency)source+="[unroll] for(uint bank=0;bank<"+
            std::to_string(projectedRasterSamples/projectedNativeSampleGroup)+";++bank){\n";
        if(sidecar)source+="uint recordIndex; asbProjectionRecords.InterlockedAdd(0,1,recordIndex); "
            "bool validRecord=recordIndex<asbProjectionRecords.Load(4);\n";
        source+="[unroll] for(uint corner=0;corner<3;++corner){ ASB_Output o; if(emitted)o=projected["+
            std::string(sampleFrequency?"bank*3+corner":"corner")+"]; else{ o=(ASB_Output)0;\n"
            "o."+linePosition+"=float4(2.0f,2.0f,0.5f,1.0f);\n";
        if(primitiveId)source+="o.asbPrimitive=primitive;\n";
        source+="}\n"+soAssignments;
        if(sidecar){
            source+="if(validRecord){uint recordAddress=16u+(recordIndex*3u+corner)*"+
                std::to_string(sidecar->replay.recordStride)+"u;\n"+recordStores+"}\n"
                "ASB_Token token; token.position=o."+linePosition+"; token.record=validRecord?recordIndex*3u+corner:0xffffffffu; s.Append(token);\n";
        }else source+="s.Append(o);\n";
        source+="} s.RestartStrip();\n";
        if(sampleFrequency)source+="}\n";
    }
    source+="}\n";
    const auto factory=assemblerFactory();if(!factory)return false;
    std::wstring profile=native16?L"gs_6_2":L"gs_6_0";
    if(applicationGeometry){
        const std::uint8_t *part=nullptr;std::size_t size=0;
        if(!containerPart(producer,dxilMagic,part,size)||size<4||(readWord(part)&0xf0u)!=0x60u)return false;
        profile=L"gs_6_"+std::to_wstring(readWord(part)&15u);
    }
    std::unique_ptr<IDxcBlob,ReleaseCom<IDxcBlob>> blob;
    HRESULT status=S_OK;
    std::vector<std::uint8_t> generated;
    std::vector<SignatureField> inputFields,outputFields;
    bool usedOptimizedPacking=false;
    for(unsigned attempt=0;attempt<(conservative?2u:1u);++attempt){
        blob=compileGeneratedShader(factory,source,profile,cull||rasterInputs||lineExpansion||forcedCoverage||primitiveId,native16,conservative&&!attempt);
        if(!blob)continue;
        const auto *begin=static_cast<const std::uint8_t *>(blob->GetBufferPointer());
        std::vector<std::uint8_t> candidate(begin,begin+blob->GetBufferSize());
        inputFields.clear();outputFields.clear();
        if(!signature(candidate,0x31475349u,inputFields,primitiveId,false,conservative)||
            !signature(candidate,0x3147534fu,outputFields,primitiveId,false,conservative))continue;
        if(conservative&&!applicationGeometry&&attempt&&!compatibleSignature(fields,inputFields))continue;
        const bool passthrough=!applicationGeometry&&!conservative&&!cull&&!forcedCoverage&&!rasterInputs&&
            !lineExpansion&&!primitiveId&&!validity&&!tessellatedPoints&&(!sameSignature(fields,inputFields)||!sameSignature(fields,outputFields));
        if((conservative&&!applicationGeometry&&!attempt)||passthrough){
            if(!compatibleSignature(fields,inputFields,true)||(passthrough&&!compatibleSignature(fields,outputFields,true)))continue;
            auto expected=fields;
            std::sort(expected.begin(),expected.end(),[](const auto &a,const auto &b){return a.reg!=b.reg?a.reg<b.reg:a.mask<b.mask;});
            if(!sameSignature(expected,inputFields)||(passthrough&&!sameSignature(expected,outputFields))){
                std::vector<RasterInputProjection> locations;locations.reserve(expected.size());
                for(const auto &f:expected){
                    RasterInputProjection location{};location.sourceName=f.name;location.sourceIndex=f.index;
                    location.reg=f.reg;location.mask=f.mask;locations.push_back(std::move(location));
                }
                std::vector<std::uint8_t> rebound;UINT flags=0;
                if(!shaderModuleVariant(candidate.data(),static_cast<UINT>(candidate.size()),ShaderStage::Geometry,rebound,flags,
                    ModuleVariant::RasterInput,passthrough?3u:2u,nullptr,{},{},nullptr,nullptr,nullptr,&locations))continue;
                inputFields.clear();outputFields.clear();
                if(!signature(rebound,0x31475349u,inputFields,primitiveId,false,conservative)||!sameSignature(expected,inputFields)||
                    !signature(rebound,0x3147534fu,outputFields,primitiveId,false,conservative)||
                    (passthrough&&!sameSignature(expected,outputFields)))continue;
                candidate=std::move(rebound);
            }
        }
        usedOptimizedPacking=conservative&&!attempt;
        generated=std::move(candidate);break;
    }
    if(generated.empty())return false;
    if(sidecar){
        if(outputFields.size()!=2||!compatibleSignature(fields,inputFields,true))return false;
        const auto token=std::find_if(outputFields.begin(),outputFields.end(),[](const auto &f){return sameName(f.name,"ASB_CAPTURE_TOKEN");});
        if(token==outputFields.end()||token->systemValue||token->component!=1||token->mask==0||
            (token->mask&(token->mask-1)))return false;
        if(!signatureSystemValue(generated,0x3147534fu,1))return false;
        auto replayBlob=compileGeneratedShader(factory,replaySource,native16?L"vs_6_2":L"vs_6_0",true,native16,true);
        if(!replayBlob)return false;
        const auto *begin=static_cast<const std::uint8_t *>(replayBlob->GetBufferPointer());
        sidecar->replayVertex.assign(begin,begin+replayBlob->GetBufferSize());
        std::vector<SignatureField> replayIn,replayOut;
        if(!signature(sidecar->replayVertex,0x31475349u,replayIn)||replayIn.size()!=1||replayIn[0].component!=1||
            replayIn[0].mask!=1||!signature(sidecar->replayVertex,0x3147534fu,replayOut,false,false,true)||
            replayOut.size()!=1+static_cast<std::size_t>(std::count_if(sidecar->fields.begin(),sidecar->fields.end(),[](const auto &f){return !f.metadata;})))return false;
        const auto key=std::find_if(replayOut.begin(),replayOut.end(),[&](const auto &f){return sameName(f.name,sidecar->keySemantic);});
        if(key==replayOut.end()||key->index||key->systemValue||key->component!=1||!key->mask||(key->mask&(key->mask-1)))return false;
        for(const auto &field:sidecar->fields){
            if(field.metadata)continue;
            const auto found=std::find_if(replayOut.begin(),replayOut.end(),[&](const auto &f){
                return sameName(f.name,field.name)&&f.index==field.index&&f.component==field.component&&f.systemValue==field.systemValue;
            });
            unsigned columns=0;if(found!=replayOut.end())for(auto mask=found->mask;mask;mask>>=1)columns+=mask&1u;
            if(found==replayOut.end()||columns!=field.columns)return false;
        }
        sidecar->replay.elementCount=1;sidecar->replay.elements[0]={0,0,DXGI_FORMAT_R32_UINT,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0,replayIn[0].reg};
        geometry=std::move(generated);
        traceDdi("ShaderConservativeSidecar",sidecar->fields.size(),sidecar->replay.recordStride,S_OK);
        return true;
    }
    if(projectedStreamOutput){
        std::vector<SignatureField> allOutputs;
        if(!signature(generated,0x3147534fu,allOutputs,false,false,true))return false;
        for(auto &capture:streamCaptures){
            const auto found=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){
                return !f.index&&sameName(f.name,capture.semantic);
            });
            if(found==outputFields.end()||found->systemValue||found->stream||found->native16||found->minPrecision||
                found->component!=fields[capture.field].component)return false;
            unsigned sourceWidth=0,outputWidth=0;
            for(auto mask=capture.mask;mask;mask>>=1)sourceWidth+=mask&1u;
            for(auto mask=found->mask;mask;mask>>=1)outputWidth+=mask&1u;
            if(sourceWidth!=outputWidth)return false;
            capture.output=*found;outputFields.erase(found);
        }
        if(!projectConservativeStreamOutput(*projectedStreamOutput,fields,streamCaptures,allOutputs))return false;
    }
    if(cull&&!forcedCoverage){
        IDxcCompiler *disassemblerRaw=nullptr;status=factory(CLSID_DxcCompiler,IID_PPV_ARGS(&disassemblerRaw));
        std::unique_ptr<IDxcCompiler,ReleaseCom<IDxcCompiler>> disassembler(disassemblerRaw);
        if(FAILED(status)||!disassembler)return false;
        IDxcBlobEncoding *textRaw=nullptr;status=disassembler->Disassemble(blob.get(),&textRaw);
        std::unique_ptr<IDxcBlobEncoding,ReleaseCom<IDxcBlobEncoding>> text(textRaw);
        std::vector<std::uint32_t> order;
        if(FAILED(status)||!text||!shaderSignatureOrder(std::string_view(static_cast<const char *>(text->GetBufferPointer()),text->GetBufferSize()),false,order)||
            !orderSignature(inputFields,order))return false;
        if(applicationGeometry){
            auto expected=fields;
            for(std::size_t i=0;i<expected.size();++i){
                expected[i].name="ASB_GS_CAPTURE";expected[i].index=static_cast<std::uint32_t>(i);expected[i].systemValue=0;
            }
            if(!compatibleSignature(expected,inputFields,true))return false;
        }else if(!compatibleSignature(fields,inputFields))return false;
        unsigned actualClips=0;
        for(const auto &f:outputFields)if(f.systemValue==2){
            if(f.component!=3||(f.mask&(f.mask-1)))return false;++actualClips;
        }
        if(actualClips!=clipCount)return false;
        for(unsigned index=0;index<2;++index)if(routedOutputs&(1u<<index)){
            const auto n=std::count_if(outputFields.begin(),outputFields.end(),[index](const auto &f){
                return f.systemValue==4+index&&f.component==1&&f.mask&&!(f.mask&(f.mask-1))&&!f.index;
            });
            if(n!=1)return false;
        }
    }else{
        if(validity){
            const auto marker=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){return sameName(f.name,validityName);});
            if(marker==outputFields.end()||marker->component!=1||marker->systemValue||marker->stream||
                !marker->mask||(marker->mask&(marker->mask-1)))return false;
            *validity={marker->systemValue,marker->reg,marker->mask,marker->stream};
            outputFields.erase(marker);
        }
        if(rasterInputs)for(auto &p:*rasterInputs){
            const auto projected=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){return sameName(f.name,p.targetName);});
            if(projected==outputFields.end()||projected->systemValue||projected->stream||projected->index||
                projected->component!=(p.componentType==9||p.componentType==8?3u:p.componentType==4||p.componentType==2?2u:1u)||
                bool(projected->native16||projected->minPrecision)!=(p.componentType==8||p.componentType==2||p.componentType==3))return false;
            unsigned components=0;for(auto mask=projected->mask;mask;mask>>=1)components+=mask&1u;
            if(components!=(p.barycentric?3u:1u))return false;
            p.reg=projected->reg;p.mask=projected->mask;outputFields.erase(projected);
        }
        if(forcedCoverage){
            for(unsigned row=0;row<layout.rows;++row){
                const auto data=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){
                    return f.index==row&&sameName(f.name,coverageSemantic);
                });
                const auto columns=std::min(4u,layout.components+unsigned(sampleFrequency)-row*4);
                if(data==outputFields.end()||data->systemValue||data->stream||data->component!=2)return false;
                unsigned components=0;for(auto mask=data->mask;mask;mask>>=1)components+=mask&1u;
                if(conservative?components!=columns:data->mask!=((1u<<columns)-1))return false;
                outputFields.erase(data);
            }
            for(unsigned index=0;index<2;++index){
                const auto plane=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){
                    return f.index==index&&sameName(f.name,std::string(coverageSemantic)+"_ZW");
                });
                if(plane==outputFields.end()||plane->systemValue||plane->stream||plane->component!=3)return false;
                unsigned components=0;for(auto mask=plane->mask;mask;mask>>=1)components+=mask&1u;
                if(components!=3)return false;
                outputFields.erase(plane);
            }
            if(conservative)for(unsigned row=0;row<(3*applicationClipPlanes+3)/4;++row){
                const auto plane=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){
                    return f.index==row&&sameName(f.name,std::string(coverageSemantic)+"_CLIP");
                });
                if(plane==outputFields.end()||plane->systemValue||plane->stream||plane->component!=3)return false;
                unsigned components=0;for(auto mask=plane->mask;mask;mask>>=1)components+=mask&1u;
                if(components!=std::min(4u,3*applicationClipPlanes-row*4))return false;
                outputFields.erase(plane);
            }
            if(applicationGeometry){
                auto expected=fields;
                for(std::size_t i=0;i<expected.size();++i){
                    expected[i].name="ASB_GS_CAPTURE";expected[i].index=static_cast<std::uint32_t>(i);expected[i].systemValue=0;
                }
                std::sort(inputFields.begin(),inputFields.end(),[](const auto &a,const auto &b){return a.index<b.index;});
                if(!compatibleSignature(expected,inputFields,conservative)||!compatibleSignature(rasterFields,outputFields,conservative))return false;
            }else if(!compatibleSignature(fields,inputFields,conservative)||!compatibleSignature(rasterFields,outputFields,conservative))return false;
        }else if(lineExpansion){
            if(!lineSemantic.empty()){
                const auto endpoints=std::find_if(outputFields.begin(),outputFields.end(),[&](const auto &f){return sameName(f.name,lineSemantic);});
                if(endpoints==outputFields.end()||endpoints->systemValue||endpoints->component!=3||endpoints->mask!=15||
                    endpoints->index||endpoints->stream)return false;
                outputFields.erase(endpoints);
            }
            if(applicationGeometry){
                auto expected=fields;
                for(std::size_t i=0;i<expected.size();++i){
                    expected[i].name="ASB_GS_CAPTURE";expected[i].index=static_cast<std::uint32_t>(i);expected[i].systemValue=0;
                }
                std::sort(inputFields.begin(),inputFields.end(),[](const auto &a,const auto &b){return a.index<b.index;});
                if(!compatibleSignature(expected,inputFields)||!compatibleSignature(fields,outputFields))return false;
            }else if(!compatibleSignature(fields,inputFields)||!compatibleSignature(fields,outputFields))return false;
        }else if(tessellatedPoints){
            if(!sameSignature(fields,inputFields))return false;
            fields.pop_back();
            if(!sameSignature(fields,outputFields))return false;
        }else if(!sameSignature(fields,inputFields)||!sameSignature(fields,outputFields))return false;
    }
    if(primitiveId&&!signatureSystemValue(generated,0x3147534fu,7))return false;
    geometry=std::move(generated);
    if(conservative)traceDdi("ShaderConservativeSignaturePacking",usedOptimizedPacking?1u:0u,geometry.size(),S_OK);
    return true;
}
}

bool shaderConservativeCaptureWire(const std::vector<std::uint8_t> &geometry,StreamOutputWire &wire,bool tokenOnly)
{
    std::vector<SignatureField> fields;
    if(!signature(geometry,0x3147534fu,fields,false,false,true)||fields.size()>std::size(wire.signature))return false;
    StreamOutputWire captured{};
    captured.strideCount=1;captured.rasterizedStream=0;
    for(const auto &field:fields){
        if(field.stream||field.reg>=32||!field.mask)return false;
        captured.signature[captured.signatureCount++]={field.systemValue,field.reg,field.mask,0};
        if(tokenOnly&&!sameName(field.name,"ASB_CAPTURE_TOKEN"))continue;
        if(captured.count>=std::size(captured.entries))return false;
        captured.entries[captured.count++]={0,0,field.reg,field.mask};
        for(auto mask=field.mask;mask;mask>>=1)captured.strides[0]+=4*(mask&1u);
    }
    if(!captured.count||!captured.strides[0])return false;
    wire=captured;return true;
}

bool shaderConservativeReplayVertex(const std::vector<std::uint8_t> &geometry,const StreamOutputWire &wire,
    std::vector<std::uint8_t> &vertex,RasterReplayWire &replay)
{
    vertex.clear();replay={};
    std::vector<SignatureField> fields;
    if(!signature(geometry,0x3147534fu,fields,false,false,true)||fields.size()!=wire.count||
        fields.size()>VertexInputElements||wire.strideCount!=1)return false;
    std::string inputs="struct ASB_Input {\n",outputs="struct ASB_Output {\n",body;
    for(std::size_t i=0;i<fields.size();++i){
        const auto &f=fields[i];const auto &entry=wire.entries[i];
        if(!identifier(f.name)||f.stream||f.native16||f.minPrecision||f.systemValue==7||
            entry.stream||entry.slot||entry.reg!=f.reg||entry.mask!=f.mask)return false;
        unsigned columns=0;for(auto mask=f.mask;mask;mask>>=1)columns+=mask&1u;
        const auto *base=signatureFieldType(f);if(!base||!columns||columns>4)return false;
        const auto type=std::string(base)+(columns==1?std::string{}:std::to_string(columns));
        const auto member="member"+std::to_string(i);
        inputs+="    "+type+" "+member+" : ASB_REPLAY"+std::to_string(i)+";\n";
        outputs+="    "+std::string(f.component==3?"":"nointerpolation ")+type+" "+member+" : "+f.name;
        if(f.index||!f.systemValue)outputs+=std::to_string(f.index);
        outputs+=";\n";
        body+="    o."+member+"=v."+member+";\n";
    }
    const auto factory=assemblerFactory();if(!factory)return false;
    const auto source=inputs+"};\n"+outputs+"};\nASB_Output main(ASB_Input v){ ASB_Output o;\n"+body+"return o; }\n";
    auto blob=compileGeneratedShader(factory,source,L"vs_6_0",true,false,true);
    if(!blob)return false;
    const auto *start=static_cast<const std::uint8_t *>(blob->GetBufferPointer());
    std::vector<std::uint8_t> candidate(start,start+blob->GetBufferSize());
    std::vector<SignatureField> in,out;
    if(!signature(candidate,0x31475349u,in)||!signature(candidate,0x3147534fu,out,false,false,true)||
        !compatibleSignature(fields,out,true)||in.size()!=fields.size())return false;
    const DXGI_FORMAT formats[3][4]={
        {DXGI_FORMAT_R32_UINT,DXGI_FORMAT_R32G32_UINT,DXGI_FORMAT_R32G32B32_UINT,DXGI_FORMAT_R32G32B32A32_UINT},
        {DXGI_FORMAT_R32_SINT,DXGI_FORMAT_R32G32_SINT,DXGI_FORMAT_R32G32B32_SINT,DXGI_FORMAT_R32G32B32A32_SINT},
        {DXGI_FORMAT_R32_FLOAT,DXGI_FORMAT_R32G32_FLOAT,DXGI_FORMAT_R32G32B32_FLOAT,DXGI_FORMAT_R32G32B32A32_FLOAT}};
    std::uint32_t offset=0;
    for(std::size_t i=0;i<fields.size();++i){
        const auto &f=fields[i];const auto pos=std::find_if(in.begin(),in.end(),[&](const auto &v){return sameName(v.name,"ASB_REPLAY")&&v.index==i;});
        unsigned columns=0;for(auto mask=f.mask;mask;mask>>=1)columns+=mask&1u;
        if(pos==in.end()||pos->systemValue||pos->component!=f.component||
            pos->mask!=((1u<<columns)-1))return false;
        replay.elements[replay.elementCount++]={0,offset,static_cast<std::uint32_t>(formats[f.component-1][columns-1]),D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0,pos->reg};
        offset+=columns*4;
    }
    if(offset!=wire.strides[0])return false;
    vertex=std::move(candidate);return true;
}

bool shaderGeometryPrimitiveIdLinkage(const std::vector<std::uint8_t> &geometry,const std::vector<std::uint8_t> &fragment,
    std::uint32_t rasterStream,std::vector<std::uint8_t> &projectedGeometry,std::vector<std::uint8_t> &projectedFragment)
{
    if(rasterStream>3||!signatureSystemValue(geometry,0x3147534fu,7,rasterStream)||
        !signatureSystemValue(fragment,0x31475349u,7))return false;
    std::string semantic="ASB_PRIMITIVE_ID";
    while(signatureSemanticName(geometry,0x3147534fu,semantic)||signatureSemanticName(fragment,0x31475349u,semantic))semantic+="X";
    UINT flags=0;
    return shaderModuleVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,projectedGeometry,flags,
        ModuleVariant::PrimitiveIdLinkage,2u|(rasterStream<<2),nullptr,semantic)&&
        shaderModuleVariant(fragment.data(),static_cast<UINT>(fragment.size()),ShaderStage::Fragment,projectedFragment,flags,
        ModuleVariant::PrimitiveIdLinkage,1,nullptr,semantic);
}

bool shaderPassthroughGeometryVariant(const std::vector<std::uint8_t> &producer,
    const std::vector<std::uint8_t> *fragment,std::uint32_t topology,bool adjacency,std::vector<std::uint8_t> &geometry,
    std::vector<std::uint8_t> &projectedFragment)
{
    projectedFragment.clear();
    const auto primitive=topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT&&!adjacency?1u:
        topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE?(adjacency?6u:2u):
        topology==D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE?(adjacency?7u:3u):0u;
    if(!primitive||!geometryStreamVariant(producer,primitive,{},fragment,geometry))return false;
    if(!fragment||!signatureSystemValue(*fragment,0x31475349u,7))return true;
    std::vector<std::uint8_t> projectedGeometry;
    if(!shaderGeometryPrimitiveIdLinkage(geometry,*fragment,0,projectedGeometry,projectedFragment))return false;
    geometry=std::move(projectedGeometry);
    return true;
}

bool shaderLineGeometryVariant(const std::vector<std::uint8_t> &producer,const std::vector<std::uint8_t> *fragment,
    bool depthClip,float width,LineCoverageMode coverage,bool dynamicPattern,unsigned rasterSamples,std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment)
{
    std::vector<RasterInputProjection> inputs;
    std::vector<RasterInputInterpolation> interpolation;
    std::vector<std::uint8_t> unused;
    UINT flags=0;
    if(fragment&&!shaderModuleVariant(fragment->data(),static_cast<UINT>(fragment->size()),ShaderStage::Fragment,unused,flags,
        ModuleVariant::RasterInputPlan,1,nullptr,{},{},nullptr,nullptr,nullptr,&inputs,&interpolation))return false;
    std::string semantic;
    if(coverage!=LineCoverageMode::None){
        if(!fragment)return false;
        semantic="ASB_LINE_ENDPOINTS";
        while(signatureSemanticName(producer,0x3147534fu,semantic)||signatureSemanticName(*fragment,0x31475349u,semantic))semantic+='X';
        if(!shaderModuleVariant(fragment->data(),static_cast<UINT>(fragment->size()),ShaderStage::Fragment,projectedFragment,flags,
            ModuleVariant::LineCoverage,static_cast<UINT>(coverage)|(dynamicPattern?8u:0u)|(rasterSamples<<10),nullptr,semantic))return false;
    }else projectedFragment.clear();
    if(!geometryStreamVariant(producer,2,{},fragment,geometry,{},nullptr,nullptr,false,nullptr,&interpolation,true,depthClip,width,semantic))return false;
    if(fragment&&signatureSystemValue(*fragment,0x31475349u,7)){
        const auto &pixel=projectedFragment.empty()?*fragment:projectedFragment;
        std::vector<std::uint8_t> linkedGeometry,linkedFragment;
        if(!shaderGeometryPrimitiveIdLinkage(geometry,pixel,0,linkedGeometry,linkedFragment))return false;
        geometry=std::move(linkedGeometry);
        projectedFragment=std::move(linkedFragment);
    }
    return true;
}


static bool projectRasterDistanceStages(const std::vector<std::uint8_t> &producer,ShaderStage stage,
    const std::vector<std::uint8_t> *fragment,std::vector<std::uint8_t> &projectedProducer,
    std::vector<std::uint8_t> &projectedFragment,std::string &name,std::string &clip,
    std::vector<std::uint32_t> &order,unsigned &clipPlanes,bool allowNative16=false,UINT routingLinkage=0,
    const std::vector<std::uint8_t> *vertex=nullptr,const std::vector<std::uint8_t> *hull=nullptr,const std::vector<std::uint8_t> *domain=nullptr)
{
    std::vector<SignatureField> expected,actual;
    if(!signature(producer,0x3147534fu,expected,false,stage==ShaderStage::Geometry,allowNative16))return false;
    name="ASB_CULL_DISTANCE";
    const auto occupied=[&](const std::string &value){
        const std::vector<std::uint8_t> *stages[]={&producer,fragment,vertex,hull,domain};
        for(const auto *code:stages)if(code&&(signatureSemanticName(*code,0x3147534fu,value)||signatureSemanticName(*code,0x31475349u,value)))return true;
        return false;
    };
    while(occupied(name)||occupied(name+"_ROUTING_LAYER")||occupied(name+"_ROUTING_VIEWPORT"))name+="X";
    clip="ASB_CLIP_DISTANCE";
    while(occupied(clip))clip+="X";
    UINT flags=0;
    if(!shaderModuleVariant(producer.data(),static_cast<UINT>(producer.size()),stage,projectedProducer,flags,
        ModuleVariant::CullDistance,routingLinkage,nullptr,name,clip,&order))return false;
    unsigned distanceComponents=0;
    clipPlanes=0;
    for(auto &field:expected)if(field.systemValue==3||field.systemValue==2){
        for(auto mask=field.mask;mask;mask>>=1){
            distanceComponents+=mask&1u;
            if(field.systemValue==2)clipPlanes+=mask&1u;
        }
        field.name=field.systemValue==3?name:clip;field.systemValue=0;
    }else if(routingLinkage&&(field.systemValue==4||field.systemValue==5)){
        field.name=name+(field.systemValue==4?"_ROUTING_LAYER":"_ROUTING_VIEWPORT");field.systemValue=0;
    }
    if(distanceComponents>ForcedRasterMaxApplicationPlanes)return false;
    if(!signature(projectedProducer,0x3147534fu,actual,false,stage==ShaderStage::Geometry,allowNative16)||!sameSignature(expected,actual))return false;
    if(fragment&&(signatureSystemValue(*fragment,0x31475349u,3)||signatureSystemValue(*fragment,0x31475349u,2))&&
        !shaderModuleVariant(fragment->data(),static_cast<UINT>(fragment->size()),ShaderStage::Fragment,
            projectedFragment,flags,ModuleVariant::CullDistance,0,nullptr,name,clip))return false;
    return true;
}

bool shaderEmptyFragment(std::vector<std::uint8_t> &fragment)
{
    static std::mutex mutex;
    static std::vector<std::uint8_t> code;
    std::lock_guard<std::mutex> lock(mutex);
    if(code.empty()){
        const auto factory=assemblerFactory();if(!factory)return false;
        auto blob=compileGeneratedShader(factory,"void main() {}",L"ps_6_0",true);
        if(!blob)return false;
        const auto *begin=static_cast<const std::uint8_t *>(blob->GetBufferPointer());
        code.assign(begin,begin+blob->GetBufferSize());
    }
    fragment=code;
    return true;
}

static void nameRasterInputProjections(const std::vector<std::uint8_t> &producer,const std::vector<std::uint8_t> &fragment,
    std::vector<RasterInputProjection> &inputs)
{
    for(std::size_t n=0;n<inputs.size();++n){
        auto name="ASB_RASTER_VALUE_"+std::to_string(n)+"X";
        while(signatureSemanticName(producer,0x3147534fu,name)||signatureSemanticName(fragment,0x31475349u,name))name+="X";
        inputs[n].targetName=std::move(name);
    }
}

bool shaderForcedRasterCoverageStages(const std::vector<std::uint8_t> &producer,const std::vector<std::uint8_t> &fragment,
    ShaderStage producerStage,std::uint32_t primitive,float lineWidth,bool depthClip,bool allowSampleFrequency,bool dynamicPattern,
    std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projected,
    std::vector<std::uint8_t> &projectedProducer,bool &sampleFrequency,unsigned rasterSamples,bool conservative,bool frontCCW,
    std::vector<std::uint8_t> *visibilityQuery,bool earlyLogicalVisibility,bool drawableProjection,StreamOutputWire *projectedStreamOutput,bool fixedCapture,RasterSidecarPlan *sidecar)
{
    std::string cull,clip;
    unsigned clipPlanes=0;
    std::vector<std::uint32_t> order;
    std::vector<std::uint8_t> distanceFragment;
    projectedProducer.clear();
    if((signatureSystemValue(producer,0x3147534fu,2)||signatureSystemValue(producer,0x3147534fu,3))&&
        !projectRasterDistanceStages(producer,producerStage,&fragment,projectedProducer,distanceFragment,
            cull,clip,order,clipPlanes,conservative))return false;
    const auto &preRaster=projectedProducer.empty()?producer:projectedProducer;
    const auto &basePixel=distanceFragment.empty()?fragment:distanceFragment;
    std::vector<RasterInputProjection> inputs;
    std::vector<RasterInputInterpolation> interpolation;
    std::vector<std::uint8_t> unused,rasterFragment;
    UINT flags=0;
    if(!shaderModuleVariant(basePixel.data(),static_cast<UINT>(basePixel.size()),ShaderStage::Fragment,unused,flags,
        ModuleVariant::RasterInputPlan,conservative?2u:1u,nullptr,{},{},nullptr,nullptr,nullptr,&inputs,&interpolation))return false;
    if(!inputs.empty()){
        nameRasterInputProjections(preRaster,basePixel,inputs);
        if(!shaderModuleVariant(basePixel.data(),static_cast<UINT>(basePixel.size()),ShaderStage::Fragment,rasterFragment,flags,
            ModuleVariant::RasterInput,1,nullptr,{},{},nullptr,nullptr,nullptr,&inputs))return false;
    }
    const auto &applicationPixel=rasterFragment.empty()?basePixel:rasterFragment;
    std::string semantic="ASB_CLIP_POLYGON";
    while(signatureSemanticName(preRaster,0x3147534fu,semantic)||signatureSemanticName(applicationPixel,0x31475349u,semantic)||
        signatureSemanticName(preRaster,0x3147534fu,semantic+"_ZW")||signatureSemanticName(applicationPixel,0x31475349u,semantic+"_ZW")||
        signatureSemanticName(preRaster,0x3147534fu,semantic+"_CLIP")||signatureSemanticName(applicationPixel,0x31475349u,semantic+"_CLIP")||
        signatureSemanticName(preRaster,0x3147534fu,semantic+"_KEY")||signatureSemanticName(applicationPixel,0x31475349u,semantic+"_KEY"))
        semantic+='X';
    const bool fourSided=primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT||primitive==D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    const auto settings=(clipPlanes<<6)|(dynamicPattern?4u:0u)|(fourSided?2u:0u)|(allowSampleFrequency?1u:0u)|
        (rasterSamples<<10)|(conservative?0x80000000u:0u)|(visibilityQuery?0x20000000u:0u);
    if(sidecar){
        if(!conservative||dynamicPattern||visibilityQuery||producerStage==ShaderStage::Geometry)return false;
        if(!geometryStreamVariant(preRaster,primitive,cull,&applicationPixel,geometry,clip,order.empty()?nullptr:&order,nullptr,false,
            inputs.empty()?nullptr:&inputs,&interpolation,false,depthClip,lineWidth,{},semantic,false,clipPlanes,
            false,conservative,frontCCW,drawableProjection,projectedStreamOutput,fixedCapture,sidecar))return false;
    }
    if(!shaderModuleVariant(applicationPixel.data(),static_cast<UINT>(applicationPixel.size()),ShaderStage::Fragment,projected,flags,
        ModuleVariant::ForcedTriangleCoverage,settings,nullptr,semantic,{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,
        nullptr,0,0,{},nullptr,0,{},nullptr,nullptr,sidecar))return false;
    sampleFrequency=(flags&1u)!=0;
    if(visibilityQuery)visibilityQuery->clear();
    if(visibilityQuery&&!sampleFrequency){
        UINT queryFlags=0;
        if(!shaderModuleVariant(applicationPixel.data(),static_cast<UINT>(applicationPixel.size()),ShaderStage::Fragment,*visibilityQuery,queryFlags,
            ModuleVariant::ForcedTriangleCoverage,settings|0x40000000u|(earlyLogicalVisibility?0x10000000u:0u),nullptr,semantic)||visibilityQuery->empty())return false;
    }
    if(!sidecar&&!geometryStreamVariant(preRaster,primitive,cull,conservative?&projected:&applicationPixel,geometry,clip,order.empty()?nullptr:&order,nullptr,false,
        inputs.empty()?nullptr:&inputs,&interpolation,false,depthClip,lineWidth,{},semantic,sampleFrequency&&(!conservative||dynamicPattern),clipPlanes,
        producerStage==ShaderStage::Geometry,conservative,frontCCW,drawableProjection,projectedStreamOutput,fixedCapture,sidecar))return false;
    if(producerStage==ShaderStage::Geometry){
        std::vector<SignatureField> streamSignature;
        if(projectedStreamOutput&&!signature(geometry,0x3147534fu,streamSignature,false,false,true))return false;
        std::vector<std::uint8_t> composed;
        if(!shaderModuleVariant(preRaster.data(),static_cast<UINT>(preRaster.size()),ShaderStage::Geometry,composed,flags,
            ModuleVariant::GeometryProjection,0,nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,
            nullptr,0,0,{},nullptr,0,{},nullptr,&geometry))return false;
        if(projectedStreamOutput){
            std::vector<SignatureField> actual;
            if(!signature(composed,0x3147534fu,actual,false,false,true)||!sameSignature(streamSignature,actual))return false;
        }
        geometry=std::move(composed);projectedProducer.clear();
    }
    return true;
}

bool shaderWritesCoverage(const std::vector<std::uint8_t> &dxil)
{return signatureSystemValue(dxil,0x3147534fu,D3D_NAME_COVERAGE);}

bool shaderWritesClipDistance(const std::vector<std::uint8_t> &dxil)
{return signatureSystemValue(dxil,0x3147534fu,D3D_NAME_CLIP_DISTANCE);}

bool shaderWritesViewportIndex(const std::vector<std::uint8_t> &dxil)
{return signatureSystemValue(dxil,0x3147534fu,D3D_NAME_VIEWPORT_ARRAY_INDEX);}

bool shaderUsesWaveOps(const std::vector<std::uint8_t> &dxil)
{
    const std::uint8_t *part=nullptr;std::size_t size=0;
    return containerPart(dxil,0x30494653u,part,size)&&size>=8&&(readWord(part)&0x4000u)!=0;
}
bool shaderGuardBandVariant(const std::vector<std::uint8_t> &dxil,std::vector<std::uint8_t> &variant)
{
    UINT flags=0;return shaderModuleVariant(dxil.data(),static_cast<UINT>(dxil.size()),ShaderStage::Vertex,
        variant,flags,ModuleVariant::GuardBand);
}

std::uint32_t shaderHullInputCount(const std::vector<std::uint8_t> &hull)
{
    const std::uint8_t *psv=nullptr;std::size_t psvBytes=0;
    if(!containerPart(hull,0x30565350u,psv,psvBytes)||psvBytes<20||readWord(psv)<16||
        readWord(psv)>psvBytes-4)return 0;
    const auto count=readWord(psv+4);return count<=32?count:0;
}

bool shaderDomainInputRowsVariant(const std::vector<std::uint8_t> &domain,std::vector<std::uint8_t> &variant)
{
    UINT flags=0;
    return shaderModuleVariant(domain.data(),static_cast<UINT>(domain.size()),ShaderStage::Domain,variant,flags,ModuleVariant::DomainInputRows);
}

bool shaderPruneStageLinkage(ShaderStage producerStage,const std::vector<std::uint8_t> &producer,
    const std::vector<std::uint8_t> &consumer,std::vector<std::uint8_t> &projectedProducer,
    std::vector<std::uint8_t> &projectedConsumer,std::vector<std::uint8_t> *capture)
{
    if(producerStage!=ShaderStage::Vertex&&producerStage!=ShaderStage::Hull&&producerStage!=ShaderStage::Geometry)return false;
    const auto consumerStage=producerStage==ShaderStage::Vertex?ShaderStage::Hull:
        producerStage==ShaderStage::Geometry?ShaderStage::Fragment:ShaderStage::Domain;
    std::vector<SignatureField> inputs,outputs;
    if(!signature(producer,0x3147534fu,outputs)||outputs.size()<VertexInputElements||
        !signature(consumer,0x31475349u,inputs))return false;
    UINT flags=0;
    if(inputs.size()>=VertexInputElements){
        if(!shaderModuleVariant(consumer.data(),static_cast<UINT>(consumer.size()),consumerStage,projectedConsumer,
            flags,ModuleVariant::VertexInputs))return false;
        inputs.clear();
        if(!signature(projectedConsumer,0x31475349u,inputs))return false;
    }
    if(inputs.empty()||inputs.back().reg>=outputs.back().reg)return false;
    const auto project=[&](const auto &source,auto &target){
        outputs.clear();
        return shaderModuleVariant(source.data(),static_cast<UINT>(source.size()),producerStage,target,
            flags,ModuleVariant::AttachmentOutputs,inputs.back().reg+1)&&
            signature(target,0x3147534fu,outputs)&&sameSignature(outputs,inputs);
    };
    if(!project(producer,projectedProducer))return false;
    if(capture){
        std::vector<std::uint8_t> projected;
        if(!project(*capture,projected))return false;
        *capture=std::move(projected);
    }
    return true;
}
bool shaderIsolineVariants(const std::vector<std::uint8_t> &hull,const std::vector<std::uint8_t> &domain,
    std::vector<std::uint8_t> &projectedHull,std::vector<std::uint8_t> &projectedDomain)
{
    std::uint32_t kind=0;
    if(shaderTessellationOutputPrimitive(hull,&kind)!=2||kind!=1)return false;
    UINT partition=0,flags=0;
    if(!shaderModuleVariant(hull.data(),static_cast<UINT>(hull.size()),ShaderStage::Hull,projectedHull,partition,
        ModuleVariant::Isoline)&&partition!=1&&partition!=2)return false;
    return shaderModuleVariant(domain.data(),static_cast<UINT>(domain.size()),ShaderStage::Domain,
        projectedDomain,flags,ModuleVariant::Isoline,partition);
}
bool shaderTessellationPointVariants(const std::vector<std::uint8_t> &hull,const std::vector<std::uint8_t> &domain,
    const StreamOutputWire &streamOutput,std::vector<std::uint8_t> &pointHull,std::vector<std::uint8_t> &pointDomain)
{
    std::uint32_t kind=0;
    if(shaderTessellationOutputPrimitive(hull,&kind)!=1)return false;
    std::uint32_t rows=0;
    if(streamOutput.rasterizedStream==UINT32_MAX&&!streamOutput.wide()){
        for(unsigned i=0;i<streamOutput.count;++i){
            const auto output=streamOutput.entry(i);
            if(output.reg>=32)return false;
            rows=std::max(rows,output.reg+1);
        }
    }
    UINT flags=0;
    return shaderModuleVariant(hull.data(),static_cast<UINT>(hull.size()),ShaderStage::Hull,pointHull,flags,
        ModuleVariant::TessellationPoints,kind)&&shaderTessellationOutputPrimitive(pointHull)==(kind==1?2u:3u)&&
        shaderModuleVariant(domain.data(),static_cast<UINT>(domain.size()),ShaderStage::Domain,pointDomain,flags,
            ModuleVariant::TessellationPoints,kind|(rows<<8));
}
bool shaderHullInputCountVariant(const std::vector<std::uint8_t> &hull,std::uint32_t count,
    std::vector<std::uint8_t> &variant)
{
    const auto prior=shaderHullInputCount(hull);if(!prior||count==prior||!count||count>32)return false;
    UINT flags=0;
    return shaderModuleVariant(hull.data(),static_cast<UINT>(hull.size()),ShaderStage::Hull,variant,flags,
        ModuleVariant::HullInputCount,count)&&shaderHullInputCount(variant)==count;
}

bool shaderGeometryPatchInputVariant(const std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &variant,
    std::vector<std::uint8_t> &hull,std::vector<std::uint8_t> &domain)
{
    hull.clear();domain.clear();
    const std::uint8_t *psv=nullptr;std::size_t size=0;
    if(!containerPart(geometry,0x30565350u,psv,size)||size<16||readWord(psv)<12||readWord(psv)>size-4)return false;
    const auto primitive=readWord(psv+4);
    if(primitive<8||primitive>39)return false;
    const auto width=primitive-7;
    UINT flags=0;
    if(width<geometryPatchInputPrimitives.size()&&geometryPatchInputPrimitives[width])
        return shaderModuleVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,variant,flags,
            ModuleVariant::GeometryPatchInput);
    const auto rows=(width+1)/2;
    std::vector<SignatureField> fields;
    if(!signature(geometry,0x31475349u,fields,true)||fields.size()>32/rows)return false;
    std::string control="struct Control {\n",payload="struct Payload {\n",assign;
    unsigned endpoint=UINT_MAX;
    for(unsigned i=0;i<fields.size();++i){
        const auto &field=fields[i];const auto *base=signatureFieldType(field);
        if(!base||field.reg!=i||!identifier(field.name)||field.minPrecision||field.systemValue||
            (field.mask&(field.mask+1)))return false;
        unsigned cols=0;for(auto m=field.mask;m;m>>=1)++cols;
        const auto name="value"+std::to_string(i);
        const auto type=std::string(base)+(cols==1?"":std::to_string(cols));
        control+=type+" "+name+" : "+field.name+std::to_string(field.index)+";\n";
        if(endpoint==UINT_MAX&&cols<4)endpoint=i;
        const auto outputType=endpoint==i?std::string(base)+std::to_string(cols+1):type;
        payload+=outputType+" "+name+"["+std::to_string(rows)+"] : ASB_PATCH"+std::to_string(i*rows)+";\n";
        const auto value="p[index]."+name;
        assign+="o."+name+"[i]="+(endpoint==i?outputType+"("+value+",side)":value)+";\n";
    }
    if(endpoint==UINT_MAX)return false;
    const auto count=std::to_string(width);
    control+="};\nstruct Factors { float edges[2] : SV_TessFactor; };\n";
    const auto hs=control+
        "Factors factors(InputPatch<Control,"+count+"> p){ Factors f; f.edges[0]=1; f.edges[1]=1; return f; }\n"
        "[domain(\"isoline\")][partitioning(\"integer\")][outputtopology(\"line\")][maxtessfactor(1.0)]"
        "[outputcontrolpoints("+count+")][patchconstantfunc(\"factors\")]\n"
        "Control main(InputPatch<Control,"+count+"> p, uint i:SV_OutputControlPointID){ return p[i]; }\n";
    const auto ds=control+payload+"};\n[domain(\"isoline\")]\n"
        "Payload main(Factors f, float2 uv:SV_DomainLocation, const OutputPatch<Control,"+count+"> p){\n"
        "Payload o; uint side=uint(uv.x); [unroll] for(uint i=0;i<"+std::to_string(rows)+";i++){\n"
        "uint index=min(2*i+side,"+count+"u-1);\n"+assign+"} return o; }\n";
    const auto factory=assemblerFactory();if(!factory)return false;
    const auto compile=[&](const std::string &source,const wchar_t *profile,std::vector<std::uint8_t> &bytes){
        const auto blob=compileGeneratedShader(factory,source,profile,true);
        if(!blob)return false;
        const auto *start=static_cast<const std::uint8_t *>(blob->GetBufferPointer());
        bytes.assign(start,start+blob->GetBufferSize());return true;
    };
    if(!compile(hs,L"hs_6_0",hull)||!compile(ds,L"ds_6_0",domain)||shaderHullInputCount(hull)!=width||
        !shaderModuleVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,variant,flags,
            ModuleVariant::GeometryPatchInput,endpoint+1))return false;
    std::vector<SignatureField> hullInputs,hullOutputs,domainInputs,domainOutputs,geometryInputs;
    return signature(hull,0x31475349u,hullInputs)&&sameSignature(fields,hullInputs)&&
        signature(hull,0x3147534fu,hullOutputs)&&signature(domain,0x31475349u,domainInputs)&&sameSignature(hullOutputs,domainInputs)&&
        signature(domain,0x3147534fu,domainOutputs)&&signature(variant,0x31475349u,geometryInputs,true)&&
        sameSignature(domainOutputs,geometryInputs);
}

bool rasterBarycentricPipelineVariants(const std::vector<std::uint8_t> &vertex,const std::vector<std::uint8_t> &fragment,
    std::uint32_t topology,std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment)
{
    const std::uint8_t *features=nullptr;std::size_t featureBytes=0;
    if(!containerPart(fragment,0x30494653u,features,featureBytes)||featureBytes<8||!(readWord(features)&0x20000u))return false;
    std::vector<RasterInputProjection> inputs;
    std::vector<RasterInputInterpolation> interpolation;
    UINT flags=0;
    if(!shaderModuleVariant(fragment.data(),static_cast<UINT>(fragment.size()),ShaderStage::Fragment,projectedFragment,flags,
        ModuleVariant::RasterInputPlan,0,nullptr,{},{},nullptr,nullptr,nullptr,&inputs,&interpolation))return false;
    nameRasterInputProjections(vertex,fragment,inputs);
    if(!geometryStreamVariant(vertex,topology,{},&fragment,geometry,{},nullptr,nullptr,false,&inputs,&interpolation))return false;
    return shaderModuleVariant(fragment.data(),static_cast<UINT>(fragment.size()),ShaderStage::Fragment,projectedFragment,flags,
        ModuleVariant::RasterInput,0,nullptr,{},{},nullptr,nullptr,nullptr,&inputs);
}

bool shaderFixedDepthBiasVariant(const std::vector<std::uint8_t> &fragment,std::vector<std::uint8_t> &variant)
{
    UINT flags=0;
    return shaderModuleVariant(fragment.data(),static_cast<UINT>(fragment.size()),ShaderStage::Fragment,variant,flags,
        ModuleVariant::FixedDepthBias);
}

bool shaderStreamOutputInstanceVariant(const std::vector<std::uint8_t> &vertex,std::vector<std::uint8_t> &variant,bool forward)
{
    UINT flags=0;
    return shaderModuleVariant(vertex.data(),static_cast<UINT>(vertex.size()),ShaderStage::Vertex,variant,flags,
        ModuleVariant::StreamOutputInstance,forward?1u:0u);
}

bool shaderStreamOutputCaptureVariant(ShaderStage stage,const std::vector<std::uint8_t> &shader,const StreamOutputWire &streamOutput,
    std::vector<std::uint8_t> &variant,UINT &maxVertices,bool captureDrawInstance,bool legacyStreams)
{
    return shaderModuleVariant(shader.data(),static_cast<UINT>(shader.size()),stage,variant,maxVertices,
        ModuleVariant::Query,(captureDrawInstance?64u:0u)|(legacyStreams?256u:0u),nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,0,0,{},nullptr,0,{},&streamOutput);
}

bool shaderStreamOutputControlFlowVariant(const std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &variant)
{
    UINT flags=0;
    return shaderModuleVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,variant,flags,
        ModuleVariant::StreamOutputControlFlow,1);
}

bool shaderStreamOutputMarkerVariant(const std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &variant,ShaderOutputWire &marker)
{
    UINT reg=0;
    if(!shaderModuleVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,variant,reg,
        ModuleVariant::StreamOutputMarker))return false;
    marker={0,reg,1,0};
    return true;
}

bool tessellationPassthroughVariant(const std::vector<std::uint8_t> &hull,
    const std::vector<std::uint8_t> &domain,std::vector<std::uint8_t> &geometry,ShaderOutputWire *validity,
    const std::vector<std::uint8_t> *fragment,std::vector<std::uint8_t> *linkedDomain,bool tessellatedPoints)
{
    std::uint32_t kind=0;
    const auto primitive=shaderTessellationOutputPrimitive(hull,&kind);
    if(!geometryStreamVariant(domain,primitive,{},fragment,geometry,{},nullptr,validity,tessellatedPoints?kind:0))return false;
    if(!linkedDomain)return true;
    linkedDomain->clear();
    const bool routed=signatureSystemValue(domain,0x3147534fu,4)||signatureSystemValue(domain,0x3147534fu,5);
    std::string semantic="ASB_INTERNAL_TESS_STATS_LINK";
    while(signatureSemanticName(domain,0x3147534fu,semantic+"_LAYER")||
        signatureSemanticName(domain,0x3147534fu,semantic+"_VIEWPORT"))semantic+="X";
    std::vector<std::uint8_t> linkedGeometry;
    std::vector<std::uint32_t> inputOrder;
    UINT domainIndices=0,geometryIndices=0;
    const auto geometryStatus=shaderViewInstanceVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,
        0,linkedGeometry,nullptr,0,1,semantic,&geometryIndices,0,{},nullptr,&inputOrder);
    if(FAILED(geometryStatus)||inputOrder.empty()||(routed&&geometryStatus!=S_OK))return false;
    const auto domainStatus=shaderViewInstanceVariant(domain.data(),static_cast<UINT>(domain.size()),ShaderStage::Domain,
        0,*linkedDomain,nullptr,0,2,semantic,&domainIndices,0,{},nullptr,&inputOrder);
    if(FAILED(domainStatus)||(routed&&(domainStatus!=S_OK||!domainIndices))||geometryIndices!=domainIndices)return false;
    std::vector<std::uint8_t> legalized;
    if(!linkedDomain->empty()&&shaderDomainInputRowsVariant(*linkedDomain,legalized))*linkedDomain=std::move(legalized);
    if(geometryStatus==S_OK)geometry=std::move(linkedGeometry);
    return true;
}

bool meshCullDistancePipelineVariants(const std::vector<std::uint8_t> &mesh,const std::vector<std::uint8_t> *fragment,
    std::vector<std::uint8_t> &projectedMesh,std::vector<std::uint8_t> &projectedFragment)
{
    projectedMesh.clear();projectedFragment.clear();
    if(!signatureSystemValue(mesh,0x3147534fu,3))return false;
    std::string name="ASB_MESH_CULL_DISTANCE";
    const auto occupied=[&](const std::string &value){
        return signatureSemanticName(mesh,0x3147534fu,value)||signatureSemanticName(mesh,0x31475349u,value)||
            signatureSemanticName(mesh,0x31475350u,value)||(fragment&&(signatureSemanticName(*fragment,0x3147534fu,value)||signatureSemanticName(*fragment,0x31475349u,value)));
    };
    while(occupied(name))name+='X';
    UINT flags=0;
    if(!shaderModuleVariant(mesh.data(),static_cast<UINT>(mesh.size()),ShaderStage::Mesh,
        projectedMesh,flags,ModuleVariant::MeshCullDistance,0,nullptr,name))return false;
    return !fragment||!signatureSystemValue(*fragment,0x31475349u,3)||
        shaderModuleVariant(fragment->data(),static_cast<UINT>(fragment->size()),ShaderStage::Fragment,
            projectedFragment,flags,ModuleVariant::MeshCullDistance,0,nullptr,name);
}

bool geometryDistanceLinkageVariants(const std::vector<std::uint8_t> &vertex,const std::vector<std::uint8_t> &geometry,
    std::vector<std::uint8_t> &projectedVertex,std::vector<std::uint8_t> &projectedGeometry)
{
    projectedVertex.clear();projectedGeometry.clear();
    const auto linked=[&](unsigned value){
        return signatureSystemValue(vertex,0x3147534fu,value)&&signatureSystemValue(geometry,0x31475349u,value);
    };
    if(!linked(D3D_NAME_CLIP_DISTANCE)&&!linked(D3D_NAME_CULL_DISTANCE))return false;
    std::string clip="ASB_INTERSTAGE_CLIP_DISTANCE",cull="ASB_INTERSTAGE_CULL_DISTANCE";
    const auto occupied=[&](const std::string &name){
        return signatureSemanticName(vertex,0x31475349u,name)||signatureSemanticName(vertex,0x3147534fu,name)||
            signatureSemanticName(geometry,0x31475349u,name)||signatureSemanticName(geometry,0x3147534fu,name);
    };
    while(occupied(clip))clip+='X';
    while(occupied(cull))cull+='X';
    UINT flags=0;
    return shaderModuleVariant(vertex.data(),static_cast<UINT>(vertex.size()),ShaderStage::Vertex,projectedVertex,flags,
        ModuleVariant::CullDistance,2,nullptr,cull,clip)&&
        shaderModuleVariant(geometry.data(),static_cast<UINT>(geometry.size()),ShaderStage::Geometry,projectedGeometry,flags,
        ModuleVariant::CullDistance,1,nullptr,cull,clip);
}

bool cullDistancePipelineVariants(const std::vector<std::uint8_t> &producer,ShaderStage stage,
    const std::vector<std::uint8_t> *vertex,const std::vector<std::uint8_t> *hull,const std::vector<std::uint8_t> *domain,
    const std::vector<std::uint8_t> *fragment,std::uint32_t topology,std::vector<std::uint8_t> &projectedProducer,
    std::vector<std::uint8_t> &geometry,std::vector<std::uint8_t> &projectedFragment,
    std::vector<std::uint8_t> &projectedVertex,std::vector<std::uint8_t> &projectedHull,std::vector<std::uint8_t> &projectedDomain)
{
    projectedProducer.clear();geometry.clear();projectedFragment.clear();projectedVertex.clear();projectedHull.clear();projectedDomain.clear();
    const bool applicationGeometry=stage==ShaderStage::Geometry;
    const bool tessellated=stage==ShaderStage::Domain||(applicationGeometry&&hull&&domain);
    const auto primitive=applicationGeometry?geometryOutputVertices(producer.data(),producer.size()):
        hull?shaderTessellationOutputPrimitive(*hull):topology;
    const bool cull=signatureSystemValue(producer,0x3147534fu,D3D_NAME_CULL_DISTANCE);
    if(!cull){
        if(!applicationGeometry||tessellated||!signatureSystemValue(producer,0x3147534fu,D3D_NAME_CLIP_DISTANCE))return false;
        std::vector<SignatureField> fields;
        if(!signature(producer,0x3147534fu,fields,false,true))return false;
        unsigned planes=0;
        for(const auto &field:fields)if(field.systemValue==D3D_NAME_CLIP_DISTANCE)
            for(auto mask=field.mask;mask;mask>>=1)planes+=mask&1u;
        if(planes<2)return false;
    }
    if((stage!=ShaderStage::Vertex&&!vertex)||(stage==ShaderStage::Domain&&!hull)||
        (applicationGeometry&&(primitive!=3||bool(hull)!=bool(domain))))return false;
    std::string name,clip;
    std::vector<std::uint32_t> order;
    unsigned clipPlanes=0;
    if(!projectRasterDistanceStages(producer,stage,fragment,projectedProducer,projectedFragment,name,clip,order,clipPlanes,
        false,stage==ShaderStage::Vertex?2u:3u,stage==ShaderStage::Vertex?nullptr:vertex,hull,applicationGeometry?domain:nullptr))return false;
    const auto project=[&](const std::vector<std::uint8_t> &source,ShaderStage type,UINT linkage,std::vector<std::uint8_t> &out){
        for(unsigned slot=0;slot<2;++slot){
            if(!(linkage&(1u<<slot)))continue;
            const auto kind=slot?0x3147534fu:0x31475349u;
            for(unsigned value=2;value<=5;++value)if(signatureSystemValue(source,kind,value)){
                UINT flags=0;
                return shaderModuleVariant(source.data(),static_cast<UINT>(source.size()),type,out,flags,
                    ModuleVariant::CullDistance,linkage,nullptr,name,clip);
            }
        }
        return true;
    };
    if(stage!=ShaderStage::Vertex&&!project(*vertex,ShaderStage::Vertex,2,projectedVertex))return false;
    if(tessellated&&!project(*hull,ShaderStage::Hull,3,projectedHull))return false;
    if(applicationGeometry&&domain&&!project(*domain,ShaderStage::Domain,3,projectedDomain))return false;
    if(!geometryStreamVariant(projectedProducer,primitive,name,fragment,geometry,clip,&order,nullptr,false,nullptr,nullptr,
        false,true,1.0f,{},{},false,0,applicationGeometry))return false;
    if(applicationGeometry){
        UINT flags=0;
        std::vector<std::uint8_t> composed;
        if(!shaderModuleVariant(projectedProducer.data(),static_cast<UINT>(projectedProducer.size()),ShaderStage::Geometry,composed,flags,
            ModuleVariant::GeometryProjection,0,nullptr,{},{},nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,
            nullptr,0,0,{},nullptr,0,{},nullptr,&geometry))return false;
        geometry=std::move(composed);projectedProducer.clear();
    }
    return true;
}

} // namespace asb::ddi
