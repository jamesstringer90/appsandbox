#include "gpupv-transport.h"
#include "../transport/shader-cache.h"
#include "gpu-rpc.h"
#include "ddi-trace.h"
#include "shader-ingress.h"
#include <cstring>
#include <algorithm>
#include <array>
#include <string>

namespace asb {

static uint64_t loadCompletionValue(const uint64_t *value)
{
#if defined(_WIN32)
    return static_cast<uint64_t>(_InterlockedCompareExchange64(
        reinterpret_cast<volatile LONG64 *>(const_cast<uint64_t *>(value)),0,0));
#else
    return __atomic_load_n(value, __ATOMIC_SEQ_CST);
#endif
}

#if defined(_WIN32)
static int completionMappingFault(const EXCEPTION_POINTERS *exception, const QueueCompletionWire *wire,
                                  const AsbD3DBackend &transport)
{
    const auto &record = *exception->ExceptionRecord;
    if (!transport.usesHdv() || (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION &&
        record.ExceptionCode != EXCEPTION_IN_PAGE_ERROR) || record.NumberParameters < 2 ||
        record.ExceptionInformation[1] - reinterpret_cast<ULONG_PTR>(wire) >= sizeof(*wire))
        return EXCEPTION_CONTINUE_SEARCH;
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

HRESULT GpuPvTransport::call(DeviceOperation operation, const std::uint64_t (&args)[8],
                             const void *input, UINT bytes, DeviceReply &reply, void *output, UINT capacity)
{
    static_assert(sizeof(DeviceRequest) == sizeof(AsbD3DRequest));
    static_assert(sizeof(DeviceReply) == sizeof(AsbD3DReply));
    AsbD3DReply result{};
    const auto status = transport_.call(static_cast<std::uint32_t>(operation), args,
                                        input, bytes, &result, output, capacity);
    std::memcpy(&reply, &result, sizeof(reply));
    if (FAILED(status) || operation == DeviceOperation::CreateDevice || operation == DeviceOperation::QueryDeviceInfo)
        traceDdi("GpuPvRpc", static_cast<UINT>(operation), bytes, status);
    return status;
}

HRESULT GpuPvTransport::open()
{
    if (device_ || FAILED(negotiation_))
        return negotiation_;
    HRESULT status = transport_.open();
    traceDdi("GpuPvTransport.open", 0, 0, status);
    if (FAILED(status))
        return status;
    std::uint64_t args[8] = {GetCurrentProcessId()};
#if defined(_WIN32)
    std::wstring executable(32768,L'\0');
    const auto length=GetModuleFileNameW(nullptr,executable.data(),static_cast<DWORD>(executable.size()));
    if(length&&length<executable.size()){
        executable.resize(length);
        const auto separator=executable.find_last_of(L"\\/");
        const auto *name=executable.c_str()+(separator==std::wstring::npos?0:separator+1);
        std::array<char,DeviceApplicationNameBytes> encoded{};
        if(WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,name,-1,
            encoded.data(),static_cast<int>(encoded.size()),nullptr,nullptr))
            std::memcpy(args+1,encoded.data(),encoded.size());
    }
#else
    std::array<char, 32768> executable{};
    const auto length = readlink("/proc/self/exe", executable.data(), executable.size() - 1);
    if (length > 0 && static_cast<size_t>(length) < executable.size() - 1) {
        const char *name = strrchr(executable.data(), '/');
        name = name ? name + 1 : executable.data();
        if (strlen(name) < DeviceApplicationNameBytes)
            std::memcpy(args + 1, name, strlen(name) + 1);
    }
#endif
    DeviceReply reply{};
    status = call(DeviceOperation::CreateDevice, args, nullptr, 0, reply);
    if (SUCCEEDED(status)) {
        const bool hdv = transport_.usesHdv();
        const auto missing = (hdv ? RequiredTransportFeatures : RequiredMetalFeatures) & ~reply.values[1];
        const auto missingExtended = (hdv ? RequiredExtendedTransportFeatures : RequiredExtendedMetalFeatures) & ~reply.values[5];
        if (!reply.values[0] || missing || missingExtended) {
            negotiation_ = reply.values[0] ? DXGI_ERROR_UNSUPPORTED : E_UNEXPECTED;
            traceDdi("GpuPvTransport.missingFeatures", missing, missingExtended, negotiation_);
            return negotiation_;
        }
        if (hdv) {
            waveWidth_ = static_cast<UINT>(reply.values[7]);
            totalLanes_ = static_cast<UINT>(reply.values[7] >> 32);
            if (waveWidth_ < 4 || waveWidth_ > 128 || (waveWidth_ & (waveWidth_ - 1)) ||
                totalLanes_ < waveWidth_ || totalLanes_ % waveWidth_)
                return negotiation_ = DXGI_ERROR_UNSUPPORTED;
        }
        device_ = reply.values[0];
        linearLayouts_.fill({});
        transportFeatures_ = reply.values[1];
        extendedTransportFeatures_ = hdv ? hdvWireFeatures(reply.values[5]) : reply.values[5];
#if !defined(_WIN32)
        extendedTransportFeatures_ &= ~ExtendedTransportFeatureSystemMemory;
#endif
        shaderObjectBudget_=dxil::shaderCacheBudget();
        if((transportFeatures_&TransportFeatureLargeSamplerHeaps)&&reply.values[2]>=4000&&
            reply.values[2]<=UINT32_MAX/(directSamplerMetadataRegister+1)&&reply.values[3]>=2048&&reply.values[3]<=reply.values[2]){
            samplerHeapCapacity_=static_cast<std::uint32_t>(reply.values[2]);
            staticSamplerHeapCapacity_=static_cast<std::uint32_t>(reply.values[3]);
            traceDdi("NativeSamplerHeapLimits",samplerHeapCapacity_,staticSamplerHeapCapacity_,S_OK);
        }else transportFeatures_&=~TransportFeatureLargeSamplerHeaps;
        if((transportFeatures_&TransportFeatureInterface102)&&reply.values[4]&&(reply.values[4]&1u)&&
            reply.values[4]<=UINT32_MAX)noOutputSampleCounts_=static_cast<std::uint32_t>(reply.values[4]);
        else transportFeatures_&=~TransportFeatureInterface102;
        // The existing GPU-PV transport correlates the genuine ARM
        // virtual counter and Windows QPC for KMT clock calibration.
        // Publish the real process anchor after the first native RPC has
        // established its kernel lease; the runtime owns the D3D12 call.
        const auto clockStatus=transport_.publish_clock_anchor();
        traceDdi("GpuPvTransport.clockAnchor",device_,0,clockStatus);
    }
    return status;
}

HRESULT GpuPvTransport::createQueue(std::uint64_t &queue,MappedBuffer &completion)
{
    queue = 0;
    const auto mappedStatus=createMappedBuffer(sizeof(QueueCompletionWire),completion);
    if(FAILED(mappedStatus)&&mappedStatus!=E_OUTOFMEMORY&&mappedStatus!=DXGI_ERROR_UNSUPPORTED)return mappedStatus;
    if(SUCCEEDED(mappedStatus)){
        if(reinterpret_cast<std::uintptr_t>(completion.allocation.cpu)%alignof(QueueCompletionWire)){
            const auto released=releaseMappedBuffer(completion);
            if(FAILED(released))return released;
        }else if(!transport_.usesHdv())std::memset(completion.allocation.cpu,0,sizeof(QueueCompletionWire));
    }
    const std::uint64_t args[8] = {device_,completion.object};
    DeviceReply reply{};
    const HRESULT status = call(DeviceOperation::CreateQueue, args, nullptr, 0, reply);
    if (SUCCEEDED(status))
        queue = reply.values[0];
    return SUCCEEDED(status) && !queue ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::createBuffer(std::uint64_t length, BufferStorage storage,
                                     std::uint64_t &buffer, std::uint64_t &gpuAddress)
{
    buffer = gpuAddress = 0;
    const std::uint64_t args[8] = {device_, length, static_cast<std::uint64_t>(storage)};
    DeviceReply reply{};
    const HRESULT status = call(DeviceOperation::CreateBuffer, args, nullptr, 0, reply);
    if (SUCCEEDED(status)) {
        buffer = reply.values[0];
        gpuAddress = reply.values[1];
    }
    return SUCCEEDED(status) && !buffer ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::createMappedBuffer(std::uint64_t length, MappedBuffer &buffer,
                                           bool alignGpuAddress, bool externalHeap, bool writeCombine, void *pages,
                                           bool existing)
{
    if (!device_ || buffer.object || buffer.allocation.allocation || !length ||
        (externalHeap && (!alignGpuAddress || !externalHeapSupported())) ||
        (writeCombine && !alignGpuAddress))
        return E_INVALIDARG;
    AsbD3DReply reply{};
    const auto allocate=[&]{return transport_.create_shared_allocation(device_, length,
        ASB_D3D_BUFFER_CPU_READ_WRITE, &buffer.allocation, &reply, alignGpuAddress, alignGpuAddress,
        externalHeap,writeCombine,pages,existing);};
    auto status = allocate();
    if(status==E_OUTOFMEMORY){
        bool reclaimed=false;
        const auto collected=collectMappedRetirements(reclaimed);
        if(FAILED(collected))return collected;
        if(reclaimed)status=allocate();
    }
    if (FAILED(status))
        return status;
    buffer.object = reply.values[0];
    buffer.gpuAddress = reply.values[1];
    const bool external = (buffer.allocation.surface.flags & ASB_SURFACE_EXTERNAL_HEAP) != 0;
    if (external && reply.values[2] != buffer.object)
        buffer.sparseHeap = reply.values[2];
    if (!buffer.object || !buffer.gpuAddress || !buffer.allocation.cpu ||
        buffer.allocation.logicalBytes < length ||
        (alignGpuAddress && (buffer.gpuAddress & 65535)) ||
        (external && (!externalHeap || !buffer.sparseHeap || buffer.allocation.arena || buffer.allocation.dataOffset ||
         buffer.allocation.surface.flags != (ASB_SURFACE_EXTERNAL_HEAP | (writeCombine ? ASB_SURFACE_CPU_WRITE_COMBINE : 0)) ||
         buffer.allocation.surface.bytes != buffer.allocation.logicalBytes))) {
        releaseMappedBuffer(buffer);
        return E_UNEXPECTED;
    }
    if (existing) {
        status = transport_.bind_existing_heap(buffer.allocation);
        if (FAILED(status)) {
            releaseMappedBuffer(buffer);
            return status;
        }
    }
    return S_OK;
}

HRESULT GpuPvTransport::importRuntimeMappedBuffer(const AsbStandardSurface &surface,
    std::uint64_t length,void *cpu,MappedBuffer &buffer)
{
    if(!device_||!cpu||!length||length>UINT64_MAX-65535||buffer.object||
        surface.kind!=ASB_SURFACE_KIND_BUFFER||
        surface.flags!=(ASB_SURFACE_SYSTEM_MEMORY|ASB_SURFACE_EXISTING_SYSMEM|ASB_SURFACE_WRITE_WATCH)||
        !systemMemorySupported()||!surface.resource_key||!surface.epoch)
        return E_INVALIDARG;
    buffer.allocation.surface=surface;
    buffer.allocation.logicalBytes=(length+65535)&~UINT64_C(65535);
    if(surface.bytes<buffer.allocation.logicalBytes){buffer={};return E_INVALIDARG;}
    buffer.allocation.cpu=cpu;
    AsbD3DReply reply{};
    const auto status=transport_.import_shared_aligned(device_,&buffer.allocation,&reply);
    if(FAILED(status)){buffer={};return status;}
    buffer.object=reply.values[0];buffer.gpuAddress=reply.values[1];
    if(!buffer.object||!buffer.gpuAddress||(buffer.gpuAddress&65535)){
        releaseMappedBuffer(buffer);return E_UNEXPECTED;
    }
    return S_OK;
}

HRESULT GpuPvTransport::releaseMappedBuffer(MappedBuffer &buffer)
{
    HRESULT status = S_OK;
    if (buffer.sparseHeap) {
        status = release(buffer.sparseHeap);
        buffer.sparseHeap = 0;
    }
    if(buffer.object&&buffer.allocation.arena){
        std::size_t examined=0;bool reclaimed=false;
        const auto batchStatus=retireMappedBatch(&buffer,examined,reclaimed);
        if(!buffer.object)return batchStatus;
        if(batchStatus!=E_OUTOFMEMORY)return batchStatus;
    }
    bool retired = false;
    if (buffer.object) {
        const std::uint64_t args[8] = {buffer.object};
        DeviceReply reply{};
        const auto remote = call(DeviceOperation::ReleaseMappedBuffer, args, nullptr, 0, reply);
        retired = SUCCEEDED(remote) && reply.values[0] == 1;
        if (SUCCEEDED(status)) status = remote;
    }
    if (buffer.allocation.allocation || (buffer.allocation.cpu && !(buffer.allocation.surface.flags & ASB_SURFACE_EXISTING_SYSMEM))) {
        // The host's Metal deallocator owns the native storage pin. Closing
        // the Windows mapping cannot recycle it while the GPU retains it.
        const auto freed = transport_.free_shared_buffer(&buffer.allocation, retired);
        if (SUCCEEDED(status))
            status = freed;
    }
    buffer = {};
    return status;
}

HRESULT GpuPvTransport::retireMappedBatch(MappedBuffer *current,std::size_t &examined,bool &reclaimed,
    std::uint64_t *releasedArenaBytes)
{
    examined=0;reclaimed=false;
    std::list<MappedBuffer> pending,next;
    if(current){
        try{next.push_back(*current);}
        catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
    }
    std::array<ObjectId,mappedRetirementBatch> ids{};
    AcquireSRWLockExclusive(&mappedRetirementLock_);
    while(examined<ids.size()&&!mappedRetirements_.empty()){
        ids[examined++]=mappedRetirements_.front().object;
        pending.splice(pending.end(),mappedRetirements_,mappedRetirements_.begin());
    }
    ReleaseSRWLockExclusive(&mappedRetirementLock_);
    if(!current&&!examined)return S_OK;
    const std::uint64_t args[8]={current?current->object:0,1};
    DeviceReply reply{};
    const auto remote=call(DeviceOperation::ReleaseMappedBuffer,args,
        examined?ids.data():nullptr,static_cast<UINT>(examined*sizeof(ObjectId)),reply);
    HRESULT status=remote;
    if(SUCCEEDED(remote)){
        std::size_t index=0;
        for(auto entry=pending.begin();entry!=pending.end();++index){
            if(reply.values[1+index/64]&(UINT64_C(1)<<(index%64))){
                const auto freed=transport_.free_shared_buffer(&entry->allocation,true,releasedArenaBytes);
                if(FAILED(freed)&&SUCCEEDED(status))status=freed;
                reclaimed|=SUCCEEDED(freed);
                entry=pending.erase(entry);
            }else ++entry;
        }
    }
    if(current){
        if(SUCCEEDED(remote)&&reply.values[0]==0)
            pending.splice(pending.end(),next);
        else{
            const auto freed=transport_.free_shared_buffer(&current->allocation,
                SUCCEEDED(remote)&&reply.values[0]==1);
            if(FAILED(freed)&&SUCCEEDED(status))status=freed;
        }
        *current={};
    }
    AcquireSRWLockExclusive(&mappedRetirementLock_);
    mappedRetirements_.splice(mappedRetirements_.end(),pending);
    ReleaseSRWLockExclusive(&mappedRetirementLock_);
    return status;
}

HRESULT GpuPvTransport::collectMappedRetirements(bool &reclaimed,std::uint64_t *releasedArenaBytes)
{
    reclaimed=false;
    AcquireSRWLockShared(&mappedRetirementLock_);
    auto remaining=mappedRetirements_.size();
    ReleaseSRWLockShared(&mappedRetirementLock_);
    while(remaining){
        std::size_t examined=0;bool batchReclaimed=false;
        const auto status=retireMappedBatch(nullptr,examined,batchReclaimed,releasedArenaBytes);
        if(FAILED(status))return status;
        reclaimed|=batchReclaimed;
        if(examined>=remaining||!examined)break;
        remaining-=examined;
    }
    return S_OK;
}

static void nativeAllocationTicket(AsbStandardSurface *allocation,std::uint64_t epoch,std::uint64_t bytes,
    const DeviceReply &reply)
{
    if(!allocation)return;
    *allocation={};
    if(!reply.values[0]||!bytes||reply.values[1]!=bytes)return;
    allocation->magic=ASB_STANDARD_SURFACE_MAGIC;
    allocation->version=ASB_STANDARD_SURFACE_VERSION;
    allocation->kind=ASB_SURFACE_KIND_NATIVE_HEAP;
    allocation->bytes=bytes;
    allocation->resource_key=reply.values[0];
    allocation->flags=ASB_SURFACE_NATIVE_ALLOCATION;
    allocation->epoch=epoch;
}

HRESULT GpuPvTransport::createTexture(const TextureDescription &description, std::uint64_t &texture, AsbStandardSurface *nativeAllocation)
{
    if(samplerFeedbackFormat(description.format)&&!samplerFeedbackSupported())return DXGI_ERROR_UNSUPPORTED;
    texture = 0;
    if(nativeAllocation){
        *nativeAllocation={};
        if(!nativeTextureSupported())return DXGI_ERROR_UNSUPPORTED;
    }
    const std::uint64_t args[8] = {device_,0,0,0,0,0,0,nativeAllocation?1u:0u};
    DeviceReply reply{};
    const auto allocate = [&] {
        const auto status = call(DeviceOperation::CreateTexture, args, &description,
                                 textureDescriptionWireBytes(description), reply);
        return SUCCEEDED(status) && !reply.values[0] ? E_UNEXPECTED : status;
    };
    auto status = allocate();
    if (status == E_OUTOFMEMORY) {
        std::uint64_t releasedArenaBytes = 0;
        bool reclaimed = false;
        HRESULT collected = S_OK;
        collected = collectMappedRetirements(reclaimed, &releasedArenaBytes);
        if (SUCCEEDED(collected))
            collected = transport_.trim_shared_buffer_arenas(releasedArenaBytes);
        if (FAILED(collected))
            status = collected;
        else if (releasedArenaBytes)
            status = allocate();
        traceDdi("CreateTexture.reclaimArenas", releasedArenaBytes, description.format, status);
    }
    if (SUCCEEDED(status)){
        texture = reply.values[0];
        if(nativeAllocation){
            if(!reply.values[1])return E_UNEXPECTED;
            AsbNativeTextureDescription ticket{};
            ticket.magic=ASB_STANDARD_SURFACE_MAGIC;ticket.version=ASB_STANDARD_SURFACE_VERSION;
            ticket.kind=ASB_SURFACE_KIND_NATIVE_TEXTURE;ticket.width=static_cast<UINT>(description.width);
            ticket.height=description.height;ticket.format=description.format;
            ticket.subresources=UINT(description.depthOrArraySize)<<16|description.mipLevels;
            ticket.bytes=reply.values[1];ticket.resource_key=texture;ticket.flags=ASB_SURFACE_NATIVE_ALLOCATION;
            ticket.resource_flags=description.flags;ticket.epoch=transport_.epoch();
            std::memcpy(nativeAllocation,&ticket,sizeof(ticket));
        }
    }
    return status;
}

static bool decodeLinearLayout(const TextureDescription &description,const DeviceReply &reply,
    unsigned first,LinearTextureLayout &layout)
{
    layout={};layout.bytes=reply.values[first];
    std::memcpy(layout.planes,&reply.values[first+1],sizeof(layout.planes));
    layout.fixedRowPitch=reply.values[first+3];layout.fixedImagePitch=reply.values[first+4];
    std::uint64_t total=0;LinearSubresourceLayout subresource{};
    return describeLinearTexture(description,layout,0,subresource,total)&&total==layout.bytes;
}

HRESULT GpuPvTransport::queryLinearTextureLayout(const TextureDescription &description,LinearTextureLayout &layout,
    UINT64 rowPitch,UINT64 imagePitch)
{
    if(samplerFeedbackFormat(description.format)&&!samplerFeedbackSupported())return DXGI_ERROR_UNSUPPORTED;
    layout={};
    const bool reusable=device_&&description.format<linearLayouts_.size()&&!rowPitch&&!imagePitch&&
        description.dimension>=D3D12_RESOURCE_DIMENSION_TEXTURE1D&&description.dimension<=D3D12_RESOURCE_DIMENSION_TEXTURE3D&&
        !description.layout&&!description.flags&&!description.castableCount;
    if(reusable){
        LinearTextureLayout cached{};
        {
            std::lock_guard<std::mutex> guard(formatMutex_);
            cached=linearLayouts_[description.format];
        }
        LinearSubresourceLayout first{};
        std::uint64_t bytes=0;
        if(cached.bytes&&describeLinearTexture(description,cached,0,first,bytes)&&bytes<=cached.bytes){
            const auto status=transport_.connection_status();
            if(FAILED(status))return status;
            layout=cached;
            layout.bytes=bytes;
            return S_OK;
        }
    }
    const std::uint64_t args[8]={device_,rowPitch,imagePitch}; DeviceReply reply{};
    const auto status=call(DeviceOperation::QueryLinearTextureLayout,args,&description,textureDescriptionWireBytes(description),reply);
    if(FAILED(status))return status;
    if(!decodeLinearLayout(description,reply,3,layout))return E_UNEXPECTED;
    if(reusable&&!layout.fixedRowPitch&&!layout.fixedImagePitch){
        std::lock_guard<std::mutex> guard(formatMutex_);
        auto &cached=linearLayouts_[description.format];
        if(layout.bytes>cached.bytes)cached=layout;
    }
    return S_OK;
}

HRESULT GpuPvTransport::createLinearTexture(ObjectId buffer,UINT64 offset,
    const TextureDescription &description,ObjectId &texture,LinearTextureLayout &layout)
{
    if(samplerFeedbackFormat(description.format)&&!samplerFeedbackSupported())return DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8]={buffer,offset,layout.fixedRowPitch,layout.fixedImagePitch};
    texture=0;layout={}; DeviceReply reply{};
    const auto status=call(DeviceOperation::CreateLinearTexture,args,&description,textureDescriptionWireBytes(description),reply);
    if(FAILED(status))return status;
    texture=reply.values[0];
    if(texture&&decodeLinearLayout(description,reply,3,layout))return S_OK;
    if(texture){release(texture);texture=0;}
    return E_UNEXPECTED;
}

HRESULT GpuPvTransport::createSampler(const D3D12_SAMPLER_DESC &description,UINT flags,
                                      std::uint64_t (&record)[3],std::uint64_t *companion,UINT *metadata,std::uint64_t *packedCompanion)
{
    static_assert(sizeof(D3D12_SAMPLER_DESC) == 52);
    if(flags&&!samplerCoordinatesSupported())return DXGI_ERROR_UNSUPPORTED;
    if(flags&~(SamplerUintBorder|SamplerNonNormalized))return E_INVALIDARG;
    const bool border=companion&&metadata&&customBorderSupported();
    const bool packed=border&&packedCompanion&&packedBorderSupported();
    const std::uint64_t args[8] = {device_,flags,packed?(pointMipReductionSupported()?3u:2u):border?1u:0u};
    DeviceReply reply{};
    const HRESULT status = call(DeviceOperation::CreateSampler, args,
                                &description, sizeof(description), reply);
    if (SUCCEEDED(status)){
        std::memcpy(record, reply.values, sizeof(record));
        if(border){
            std::memcpy(companion,reply.values+3,sizeof(record));
            *metadata=static_cast<UINT>(reply.values[6]);
            if(packed){
                const bool reduction=(*metadata&SamplerMetadataPointMipReduction)!=0;
                std::memcpy(packedCompanion,reduction?companion:record,sizeof(record));
                if((*metadata&SamplerMetadataPackedOpaqueBlack)||(reduction&&(*metadata&SamplerMetadataCustomBorder))){
                    if(!reply.values[7])return E_UNEXPECTED;
                    packedCompanion[0]=reply.values[7];
                }
            }
        }
    }
    return status;
}

HRESULT GpuPvTransport::importSurface(const AsbStandardSurface &surface, ObjectId &texture, const TextureDescription *initial)
{
    texture = 0;
    if(surface.kind==ASB_SURFACE_KIND_NATIVE_TEXTURE)
        return nativeTextureSupported()?importNativeHeap(surface,texture):DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8] = {device_};
    AsbD3DReply result{};
    const void *input = &surface;
    UINT bytes = sizeof(surface);
    std::array<std::byte, sizeof(surface) + sizeof(TextureDescription)> payload;
    if (initial && (surface.flags & ASB_SURFACE_UNORDERED_ACCESS)) {
        const auto length = textureDescriptionWireBytes(*initial);
        std::memcpy(payload.data(), &surface, sizeof(surface));
        std::memcpy(payload.data() + sizeof(surface), initial, length);
        bytes += length;
        input = payload.data();
    }
    const auto status = transport_.call(ASB_D3D_OPEN_PRIMARY_SURFACE, args, input, bytes, &result);
    if (SUCCEEDED(status)) texture = result.values[0];
    return SUCCEEDED(status) && !texture ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::queryAllocation(const TextureDescription &description,
    std::uint64_t requestedAlignment, std::uint64_t &bytes, std::uint64_t &alignment)
{
    if(samplerFeedbackFormat(description.format)&&!samplerFeedbackSupported())return DXGI_ERROR_UNSUPPORTED;
    bytes = UINT64_MAX;
    alignment = 65536;
    const bool tiled=tiledPlacementSupported()&&description.layout==D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    QuerySizes sizes{};
    const auto status = querySizes(DeviceOperation::QueryAllocation, &description,
                                   textureDescriptionWireBytes(description), sizes, requestedAlignment, tiled);
    if (SUCCEEDED(status)) {
        bytes = sizes[0];
        alignment = sizes[1];
    }
    return status;
}

HRESULT GpuPvTransport::createView(const ViewDescription &description,NativeViewRecord &record)
{
    record={};
    const bool sparse=sparseResidencySupported();
    const std::uint64_t args[8] = {device_,sparse?1u:0u};
    DeviceReply reply{};
    const auto result = call(DeviceOperation::CreateView, args, &description, sizeof(description), reply);
    if (SUCCEEDED(result))
        std::memcpy(&record,reply.values,sparse?sizeof(record):sizeof(record.view));
    return result;
}

HRESULT GpuPvTransport::queryRaytracingPrebuild(const void *input,UINT bytes,RaytracingPrebuildWire &sizes)
{
    sizes={};
    if(!input||bytes<sizeof(RaytracingInputsWire))return E_INVALIDARG;
    QuerySizes values{};
    const auto status = querySizes(DeviceOperation::QueryRaytracingPrebuild, input, bytes, values);
    if (SUCCEEDED(status)) sizes = {values[0], values[1], values[2]};
    return status;
}

HRESULT GpuPvTransport::querySizes(DeviceOperation operation, const void *input, UINT bytes, QuerySizes &sizes,
                                   std::uint64_t alignment, bool tiled)
{
    const auto connected = transport_.connection_status();
    if (FAILED(connected)) return connected;
    const std::uint64_t args[8] = {device_, alignment, tiled ? 1u : 0u};
    const std::uint64_t prefix[] = {static_cast<std::uint64_t>(operation), alignment, args[2]};
    const auto budget = shaderObjectBudget_ / 16;
    const auto cost = std::size_t(bytes) + sizeof(prefix) + sizeof(QuerySizes) + sizeof(std::string) + sizeof(void *) * 4;
    std::string key;
    if (cost <= budget) {
        try {
            key.reserve(sizeof(prefix) + bytes);
            key.assign(reinterpret_cast<const char *>(prefix), sizeof(prefix));
            key.append(static_cast<const char *>(input), bytes);
            std::lock_guard<std::mutex> guard(sizeQueryMutex_);
            const auto found = sizeQueries_.find(key);
            if (found != sizeQueries_.end()) {
                sizes = found->second;
                traceDdi(operation == DeviceOperation::QueryAllocation ? "AllocationCacheHit" : "RaytracingPrebuildCacheHit",
                         bytes, sizes[0]);
                return S_OK;
            }
        } catch (const std::bad_alloc &) { key.clear(); }
    }
    DeviceReply reply{};
    const auto status = call(operation, args, input, bytes, reply);
    if (SUCCEEDED(status)) {
        sizes = {reply.values[0], reply.values[1], reply.values[2]};
        if (!key.empty() && status == S_OK) {
            try {
                std::lock_guard<std::mutex> guard(sizeQueryMutex_);
                if (cost > budget - sizeQueryBytes_) {
                    sizeQueries_.clear();
                    sizeQueryBytes_ = 0;
                }
                if (sizeQueries_.try_emplace(std::move(key), sizes).second) sizeQueryBytes_ += cost;
            } catch (const std::bad_alloc &) {}
        }
    }
    return status;
}

HRESULT GpuPvTransport::createHeap(std::uint64_t bytes, bool bufferOnly, std::uint64_t &heap,UINT committedAlignment,
    AsbStandardSurface *nativeAllocation)
{
    heap = 0;
    if(committedAlignment&&(!tightAlignmentSupported()||!bufferOnly||committedAlignment!=4096))return E_INVALIDARG;
    const bool registered=nativeAllocation&&nativeAllocationSupported()&&bytes;
    const std::uint64_t args[8] = {device_, bytes, bufferOnly,committedAlignment,0,0,0,registered?bytes:0};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreateHeap, args, nullptr, 0, reply);
    if (SUCCEEDED(status)){
        heap = reply.values[0];
        if(registered)nativeAllocationTicket(nativeAllocation,transport_.epoch(),bytes,reply);
    }
    return SUCCEEDED(status) && !heap ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::createPlacedBuffer(std::uint64_t heap, std::uint64_t offset,
    std::uint64_t bytes, std::uint64_t &buffer, std::uint64_t &gpuAddress,
    std::uint32_t resourceFlags)
{
    buffer = gpuAddress = 0;
    const std::uint64_t args[8] = {heap, offset, bytes, resourceFlags};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreatePlacedBuffer, args, nullptr, 0, reply);
    if (SUCCEEDED(status)) {
        buffer = reply.values[0];
        gpuAddress = reply.values[1];
    }
    return SUCCEEDED(status) && !buffer ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::createPlacedTexture(std::uint64_t heap, std::uint64_t offset,
    const TextureDescription &description, std::uint64_t &texture,UINT *packedMips,UINT *packedTiles)
{
    if(samplerFeedbackFormat(description.format)&&!samplerFeedbackSupported())return DXGI_ERROR_UNSUPPORTED;
    texture = 0;
    const std::uint64_t args[8] = {heap, offset};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreatePlacedTexture, args, &description,
                             textureDescriptionWireBytes(description), reply);
    if (SUCCEEDED(status)){
        texture = reply.values[0];
        if(packedMips)*packedMips=static_cast<UINT>(reply.values[1]);
        if(packedTiles)*packedTiles=static_cast<UINT>(reply.values[2]);
    }
    return SUCCEEDED(status) && !texture ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::queryDeviceInfo(bool &unified, std::uint64_t &maxBufferLength, bool &tileBased,std::uint64_t *features,
    std::uint8_t *raytracingIdentifier)
{
    if(raytracingIdentifier)std::memset(raytracingIdentifier,0,32);
    const std::uint64_t args[8] = {device_};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::QueryDeviceInfo, args, nullptr, 0, reply);
    if (SUCCEEDED(status)) {
        unified = reply.values[0] != 0;
        maxBufferLength = reply.values[1];
        tileBased = reply.values[2] != 0;
        if(features)*features=reply.values[3];
        if(raytracingIdentifier&&(reply.values[3]&NativeFeatureRaytracingSerialization))
            std::memcpy(raytracingIdentifier,reply.values+4,32);
    }
    return status;
}

HRESULT GpuPvTransport::queryFormatInfo(std::uint32_t format, FormatInfo &info)
{
    const auto query = [&]() {
        const std::uint64_t args[8] = {device_, format};
        DeviceReply reply{};
        const auto status = call(DeviceOperation::QueryFormatInfo, args, nullptr, 0, reply);
        if (SUCCEEDED(status))
            info = {reply.values[0], reply.values[1], reply.values[2],
                static_cast<std::uint32_t>(reply.values[3]), static_cast<std::uint32_t>(reply.values[4]),
                static_cast<std::uint32_t>(reply.values[5]),reply.values[6],static_cast<std::uint32_t>(reply.values[7])};
        return status;
    };
    if (format >= formatCache_.size()) return query();
    std::lock_guard<std::mutex> guard(formatMutex_);
    if (cachedFormats_[format]) { info = formatCache_[format]; return S_OK; }
    const auto status = query();
    if (SUCCEEDED(status)) { formatCache_[format] = info; cachedFormats_.set(format); }
    return status;
}

HRESULT GpuPvTransport::createRootSignature(const void *description, UINT bytes, ObjectId &root,std::uint32_t *descriptorMetadata)
{
    root = 0;
    if(descriptorMetadata)*descriptorMetadata=0;
    const std::uint32_t metadata=descriptorMetadata
        ? ((descriptorMetadataSupported()||sparseResidencySupported())?DescriptorMetadataViews:0u)|(samplerMetadataSupported()?DescriptorMetadataSamplers:0u)|
            (customBorderSupported()?DescriptorMetadataBorder:0u)|
            (packedBorderSupported()?DescriptorMetadataPackedBorder:0u)|
            (packedBorderGateSupported()?DescriptorMetadataPackedStaticBorder:0u)|
            (pointMipReductionSupported()?DescriptorMetadataPointMipReduction:0u)|
            (unclampedViewsSupported()?DescriptorMetadataUnclampedViews:0u)|
            (structuredSrvTripleSupported()?DescriptorMetadataStructuredTriple:0u)|
            (sparseResidencySupported()?DescriptorMetadataSparse:0u)|
            (samplerFeedbackSupported()?(DescriptorMetadataViews|DescriptorMetadataSamplers|DescriptorMetadataFeedback):0u)|
            (viewInstancingSupported()?DescriptorMetadataViewRouting:0u)|
            (atomic64Supported()?DescriptorMetadataAtomic64:0u)|
            DescriptorMetadataStreamOutputInstances|
            (writableMultisampleSupported()?DescriptorMetadataWritableMultisample:0u)|
            (rayLocalMetadataSupported()?DescriptorMetadataRayLocal:0u) : 0u;
    const std::uint64_t args[8] = {device_,metadata,(transportFeatures_&TransportFeatureLargeSamplerHeaps)?samplerHeapCapacity_:0u};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreateRootSignature, args, description, bytes, reply);
    if (SUCCEEDED(status)){
        root = reply.values[0];
        if(descriptorMetadata)*descriptorMetadata=static_cast<std::uint32_t>(reply.values[1])&metadata;
    }
    return SUCCEEDED(status) && !root ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::createStateObject(const void *description,UINT bytes,ObjectId &object,ObjectId parent)
{
    object=0;
    DeviceReply reply{};
    HRESULT status;
    if(bytes>ASB_GPU_RPC_DATA_CAP){
        if(!description||bytes>ASB_D3D_BUFFER_MAX_BYTES)return E_INVALIDARG;
        MappedBuffer transfer{};
        status=createMappedBuffer(bytes,transfer);
        if(FAILED(status))return status;
        std::memcpy(transfer.allocation.cpu,description,bytes);
        const std::uint64_t args[8]={device_,parent,transfer.object,0,bytes};
        status=call(DeviceOperation::CreateStateObject,args,nullptr,0,reply);
        const auto retired=releaseMappedBuffer(transfer);
        if(SUCCEEDED(status)&&FAILED(retired)){
            if(reply.values[0])release(reply.values[0]);
            return retired;
        }
    }else{
        const std::uint64_t args[8]={device_,parent};
        status=call(DeviceOperation::CreateStateObject,args,description,bytes,reply);
    }
    if(SUCCEEDED(status))object=reply.values[0];
    return SUCCEEDED(status)&&!object?E_UNEXPECTED:status;
}

HRESULT GpuPvTransport::queryStateObject(ObjectId object,const void *name,UINT bytes,StateObjectQuery query,DeviceReply &reply)
{
    const std::uint64_t args[8]={device_,object,static_cast<std::uint64_t>(query)};
    return call(DeviceOperation::QueryStateObject,args,name,bytes,reply);
}


HRESULT GpuPvTransport::createShader(ShaderStage stage, const void *dxil, UINT bytes, ObjectId &shader,
    bool afterCoverage,bool capturePosition,const std::vector<std::uint8_t> *visibilityQuery)
{
    shader = 0;
    if(visibilityQuery&&(stage!=ShaderStage::Fragment||visibilityQuery->empty()||!logicalVisibilitySupported()))return E_INVALIDARG;
    std::string key;
    std::shared_ptr<ShaderObject> entry;
    if(shaderObjectBudget_&&dxil&&bytes){
        try{
            key.reserve(std::size_t(bytes)+9+(visibilityQuery?visibilityQuery->size():0));
            key.push_back(static_cast<char>(stage));
            key.push_back(static_cast<char>(atomic64Supported()));
            key.push_back(static_cast<char>(afterCoverage));
            key.push_back(static_cast<char>(capturePosition));
            key.push_back(static_cast<char>(visibilityQuery!=nullptr));
            key.append(reinterpret_cast<const char *>(&bytes),sizeof(bytes));
            key.append(static_cast<const char *>(dxil),bytes);
            if(visibilityQuery)key.append(reinterpret_cast<const char *>(visibilityQuery->data()),visibilityQuery->size());
            std::unique_lock<std::mutex> lock(shaderObjectMutex_);
            const auto found=shaderObjects_.find(key);
            if(found!=shaderObjects_.end()){
                auto existing=found->second;
                ++existing->waiters;
                existing->ready.wait(lock,[&]{return existing->complete;});
                --existing->waiters;
                if(existing->reusable){
                    const auto connected=transport_.connection_status();
                    if(FAILED(connected))return connected;
                    ++existing->users;existing->age=++shaderObjectAge_;
                    shader=existing->identity;
                    lock.unlock();
                    traceDdi("ShaderObjectCacheHit",static_cast<UINT>(stage),bytes);
                    return S_OK;
                }
            }else{
                entry=std::make_shared<ShaderObject>();
                shaderObjects_.emplace(key,entry);
            }
        }catch(const std::bad_alloc &){entry.reset();}
    }
    bool reusable=false;std::size_t cost=0;
    const auto finish=[&]{
        if(!entry)return;
        std::lock_guard<std::mutex> lock(shaderObjectMutex_);
        if(reusable&&shader){
            try{
                shaderObjectIds_.emplace(shader,entry);
                entry->identity=shader;entry->users=1;entry->age=++shaderObjectAge_;
                entry->cost=key.size()+cost+sizeof(ShaderObject);
                shaderObjectBytes_+=entry->cost;
                entry->reusable=true;
            }catch(const std::bad_alloc &){}
        }
        if(!entry->reusable)shaderObjects_.erase(key);
        entry->complete=true;
        entry->ready.notify_all();
    };
    const auto work=[&]()->HRESULT {
        bool inputReusable=true,atomic=false;
        std::vector<std::uint8_t> legalized;
        const void *nativeDxil=dxil;UINT nativeBytes=bytes;
        try{
            UINT flags=0;bool valid=false;
            const bool changed=ddi::shaderNativeLegalizationVariant(dxil,bytes,stage,legalized,flags,&valid);
            inputReusable&=valid;
            if(changed){
                nativeDxil=legalized.data();nativeBytes=static_cast<UINT>(legalized.size());
                if(flags&ddi::NativeRawComponents)
                    traceDdi("ShaderRawComponentVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeRawGather)
                    traceDdi("ShaderRawGatherVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeTextureOffsets)
                    traceDdi("ShaderTextureOffsetsVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeLegacyHalf)
                    traceDdi("ShaderLegacyHalfVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativePreservedMultiply)
                    traceDdi("ShaderPreservedMultiplyVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeDoubleArithmetic)
                    traceDdi("ShaderDoubleArithmeticVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativePreservedAdd)
                    traceDdi("ShaderPreservedAddVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativePreservedDivisionMad)
                    traceDdi("ShaderPreservedDivisionMadVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeTranscendentalSpecialValues)
                    traceDdi("ShaderTranscendentalSpecialValuesVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeInputDerivative)
                    traceDdi("ShaderInputDerivativeVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeIntegerDivision)
                    traceDdi("ShaderIntegerDivisionVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeIntegerIntrinsics)
                    traceDdi("ShaderIntegerIntrinsicsVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeSingleView)
                    traceDdi("ShaderSingleViewVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeEmptyWaveRead)
                    traceDdi("ShaderEmptyWaveReadVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeSampleHelper)
                    traceDdi("ShaderSampleHelperVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeRovLoop)
                    traceDdi("ShaderRovLoopVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeNormalClassification)
                    traceDdi("ShaderNormalClassificationVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeMeshOutputRows)
                    traceDdi("ShaderMeshOutputRowsVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeEarlyDepthOutputs)
                    traceDdi("ShaderEarlyDepthOutputVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
                if(flags&ddi::NativeDiscardedUav)
                    traceDdi("ShaderDiscardedUavVariant",static_cast<UINT>(stage),nativeBytes,S_OK);
            }else if(flags&ddi::NativeNormalClassification){
                traceDdi("ShaderNormalClassificationVariant",static_cast<UINT>(stage),bytes,E_NOTIMPL);
                return E_NOTIMPL;
            }else if(flags&ddi::NativeMeshOutputRows){
                traceDdi("ShaderMeshOutputRowsVariant",static_cast<UINT>(stage),bytes,E_NOTIMPL);
                return E_NOTIMPL;
            }else if(flags&ddi::NativeEarlyDepthOutputs){
                traceDdi("ShaderEarlyDepthOutputVariant",static_cast<UINT>(stage),bytes,E_NOTIMPL);
                return E_NOTIMPL;
            }else if(flags&ddi::NativeDiscardedUav){
                traceDdi("ShaderDiscardedUavVariant",static_cast<UINT>(stage),bytes,E_NOTIMPL);
                return E_NOTIMPL;
            }
        }catch(const std::bad_alloc &){
            inputReusable=false;
            traceDdi("ShaderNativeLegalizationVariant.unavailable",static_cast<UINT>(stage),bytes,E_OUTOFMEMORY);
            if(stage==ShaderStage::Mesh)return E_OUTOFMEMORY;
        }
        std::vector<std::uint8_t> atomics;
        try{
            if(atomic64Supported()){
                bool deviceLock=false,valid=false;
                const bool changed=ddi::shaderAtomic64Variant(nativeDxil,nativeBytes,stage,atomics,deviceLock,&valid);
                inputReusable&=valid;
                if(changed){
                    nativeDxil=atomics.data();nativeBytes=static_cast<UINT>(atomics.size());atomic=deviceLock;
                    traceDdi("ShaderAtomic64Variant",static_cast<UINT>(stage),nativeBytes,S_OK);
                }
            }
        }catch(const std::bad_alloc &){inputReusable=false;traceDdi("ShaderAtomic64Variant.unavailable",static_cast<UINT>(stage),bytes,E_OUTOFMEMORY);}
        std::vector<std::uint8_t> queryLegalized,queryAtomics;
        if(visibilityQuery){
            try{
                UINT flags=0;bool valid=false;
                if(ddi::shaderNativeLegalizationVariant(visibilityQuery->data(),static_cast<UINT>(visibilityQuery->size()),stage,queryLegalized,flags,&valid))
                    visibilityQuery=&queryLegalized;
                else if(flags&(ddi::NativeNormalClassification|ddi::NativeEarlyDepthOutputs|ddi::NativeDiscardedUav))return E_NOTIMPL;
                inputReusable&=valid;
                bool deviceLock=false;
                if(atomic64Supported()){
                    if(ddi::shaderAtomic64Variant(visibilityQuery->data(),static_cast<UINT>(visibilityQuery->size()),stage,queryAtomics,deviceLock,&valid))
                        visibilityQuery=&queryAtomics;
                    inputReusable&=valid;
                }
                if(deviceLock!=atomic)return E_NOTIMPL;
            }catch(const std::bad_alloc &){return E_OUTOFMEMORY;}
        }
        const auto status=publishShaderObject(stage,nativeDxil,nativeBytes,atomic,afterCoverage,capturePosition,shader,reusable,cost,visibilityQuery);
        reusable&=inputReusable;
        return status;
    };
    HRESULT status=E_UNEXPECTED;
    try{status=work();}
    catch(...){reusable=false;finish();throw;}
    if(FAILED(status))reusable=false;
    finish();
    return status;
}

HRESULT GpuPvTransport::publishShaderObject(ShaderStage stage,const void *nativeDxil,UINT nativeBytes,
    bool atomic,bool afterCoverage,bool capturePosition,ObjectId &shader,bool &reusable,std::size_t &cost,
    const std::vector<std::uint8_t> *visibilityQuery)
{
    const std::uint64_t args[8]={device_,static_cast<std::uint64_t>(stage),atomic?1ull:0ull};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreateShader, args, nativeDxil, nativeBytes, reply);
    if (SUCCEEDED(status))
        shader = reply.values[0];
    if(SUCCEEDED(status)&&shader){
        reusable=true;cost=nativeBytes;
        auto publishAttachmentVariants=[&](const void *code,UINT length,bool query){
            if(stage!=ShaderStage::Fragment)return;
            std::uint32_t outputs=0;
            const bool known=ddi::shaderAttachmentOutputs(code,length,outputs);
            if(known&&!outputs)return;
            auto publish=[&](std::uint32_t requested){
                std::vector<std::uint8_t> alternate;UINT removed=0;
                if(!ddi::shaderAttachmentVariant(code,length,requested,alternate,removed)){
                    reusable=false;
                    if(known)traceDdi("ShaderAttachmentVariant.unavailable",requested,query,E_NOTIMPL);
                    return 0u;
                }
                if(!removed||(removed&~requested)){reusable=false;return 0u;}
                const std::uint64_t variantArgs[8]={device_,shader,removed,query?1ull:0ull};
                DeviceReply variantReply{};
                const auto variantStatus=call(DeviceOperation::SetShaderAttachmentVariant,variantArgs,
                    alternate.data(),static_cast<UINT>(alternate.size()),variantReply);
                traceDdi("ShaderAttachmentVariant",removed,query,variantStatus);
                if(FAILED(variantStatus))reusable=false;else cost+=alternate.size();
                return SUCCEEDED(variantStatus)?removed:0u;
            };
            if(known){
                for(std::uint32_t mask=1;mask<=FragmentOmitMask;++mask)
                    if((mask&outputs)==mask)publish(mask);
            }else if(publish(FragmentOmitMask)==FragmentOmitMask){
                publish(FragmentOmitDepth);publish(FragmentOmitStencil);
            }
        };
        try{publishAttachmentVariants(nativeDxil,nativeBytes,false);}
        catch(const std::bad_alloc &){reusable=false;traceDdi("ShaderAttachmentVariant.unavailable",0,0,E_OUTOFMEMORY);}
        // Preserve the original normal shader; an optional alternate
        // instrumented shader is only selected when a statistics query is active.
        try{
            std::vector<std::uint8_t> variant;
            UINT flags=0;
            if(visibilityQuery){variant=*visibilityQuery;flags=QueryVariantLogicalVisibility;}
            if(visibilityQuery||ddi::shaderQueryVariant(nativeDxil,nativeBytes,stage,variant,flags,afterCoverage,capturePosition,
                true,meshStatisticsCaptureSupported(),geometryStatisticsCaptureSupported(),
                meshCullStatisticsCaptureSupported(),geometryClipStatisticsSupported())){
                const std::uint64_t variantArgs[8]={device_,shader,flags};
                DeviceReply variantReply{};
                const auto variantStatus=call(DeviceOperation::SetShaderQueryVariant,variantArgs,variant.data(),
                    static_cast<UINT>(variant.size()),variantReply);
                if(FAILED(variantStatus)){
                    reusable=false;traceDdi("ShaderQueryVariant.exit",static_cast<UINT>(stage),nativeBytes,variantStatus);
                    if(visibilityQuery)return variantStatus;
                }else{
                    if(visibilityQuery)traceDdi("ShaderLogicalVisibilityVariant",variant.size(),shader,variantStatus);
                    cost+=variant.size();publishAttachmentVariants(variant.data(),static_cast<UINT>(variant.size()),true);
                }
            }else{
                reusable=false;traceDdi("ShaderQueryVariant.unavailable",static_cast<UINT>(stage),nativeBytes,E_NOTIMPL);
            }
        }catch(const std::bad_alloc &){reusable=false;traceDdi("ShaderQueryVariant.unavailable",static_cast<UINT>(stage),nativeBytes,E_OUTOFMEMORY);
            if(visibilityQuery)return E_OUTOFMEMORY;}
    }
    return SUCCEEDED(status) && !shader ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::createComputePipeline(ObjectId shader, ObjectId root, ObjectId &pipeline)
{
    pipeline = 0;
    const std::uint64_t args[8] = {device_, shader, root};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreateComputePipeline, args, nullptr, 0, reply);
    if (SUCCEEDED(status))
        pipeline = reply.values[0];
    return SUCCEEDED(status) && !pipeline ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::registerDescriptorHeap(ObjectId buffer, UINT type, UINT count, UINT stride,UINT metadataStride,bool packedBorder,bool pointReduction,bool unclampedViews,
    bool compactSparse,bool deferredMetadata,ObjectId sparseCompanion)
{
    const std::uint64_t args[8] = {buffer, type, count, stride,metadataStride,packedBorder,pointReduction,unclampedViews};
    DeviceReply reply{};
    if(deferredMetadata){
        const DescriptorHeapBackingWire backing{sparseCompanion,DescriptorHeapDeferredMetadata|
            (compactSparse?DescriptorHeapCompactSparse:0u),0};
        return call(DeviceOperation::RegisterDescriptorHeap,args,&backing,sizeof(backing),reply);
    }
    if(compactSparse||sparseCompanion)return E_INVALIDARG;
    return call(DeviceOperation::RegisterDescriptorHeap,args,nullptr,0,reply);
}

HRESULT GpuPvTransport::publishTypedViewRanges(const void *bytes,UINT count)
{
    if(!device_||!bytes||!count||count>ASB_GPU_RPC_DATA_CAP)return E_INVALIDARG;
    const std::uint64_t args[8]={device_,0,0,0,1};DeviceReply reply{};
    return call(DeviceOperation::PublishTypedBufferViews,args,bytes,count,reply);
}

HRESULT GpuPvTransport::setGraphicsTopologyVariant(ObjectId pipeline,ObjectId variant,GraphicsTopologyVariant kind,std::uint32_t inputCount,
    const ObjectId *viewHulls,std::uint32_t viewCount)
{
    if(!pipeline)return E_INVALIDARG;
    if(kind==GraphicsTopologyVariant::VertexAdjacency){
        if(!variant||inputCount||viewHulls||viewCount)return E_INVALIDARG;
    }else if(kind!=GraphicsTopologyVariant::HullInputCount||!inputCount||inputCount>32||
        (viewCount?(!viewInstancingSupported()||!viewHulls||viewCount>MaxViewInstances||variant):(!variant||viewHulls)))
        return E_INVALIDARG;
    const std::uint64_t args[8]={device_,pipeline,variant,inputCount,static_cast<std::uint32_t>(kind)};DeviceReply reply{};
    return call(DeviceOperation::SetGraphicsTopologyVariant,args,viewHulls,viewCount*sizeof(ObjectId),reply);
}

HRESULT GpuPvTransport::createGraphicsPipeline(const GraphicsPipelineDescription &description, ObjectId &pipeline,ObjectId guardVertex,
    ObjectId compactGeometry,const ShaderOutputWire *marker,ObjectId compactVertex,ObjectId fixedDepthBiasFragment,const RasterReplayWire *replay,UINT streamCaptureVertices,ObjectId statisticsGeometry,ObjectId statisticsDomain)
{
    pipeline = 0;
    const bool rasterized=description.streamOutput.rasterizedStream!=UINT32_MAX;
    if(description.streamOutput.wide()&&(!(extendedTransportFeatures_&ExtendedTransportFeatureWideStreamOutput)||
        (!streamCaptureVertices&&!(usesDomainStreamCapture(description)&&domainStreamCaptureSupported()))))return DXGI_ERROR_UNSUPPORTED;
    if(streamCaptureVertices?(!compactGeometry||marker||!streamOutputCaptureSupported(rasterized)||
        (rasterized?!compactVertex:compactVertex&&!instancedStreamOutputCaptureSupported())):
        (compactGeometry&&!marker))return E_INVALIDARG;
    if(compactVertex&&!compactGeometry)return E_INVALIDARG;
    if(statisticsGeometry&&(!tessellationStatisticsCaptureSupported()||!description.hull||!description.domain||description.geometry||description.streamOutput.count))return E_INVALIDARG;
    if(statisticsDomain&&!statisticsGeometry)return E_INVALIDARG;
    if((description.pipelineFlags&NativeFramebufferLogic)&&!framebufferLogicSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeVertexRasterDisabled)&&!vertexRasterDisabledSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeSyntheticPixel)&&!(description.pipelineFlags&NativeConservativeRaster)&&
        !maskedDepthFragmentSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeLineExpansion)&&!lineExpansionSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeForcedRasterCoverage)&&!forcedRasterCoverageSupported())return DXGI_ERROR_UNSUPPORTED;
    const bool conservativeBroadcast=(description.pipelineFlags&(NativeConservativeRaster|NativeSampleBroadcast))==
        (NativeConservativeRaster|NativeSampleBroadcast);
    if(conservativeBroadcast&&!conservativeBroadcastSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeConservativeDrawable)&&!conservativeDrawableSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeConservativeStreamOutput)&&(!conservativeStreamOutputSupported()||
        ((description.pipelineFlags&NativeRasterSampleFrequency)&&!(transportFeatures_&TransportFeatureConservativeBankedStreamOutput))))return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeConservativeCapture)&&!conservativeCaptureSupported())return DXGI_ERROR_UNSUPPORTED;
    if(bool(replay)!=bool(description.pipelineFlags&NativeConservativeReplay)||
        (replay&&(!conservativeReplaySupported()||!replay->vertex||replay->elementCount>VertexInputElements||guardVertex||replay->recordStride%4||
            (bool(replay->recordStride)!=bool(description.pipelineFlags&NativeConservativeSidecar))||
            (replay->recordStride&&!conservativeSidecarSupported()))))
        return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeRasterSamplePattern)&&!rasterSamplePatternSupported()&&!conservativeBroadcast)return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeAliasedGeometryRaster)&&!aliasedGeometryRasterSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeComposedGeometryRaster)&&!composedGeometryRasterSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeSampleBroadcast)&&!sampleBroadcastSupported())return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeLogicalVisibility)&&(!logicalVisibilitySupported()||
        (projectedConservativeOutputlessRaster(description)&&!logicalOutputlessVisibilitySupported())))return DXGI_ERROR_UNSUPPORTED;
    if((description.pipelineFlags&NativeForcedRasterCoverage)&&description.raster.fillMode==D3D12_FILL_MODE_WIREFRAME&&
        !projectedWireframeSupported())return DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8] = {device_,compactGeometry,marker?(std::uint64_t(marker->reg)<<32)|marker->mask:0,compactVertex,fixedDepthBiasFragment,streamCaptureVertices,statisticsGeometry,statisticsDomain};
    DeviceReply reply{};
    const bool extended=description.pipelineFlags||description.floatDepthBias;
    const GuardBandPipelineWire guard{description,guardVertex};
    const bool alternate=guardVertex&&guardBandPipelineSupported();
    RasterReplayPipelineWire replayRequest{};
    if(replay){replayRequest.description=description;replayRequest.replay=*replay;}
    const auto result = call(DeviceOperation::CreateGraphicsPipeline, args,
        replay?static_cast<const void *>(&replayRequest):alternate?static_cast<const void *>(&guard):static_cast<const void *>(&description),
        static_cast<UINT>(replay?sizeof(replayRequest):alternate?sizeof(guard):extended?sizeof(description):compactGraphicsPipelineBytes), reply);
    if (SUCCEEDED(result))
        pipeline = reply.values[0];
    return SUCCEEDED(result) && !pipeline ? E_UNEXPECTED : result;
}

HRESULT GpuPvTransport::createViewInstancedPipeline(const ViewInstancedPipelineWire &description,ObjectId &pipeline)
{
    pipeline=0;
    if(!viewInstancingSupported())return DXGI_ERROR_UNSUPPORTED;
    if(!description.views.count||!validViewInstancing(description.views))return E_INVALIDARG;
    const std::uint64_t args[8]={device_};DeviceReply reply{};
    const auto status=call(DeviceOperation::CreateGraphicsPipeline,args,&description,static_cast<UINT>(sizeof(description)),reply);
    if(SUCCEEDED(status))pipeline=reply.values[0];
    return SUCCEEDED(status)&&!pipeline?E_UNEXPECTED:status;
}

HRESULT GpuPvTransport::setResidency(bool resident, UINT count, const ObjectId *objects)
{
    if (!count) return S_OK;
    if (!objects || count > ASB_GPU_RPC_DATA_CAP / sizeof(ObjectId)) return E_INVALIDARG;
    const std::uint64_t args[8] = {device_, resident ? 1u : 0u};
    DeviceReply reply{};
    return call(DeviceOperation::SetResidency, args, objects, count * sizeof(ObjectId), reply);
}

HRESULT GpuPvTransport::offerObject(ObjectId object,UINT priority)
{
    const std::uint64_t args[8]={device_,object,priority};DeviceReply reply{};
    return call(DeviceOperation::OfferObject,args,nullptr,0,reply);
}
HRESULT GpuPvTransport::createSparseResource(const TextureDescription &description,ObjectId &id,
    UINT64 &address,UINT &totalTiles,UINT &packedMips,UINT &packedTiles)
{
    if(samplerFeedbackFormat(description.format)&&!samplerFeedbackSupported())return DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8]={device_};DeviceReply reply{};
    const auto status=call(DeviceOperation::CreateSparseResource,args,&description,textureDescriptionWireBytes(description),reply);
    if(SUCCEEDED(status)){
        id=reply.values[0];address=reply.values[1];totalTiles=static_cast<UINT>(reply.values[2]);
        packedMips=static_cast<UINT>(reply.values[3]);packedTiles=static_cast<UINT>(reply.values[4]);
        if(!id||!totalTiles)return E_UNEXPECTED;
    }return status;
}
HRESULT GpuPvTransport::submitSparseMappings(ObjectId queue,ObjectId resource,ObjectId heap,const std::vector<std::byte> &wire,UINT64 *completion)
{
    const std::uint64_t args[8]={queue,resource,heap};DeviceReply reply{};
    const auto status=call(DeviceOperation::UpdateSparseMappings,args,wire.data(),static_cast<UINT>(wire.size()),reply);
    if(SUCCEEDED(status)&&reply.values[0]&&completion)*completion=reply.values[0];
    return SUCCEEDED(status)&&!reply.values[0]?E_UNEXPECTED:status;
}
HRESULT GpuPvTransport::copySparseMappings(ObjectId queue,ObjectId destination,ObjectId source,const TileMappingCopy &copy,UINT64 *completion)
{
    const std::uint64_t args[8]={queue,destination,source};DeviceReply reply{};
    const auto status=call(DeviceOperation::CopySparseMappings,args,&copy,sizeof(copy),reply);
    if(SUCCEEDED(status)&&reply.values[0]&&completion)*completion=reply.values[0];
    return SUCCEEDED(status)&&!reply.values[0]?E_UNEXPECTED:status;
}
HRESULT GpuPvTransport::reclaimObject(ObjectId object,bool &discarded)
{
    const std::uint64_t args[8]={device_,object};DeviceReply reply{};
    const auto status=call(DeviceOperation::ReclaimObject,args,nullptr,0,reply);
    if(SUCCEEDED(status))discarded=reply.values[0]!=0;return status;
}
HRESULT GpuPvTransport::queryObjectResidency(ObjectId object,UINT &value,bool *sparseMapped)
{
    const std::uint64_t args[8]={device_,object,sparseMapped?1u:0u};DeviceReply reply{};
    const auto status=call(DeviceOperation::QueryObjectResidency,args,nullptr,0,reply);
    if(SUCCEEDED(status)){
        value=static_cast<UINT>(reply.values[0]);
        if(sparseMapped)*sparseMapped=reply.values[1]!=2;
    }
    return status;
}
HRESULT GpuPvTransport::setObjectPriority(ObjectId object,UINT priority)
{
    const std::uint64_t args[8]={device_,object,priority};DeviceReply reply{};
    return call(DeviceOperation::SetObjectPriority,args,nullptr,0,reply);
}
HRESULT GpuPvTransport::trimOffered(UINT64 bytes)
{
    const std::uint64_t args[8]={device_,bytes};DeviceReply reply{};
    return call(DeviceOperation::TrimOffered,args,nullptr,0,reply);
}

HRESULT GpuPvTransport::createQueryHeap(UINT type, UINT count, ObjectId &heap)
{
    heap = 0;
    const std::uint64_t args[8] = {device_,type,count};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::CreateQueryHeap,args,nullptr,0,reply);
    if (SUCCEEDED(status)) heap = reply.values[0];
    return SUCCEEDED(status) && !heap ? E_UNEXPECTED : status;
}

HRESULT GpuPvTransport::publishRecording(const CommandStream &stream,
                                         std::uint64_t &recording)
{
    recording = 0;
    const auto &chunks=stream.chunks();
    std::size_t first=chunks.size(),last=chunks.size();
    std::size_t total=0;
    for(std::size_t i=0;i<chunks.size();++i){
        if(chunks[i].used>SIZE_MAX-total)return E_OUTOFMEMORY;
        total+=chunks[i].used;
        if(chunks[i].used){if(first==chunks.size())first=i;last=i;}
    }
    if(total>ASB_GPU_RPC_DATA_CAP&&total<=ASB_D3D_BUFFER_MAX_BYTES){
        MappedBuffer transfer{};
        auto status=createMappedBuffer(total,transfer);
        if(SUCCEEDED(status)){
            auto *destination=static_cast<std::byte *>(transfer.allocation.cpu);
            for(const auto &chunk:chunks){
                if(chunk.used)std::memcpy(destination,chunk.words.get(),chunk.used);
                destination+=chunk.used;
            }
            const std::uint64_t args[8]={device_,1,transfer.object,0,total};
            DeviceReply reply{};
            status=call(DeviceOperation::CreateRecording,args,nullptr,0,reply);
            const auto retired=releaseMappedBuffer(transfer);
            if(SUCCEEDED(status)){
                if(!reply.values[0])return E_UNEXPECTED;
                if(FAILED(retired)){release(reply.values[0]);return retired;}
                recording=reply.values[0];
            }
            return status;
        }
        if(status!=E_OUTOFMEMORY&&status!=DXGI_ERROR_UNSUPPORTED)return status;
    }
    const auto *initial=first<chunks.size()&&chunks[first].used<=ASB_GPU_RPC_DATA_CAP?&chunks[first]:nullptr;
    const bool closed=first==chunks.size()||(first==last&&initial);
    const std::uint64_t create[8] = {device_,closed?1u:0u};
    DeviceReply reply{};
    HRESULT status = call(DeviceOperation::CreateRecording, create,
        initial?initial->words.get():nullptr,initial?static_cast<UINT>(initial->used):0,reply);
    if (FAILED(status))
        return status;
    const std::uint64_t id = reply.values[0];
    if (!id)
        return E_UNEXPECTED;
    if(closed){recording=id;return S_OK;}
    const auto *final=last<chunks.size()&&chunks[last].used<=ASB_GPU_RPC_DATA_CAP?&chunks[last]:nullptr;
    const std::uint64_t args[8] = {id};
    for(std::size_t i=first;i<chunks.size();++i){
        const auto &chunk=chunks[i];
        if (!chunk.used||&chunk==initial||&chunk==final)
            continue;
        if(chunk.used<=ASB_GPU_RPC_DATA_CAP){
            status=call(DeviceOperation::AppendRecording,args,chunk.words.get(),static_cast<UINT>(chunk.used),reply);
        }else{
            const auto *bytes=reinterpret_cast<const std::byte *>(chunk.words.get());
            for(std::size_t offset=0;offset<chunk.used;){
                const auto count=static_cast<UINT>(std::min<std::size_t>(ASB_GPU_RPC_DATA_CAP,chunk.used-offset));
                const std::uint64_t fragment[8]={id,0,0,0,0,chunk.used,offset};
                status=call(DeviceOperation::AppendRecording,fragment,bytes+offset,count,reply);
                if(FAILED(status))break;
                offset+=count;
            }
        }
        if (FAILED(status))
            break;
    }
    if (SUCCEEDED(status)){
        status = call(DeviceOperation::CloseRecording, args,
            final?final->words.get():nullptr,final?static_cast<UINT>(final->used):0,reply);
    }
    if (FAILED(status)) {
        release(id);
        return status;
    }
    recording = id;
    return S_OK;
}

HRESULT GpuPvTransport::encodeInline(const Recording *recordings,UINT count,std::vector<std::byte> &payload)
{
    if(count>ASB_GPU_RPC_DATA_CAP/sizeof(ExecuteRecordingWire))return S_FALSE;
    if(count&&!recordings)return E_INVALIDARG;
    std::size_t total=std::size_t(count)*sizeof(ExecuteRecordingWire);
    for(UINT i=0;i<count;++i){
        if(recordings[i].remote)continue;
        for(const auto &chunk:recordings[i].stream.chunks()){
            if(chunk.used>ASB_GPU_RPC_DATA_CAP-total)return S_FALSE;
            total+=chunk.used;
        }
    }
    payload.resize(total);
    std::size_t offset=0;
    for(UINT i=0;i<count;++i){
        ExecuteRecordingWire wire{recordings[i].remote,0};
        if(!wire.remote)for(const auto &chunk:recordings[i].stream.chunks())wire.bytes+=chunk.used;
        std::memcpy(payload.data()+offset,&wire,sizeof(wire));offset+=sizeof(wire);
        if(!wire.remote)for(const auto &chunk:recordings[i].stream.chunks()){
            if(chunk.used)std::memcpy(payload.data()+offset,chunk.words.get(),chunk.used);
            offset+=chunk.used;
        }
    }
    return S_OK;
}

HRESULT GpuPvTransport::execute(ObjectId queue,const std::vector<std::byte> &payload,UINT inlineCount,std::uint64_t &completion)
{
    completion=0;
    if(payload.size()>ASB_GPU_RPC_DATA_CAP)return E_INVALIDARG;
    const std::uint64_t args[8]={queue,inlineCount,inlineCount?1u:0u};DeviceReply reply{};
    const auto status=call(DeviceOperation::ExecuteRecordings,args,payload.data(),static_cast<UINT>(payload.size()),reply);
    if(FAILED(status))return status;
    completion=reply.values[0];
    return completion?S_OK:E_UNEXPECTED;
}

HRESULT GpuPvTransport::trimShaderObjects(std::unique_lock<std::mutex> &lock)
{
    while(shaderObjectBytes_>shaderObjectBudget_){
        auto oldest=shaderObjects_.end();
        for(auto it=shaderObjects_.begin();it!=shaderObjects_.end();++it)
            if(it->second->reusable&&!it->second->users&&!it->second->waiters&&
                (oldest==shaderObjects_.end()||it->second->age<oldest->second->age))oldest=it;
        if(oldest==shaderObjects_.end())break;
        const auto identity=oldest->second->identity;
        shaderObjectBytes_-=oldest->second->cost;
        shaderObjectIds_.erase(identity);
        oldest->second->reusable=false;
        shaderObjects_.erase(oldest);
        lock.unlock();
        const std::uint64_t args[8]={identity};
        DeviceReply reply{};
        const auto status=call(DeviceOperation::ReleaseObject,args,nullptr,0,reply);
        lock.lock();
        if(FAILED(status))return status;
    }
    return S_OK;
}

HRESULT GpuPvTransport::queryVideoCodec(const VideoCodecDescription &description, bool &supported,
    std::uint64_t requiredFeatures, std::uint64_t *availableFeatures, const void *configuration, UINT bytes,
    std::uint64_t *properties, VideoEncoderLimits *limits)
{
    supported = false;
    if (availableFeatures) *availableFeatures = 0;
    if (properties) *properties = 0;
    if (!(transportFeatures_ & TransportFeatureVideoCodec)) return DXGI_ERROR_UNSUPPORTED;
    if (bytes > 65536 || (bytes && !configuration)) return E_INVALIDARG;
    const auto mode = (requiredFeatures & VideoCodecNativeEncode) ? VideoPacketMode::NativeEncode : VideoPacketMode::Sample;
    const std::uint64_t args[8] = {device_, static_cast<std::uint64_t>(mode), properties ? 1ull : 0ull};
    DeviceReply reply{};
    try {
        HRESULT status;
        if (!bytes) status = call(DeviceOperation::QueryVideoCodec, args, &description, sizeof(description), reply);
        else {
            std::vector<std::byte> payload(sizeof(description) + bytes);
            std::memcpy(payload.data(), &description, sizeof(description));
            std::memcpy(payload.data() + sizeof(description), configuration, bytes);
            status = call(DeviceOperation::QueryVideoCodec, args, payload.data(), static_cast<UINT>(payload.size()), reply);
        }
        if (SUCCEEDED(status)) {
            if ((reply.values[1] & VideoCodecNativeOnly) &&
                !(requiredFeatures & (VideoCodecNativeDecodeStatistics | VideoCodecNativeEncode))) return S_OK;
            if (availableFeatures) *availableFeatures = reply.values[1];
            supported = reply.values[0] == 1 && (reply.values[1] & requiredFeatures) == requiredFeatures;
            if (properties && supported) *properties = reply.values[2];
            if (limits && supported && mode == VideoPacketMode::NativeEncode && reply.values[3])
                std::memcpy(limits, &reply.values[3], sizeof(*limits));
        }
        return status;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

HRESULT GpuPvTransport::importVideoBuffer(std::uint64_t gpuAddress, std::uint64_t bytes, ObjectId &buffer)
{
    buffer = 0;
    if (!gpuAddress || !bytes) return E_INVALIDARG;
    const std::uint64_t args[8] = {device_, gpuAddress, bytes};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::ImportVideoBuffer, args, nullptr, 0, reply);
    if (FAILED(status)) return status;
    buffer = reply.values[0];
    return buffer ? S_OK : E_UNEXPECTED;
}

HRESULT GpuPvTransport::openVideoCodec(const VideoCodecDescription &description, const void *configuration,
    UINT bytes, ObjectId &stream, std::int32_t *nativeStatus, VideoPacketMode mode, std::uint64_t decodeOptions)
{
    stream = 0;
    if (nativeStatus) *nativeStatus = 0;
    if (!(transportFeatures_ & TransportFeatureVideoCodec)) return DXGI_ERROR_UNSUPPORTED;
    if (bytes > 65536 || (bytes && !configuration)) return E_INVALIDARG;
    try {
        std::vector<std::byte> payload(sizeof(description) + bytes);
        std::memcpy(payload.data(), &description, sizeof(description));
        if (bytes) std::memcpy(payload.data() + sizeof(description), configuration, bytes);
        const std::uint64_t args[8] = {device_, static_cast<std::uint64_t>(mode), decodeOptions};
        DeviceReply reply{};
        const auto status = call(DeviceOperation::OpenVideoCodec, args, payload.data(), static_cast<UINT>(payload.size()), reply);
        if (FAILED(status)) {
            if (nativeStatus) *nativeStatus = static_cast<std::int32_t>(reply.values[0]);
            return status;
        }
        stream = reply.values[0];
        return stream ? S_OK : E_UNEXPECTED;
    } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

HRESULT GpuPvTransport::submitVideoCodec(ObjectId stream, const VideoCodecPacket &packet, ObjectId &ticket, ObjectId chroma)
{
    ticket = 0;
    if (!(transportFeatures_ & TransportFeatureVideoCodec)) return DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8] = {stream, chroma};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::SubmitVideoCodec, args, &packet, sizeof(packet), reply);
    if (FAILED(status)) return status;
    ticket = reply.values[0];
    return ticket ? S_OK : E_UNEXPECTED;
}

HRESULT GpuPvTransport::drainVideoCodec(ObjectId stream, ObjectId &ticket)
{
    ticket = 0;
    if (!(transportFeatures_ & TransportFeatureVideoCodec)) return DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8] = {stream};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::DrainVideoCodec, args, nullptr, 0, reply);
    if (FAILED(status)) return status;
    ticket = reply.values[0];
    return ticket ? S_OK : E_UNEXPECTED;
}

HRESULT GpuPvTransport::pollVideoCodec(ObjectId stream, ObjectId ticket, VideoCodecReceipt &receipt)
{
    return pollVideoCodec(stream, ticket, receipt, nullptr);
}

HRESULT GpuPvTransport::pollVideoCodec(ObjectId stream, ObjectId ticket, VideoCodecReceipt &receipt, ObjectId *completed)
{
    receipt = {};
    if (completed) *completed = 0;
    if (!ticket && !completed) return E_INVALIDARG;
    if (!(transportFeatures_ & TransportFeatureVideoCodec)) return DXGI_ERROR_UNSUPPORTED;
    const std::uint64_t args[8] = {stream, ticket};
    DeviceReply reply{};
    const auto status = call(DeviceOperation::PollVideoCodec, args, nullptr, 0, reply);
    if (FAILED(status) || !reply.values[0]) return FAILED(status) ? status : S_FALSE;
    if (reply.values[0] != 1 || reply.values[6] > UINT32_MAX || (!ticket && !reply.values[7])) return E_UNEXPECTED;
    if (completed) *completed = ticket ? ticket : reply.values[7];
    receipt.bytes = reply.values[2];
    receipt.configurationBytes = reply.values[3];
    receipt.time = static_cast<std::int64_t>(reply.values[4]);
    receipt.duration = static_cast<std::int64_t>(reply.values[5]);
    receipt.flags = static_cast<std::uint32_t>(reply.values[6]);
    receipt.nativeStatus = static_cast<std::uint32_t>(reply.values[1] >> 32);
    return static_cast<HRESULT>(reply.values[1]);
}

HRESULT GpuPvTransport::release(std::uint64_t object)
{
    {
        std::unique_lock<std::mutex> lock(shaderObjectMutex_);
        const auto found=shaderObjectIds_.find(object);
        if(found!=shaderObjectIds_.end()){
            auto &entry=*found->second;
            if(!entry.users)return E_INVALIDARG;
            --entry.users;entry.age=++shaderObjectAge_;
            const auto connected=transport_.connection_status();
            return FAILED(connected)?connected:trimShaderObjects(lock);
        }
    }
    const std::uint64_t args[8] = {object};
    DeviceReply reply{};
    const HRESULT status = call(DeviceOperation::ReleaseObject, args, nullptr, 0, reply);
    if (SUCCEEDED(status) && object == device_) {
        std::scoped_lock lock(shaderObjectMutex_, sizeQueryMutex_);
        sizeQueries_.clear();
        sizeQueryBytes_ = 0;
        shaderObjectIds_.clear();shaderObjects_.clear();
        shaderObjectBytes_=0;shaderObjectBudget_=0;shaderObjectAge_=0;
        device_ = 0;
        transportFeatures_ = 0;
        samplerHeapCapacity_=staticSamplerHeapCapacity_=samplerCompanionRange;
        noOutputSampleCounts_=1;
    }
    return status;
}

HRESULT GpuPvTransport::queryCompletion(std::uint64_t queue,std::uint64_t &completion,const MappedBuffer &mapped,std::uint64_t required)
{
    completion = 0;
    if(mapped.object&&mapped.allocation.cpu){
        const auto *wire = static_cast<const QueueCompletionWire *>(mapped.allocation.cpu);
#if defined(_WIN32)
        __try {
#endif
            if (loadCompletionValue(&wire->failed)) return DXGI_ERROR_DEVICE_REMOVED;
            completion = loadCompletionValue(&wire->completed);
            if (completion >= required)
                return loadCompletionValue(&wire->failed) ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
#if defined(_WIN32)
        } __except (completionMappingFault(GetExceptionInformation(), wire, transport_)) {
            completion = 0;
            return DXGI_ERROR_DEVICE_REMOVED;
        }
#endif
    }
    const std::uint64_t args[8] = {queue};
    DeviceReply reply{};
    const HRESULT status = call(DeviceOperation::QueryCompletion, args, nullptr, 0, reply);
    if (SUCCEEDED(status))
        completion = reply.values[0];
    return status;
}

} // namespace asb
