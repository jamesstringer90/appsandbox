#include "metal-core.h"
#include "application-profiles.h"
#include "native-diagnostics.h"
#include "texture-resources.h"
#include "sampler-resources.h"

#define BOOL ASBWindowsBOOL
#define D3D12_IGNORE_SDK_LAYERS
#include <unknwn.h>
#include <d3d12.h>
#undef D3D12_IGNORE_SDK_LAYERS
#undef BOOL
#include "metal-state-conversions.h"
#include <metal_irconverter_runtime/metal_irconverter_runtime.h>

#include <new>
#include <objc/message.h>
#include <objc/runtime.h>
#include <cstddef>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <limits>
#include <stdexcept>

MTLBlendFactor metalBlendFactor(std::uint32_t blend,bool alpha)
{
    static constexpr std::uint8_t factors[]={0,0,1,2,3,4,5,8,9,6,7,10,255,255,253,254,15,16,17,18,
        MTLBlendFactorBlendAlpha,MTLBlendFactorOneMinusBlendAlpha};
    const auto index=static_cast<std::uint32_t>(blend);
    const auto factor=index<std::size(factors)?factors[index]:255;
    if(factor==253)return static_cast<MTLBlendFactor>(11+2*alpha);
    if(factor==254)return static_cast<MTLBlendFactor>(12+2*alpha);
    if(factor!=255)return static_cast<MTLBlendFactor>(factor);
    static std::once_flag once;
    std::call_once(once,[]{asb_gpu_error("Unsupported blend factor");});
    return MTLBlendFactorZero;
}

@protocol ASBTimedCommandBufferWait
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(std::uint64_t)value timeout:(std::uint16_t)timeout;
@end

@protocol ASBTimedCommandQueueWait
- (void)waitForEvent:(id<MTLEvent>)event value:(std::uint64_t)value timeout:(std::uint16_t)timeout;
@end

static void encodeTimedWaitForEvent(id<MTLCommandBuffer> buffer,id<MTLEvent> event,unsigned long long value)
{
    [(id<ASBTimedCommandBufferWait>)buffer encodeWaitForEvent:event value:value timeout:30];
}

static void encodeTimedWaitForEvent(id<MTL4CommandQueue> queue,id<MTLEvent> event,unsigned long long value)
{
    [(id<ASBTimedCommandQueueWait>)queue waitForEvent:event value:value timeout:30];
}

static bool nativeColorAttachmentMappingEnabled()
{
    static const bool enabled=[]{
        if(NSProcessInfo.processInfo.operatingSystemVersion.majorVersion<27)return false;
        auto *defaults=[NSUserDefaults standardUserDefaults];
        auto *options=[defaults persistentDomainForName:NSGlobalDomain];
        id value=[options valueForKey:@"ASB_METAL_GPU_MTL4"];
        bool requested=value?[value boolValue]:true;
        if(const auto *overrideValue=std::getenv("ASB_METAL_GPU_MTL4"))
            requested=std::atoi(overrideValue)!=0;
        return requested;
    }();
    return enabled;
}

std::uint32_t FindMaximumGPUFamily(id<MTLDevice> device)
{
    static_assert(MTLGPUFamilyApple10==1010);
    std::uint32_t family=1011;
    do{--family;}while(![device supportsFamily:static_cast<MTLGPUFamily>(family)]);
    return family;
}

bool IsDualSourceBlendingEnabled(const NativeRenderTargetBlend &target)
{
    return target.blendEnable&&((target.srcBlend&0xfc)==0x10||(target.destBlend&0xfc)==0x10||
        (target.srcBlendAlpha&0xfc)==0x10||(target.destBlendAlpha&0xfc)==0x10);
}

MTLBlendOperation metalBlendOperation(std::uint32_t operation)
{
    const auto offset=(static_cast<std::uint32_t>(operation)-2u)&0xffu;
    return offset<4?static_cast<MTLBlendOperation>(offset+1):MTLBlendOperationAdd;
}

NSUInteger metalLogicOperation(std::uint32_t operation)
{
    const auto value=static_cast<std::uint32_t>(operation);
    return (value&0xffu)<16?value:8;
}

MTLColorWriteMask metalColorWriteMask(std::uint32_t mask)
{
    const auto value=static_cast<std::uint32_t>(mask);
    return (value&D3D12_COLOR_WRITE_ENABLE_RED?MTLColorWriteMaskRed:0)|
        (value&D3D12_COLOR_WRITE_ENABLE_GREEN?MTLColorWriteMaskGreen:0)|
        (value&D3D12_COLOR_WRITE_ENABLE_BLUE?MTLColorWriteMaskBlue:0)|
        (value&D3D12_COLOR_WRITE_ENABLE_ALPHA?MTLColorWriteMaskAlpha:0);
}

MTLPrimitiveTopologyClass metalPrimitiveTopologyClass(std::uint32_t topology)
{
    const auto value=static_cast<std::uint32_t>(topology);
    return (value&0xffu)<3?static_cast<MTLPrimitiveTopologyClass>(value):MTLPrimitiveTopologyClassTriangle;
}

std::uint32_t MTLPrimitiveTypeExtendedVertexCount(MTLPrimitiveTypeExtended topology)
{
    static constexpr std::uint32_t counts[]={1,2,2,3,3,4,6,4};
    const auto index=static_cast<std::uint32_t>(topology)&0xffu;
    return index<std::size(counts)?counts[index]:0;
}

std::uint32_t MTLPrimitiveTypeExtendedPrimitiveVertexOverlap(MTLPrimitiveTypeExtended topology)
{
    static constexpr std::uint32_t overlaps[]={1,0,2,0,0,3};
    const auto index=(static_cast<std::uint32_t>(topology)-2u)&0xffu;
    return index<std::size(overlaps)?overlaps[index]:0;
}

MTLTriangleFillMode metalTriangleFillMode(std::uint32_t mode)
{
    return static_cast<std::uint32_t>(mode)==D3D12_FILL_MODE_SOLID?MTLTriangleFillModeFill:MTLTriangleFillModeLines;
}

MTLCullMode metalCullMode(std::uint32_t mode)
{
    const auto value=static_cast<std::uint32_t>(mode);
    return value==D3D12_CULL_MODE_NONE?MTLCullModeNone:value==D3D12_CULL_MODE_BACK?MTLCullModeBack:MTLCullModeFront;
}

MTLCompareFunction metalCompareFunction(std::uint32_t function)
{
    const auto index=(static_cast<std::uint32_t>(function)-1u)&0xffu;
    return index<8?static_cast<MTLCompareFunction>(index):MTLCompareFunctionLess;
}

MTLStencilOperation metalStencilOperation(std::uint32_t operation)
{
    const auto index=(static_cast<std::uint32_t>(operation)-2u)&0xffu;
    return index<7?static_cast<MTLStencilOperation>(index+1):MTLStencilOperationKeep;
}

namespace asb {

std::uint8_t ordinaryRgb32TypedBuffersPolicy() noexcept
{
    return asb_application_profile_byte(&asb_default_application_profile,0x19);
}

bool nativeBufferViewPoolsEnabled(id<MTLBuffer> buffer)
{
    if(!buffer||asb_application_profile_byte(&asb_default_application_profile,0x25)!=1)return false;
    const auto device=buffer.device;
    const SEL selector=NSSelectorFromString(@"supportsMTLTextureViewPools");
    if(![device respondsToSelector:selector]||
        !reinterpret_cast<bool(*)(id,SEL)>(objc_msgSend)(device,selector))return false;
    if(buffer.sparseBufferTier==MTLBufferSparseTierNone)return true;
    const auto version=NSProcessInfo.processInfo.operatingSystemVersion;
    return version.majorVersion>=27;
}

bool nativeLogicOperations()
{
    static const bool supported=[] {
        auto render=[MTLRenderPipelineDescriptor new];auto mesh=[MTLMeshRenderPipelineDescriptor new];
        const SEL enabled=NSSelectorFromString(@"setLogicOperationEnabled:");
        const SEL operation=NSSelectorFromString(@"setLogicOperation:");
        const bool result=[render respondsToSelector:enabled]&&[render respondsToSelector:operation]&&
            [mesh respondsToSelector:enabled]&&[mesh respondsToSelector:operation];
        [mesh release];[render release];return result;
    }();
    return supported;
}

bool setNativeColorAttachmentMapping(id descriptor,bool enabled)
{
    if(enabled&&(!asb_application_profile_byte(&asb_default_application_profile,0x31)||!nativeColorAttachmentMappingEnabled()))return false;
    const SEL selector=NSSelectorFromString(@"setColorAttachmentMappingState:");
    if(![descriptor respondsToSelector:selector])return false;
    reinterpret_cast<void(*)(id,SEL,NSUInteger)>(objc_msgSend)(descriptor,selector,enabled?1:0);
    return true;
}

bool nativeSampleQuality(id<MTLDevice> device,std::uint32_t count,std::uint32_t quality)
{
    return quality==0||(count>1&&(quality==DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN||
        (quality==DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN&&count<=16&&device.areProgrammableSamplePositionsSupported)));
}

bool nativeFamily10Features(id<MTLDevice> device)
{
    const SEL depth=NSSelectorFromString(@"supportsDepthBoundsTesting");
    return device&&[device respondsToSelector:depth]&&
        reinterpret_cast<bool(*)(id,SEL)>(objc_msgSend)(device,depth)&&
        [device supportsFamily:MTLGPUFamilyApple10];
}

bool nativeAtomicCopy32Supported(id<MTLDevice> device)
{
    if(@available(macOS 27.0,*))return [device supportsFamily:MTLGPUFamilyApple7]&&[device supportsFamily:MTLGPUFamilyMetal4];
    return false;
}

bool applyNativeDepthBounds(id<MTLRenderCommandEncoder> encoder,bool enabled,float minimum,float maximum)
{
    const SEL selector=NSSelectorFromString(@"setDepthTestMinBound:maxBound:");
    if(![encoder respondsToSelector:selector])return !enabled;
    reinterpret_cast<void(*)(id,SEL,float,float)>(objc_msgSend)(encoder,selector,
        enabled?minimum:0.0f,enabled?maximum:1.0f);
    return true;
}

bool setPipelineColorSampleCount(id descriptor,NSUInteger samples)
{
    const SEL selector=NSSelectorFromString(@"setColorSampleCount:");
    if(![descriptor respondsToSelector:selector])return false;
    reinterpret_cast<void(*)(id,SEL,NSUInteger)>(objc_msgSend)(descriptor,selector,samples);
    return true;
}

bool setPassColorSampleCount(MTLRenderPassDescriptor *pass,NSUInteger samples)
{
    const SEL selector=NSSelectorFromString(@"setDefaultColorSampleCount:");
    if(![pass respondsToSelector:selector])return false;
    reinterpret_cast<void(*)(id,SEL,NSUInteger)>(objc_msgSend)(pass,selector,samples);
    return true;
}

bool applyNativeSamplePositions(MTLRenderPassDescriptor *pass,std::uint32_t samples,std::uint32_t pixels,
    const std::int8_t *positions)
{
    const SEL selector=@selector(setSamplePositions:count:);
    const IMP function=[pass methodForSelector:selector];
    if(!function)return false;
    auto setPositions=reinterpret_cast<void(*)(id,SEL,const MTLSamplePosition *,NSUInteger)>(function);
    if(!(samples|pixels)){
        setPositions(pass,selector,nullptr,0);
    }else if((pixels==1||pixels==4)&&samples<=16&&((0x10116u>>samples)&1u)&&samples*pixels<=16){
        MTLSamplePosition native[16];
        for(std::uint32_t i=0;i<samples*pixels;++i){
            native[i]={float(positions[2*i]+8)*0.0625f,float(positions[2*i+1]+8)*0.0625f};
        }
        setPositions(pass,selector,native,samples*pixels);
    }
    return true;
}

MetalDevice::MetalDevice(id<MTLDevice> device,const ASBApplicationProfile *applicationProfile,
    std::shared_ptr<NativeMemoryAccount> account)
    : device_([device retain]),account_(std::move(account)),applicationProfile_(applicationProfile) {}

bool MetalDevice::unsafePositionInvariance() const noexcept
{
    return asb_application_profile_byte(applicationProfile_,0x18)!=0;
}

MetalDevice *MetalDevice::create(std::string_view application, std::shared_ptr<NativeMemoryAccount> account)
{
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device)
        return nullptr;
    initializeSamplerCapabilities(device);
    initializeTextureFormats(device);
    const auto *profile=asb_application_profile(application.data(),application.size());
    auto *result = new (std::nothrow) MetalDevice(device,profile,std::move(account));
    [device release];
    return result;
}

void MetalDevice::CommandPairPool::clear() noexcept
{
    for(const auto &slot:slots){
        [slot.pair.allocator release];
        [slot.pair.command release];
        [slot.pair.residency release];
    }
    slots.clear();
}

NativeMetal4CommandPair MetalDevice::CommandPairPool::acquire(id<MTLDevice> device)
{
    std::lock_guard<CommandPairPool> lock(*this);
    if(!slots.empty()){
        const auto pair=slots.back().pair;
        slots.pop_back();
        return pair;
    }
    return {[device newCommandAllocator],[device newCommandBuffer]};
}

void MetalDevice::CommandPairPool::put(NativeMetal4CommandPair pair)
{
    [pair.allocator reset];
    if(pair.residency.allocationCount){
        [pair.residency removeAllAllocations];
        [pair.residency commit];
    }
    std::lock_guard<CommandPairPool> lock(*this);
    slots.push_back({pair,++age});
    if(age%300||slots.size()<=4)return;
    auto first=slots.begin();
    const auto end=slots.end()-4;
    while(first!=end&&first->age+300<age){
        [first->pair.allocator release];
        [first->pair.command release];
        [first->pair.residency release];
        ++first;
    }
    if(first!=slots.begin())slots.erase(slots.begin(),first);
}

NativeMetal4CommandPair MetalDevice::acquirePresentCommandPair() const
{
    return presentCommandPairs_.acquire(device_);
}

NativeMetal4CommandPair MetalDevice::acquireFlushEventCommandPair() const
{
    return flushEventCommandPairs_.acquire(device_);
}

NativeMetal4CommandPair MetalDevice::acquireCommandPair() const
{
    if(![device_ respondsToSelector:@selector(newCommandAllocator)])return {};
    auto pair=commandPairs_.acquire(device_);
    if(!pair.allocator||!pair.command){
        [pair.allocator release];[pair.command release];[pair.residency release];
        return {};
    }
    return pair;
}

void MetalDevice::returnCommandPair(NativeMetal4CommandPair pair) const noexcept
{
    if(pair.allocator&&pair.command){
        try{commandPairs_.put(pair);return;}
        catch(const std::bad_alloc &){}catch(const std::length_error &){}
    }
    [pair.allocator release];[pair.command release];[pair.residency release];
}

MetalDevice::~MetalDevice()
{
    while(transientCount_)[transientBuffers_[--transientCount_] release];
    commandPairs_.clear();
    presentCommandPairs_.clear();
    flushEventCommandPairs_.clear();
    shaderStages_.clear();
    for(const auto &state:depthStencilStates_)[state.second release];
    [modernCompiler_ release];
    [tessellatorTables_ release];
    [raytracingNull_ release];
    [raytracingDummy_ release];
    [atomic64Lock_ release];
    [device_ release];
}

id<MTLBuffer> MetalDevice::tessellatorTables() const
{
    std::lock_guard<std::mutex> lock(tessellatorTablesMutex_);
    if(!tessellatorTables_){
        auto buffer=[device_ newBufferWithLength:IRRuntimeTessellatorTablesSize() options:MTLResourceStorageModeShared];
        if(!buffer)return nil;
        IRRuntimeLoadTessellatorTables(buffer);
        tessellatorTables_=buffer;
    }
    return tessellatorTables_;
}

id<MTLBuffer> MetalDevice::atomic64Lock() const
{
    std::lock_guard<std::mutex> lock(atomic64LockMutex_);
    if(!atomic64Lock_){
        auto buffer=[device_ newBufferWithLength:sizeof(std::uint32_t) options:MTLResourceStorageModeShared];
        if(!buffer)return nil;
        std::memset(buffer.contents,0,buffer.length);
        atomic64Lock_=buffer;
    }
    return atomic64Lock_;
}

bool MetalDevice::workGraphsSupported() const
{
    std::call_once(workGraphSupportOnce_,[&]{
        if(![device_ supportsFamily:MTLGPUFamilyApple10]||![device_ supportsFamily:MTLGPUFamilyMetal4]||
            !modernCompiler()||!atomic64Lock())return;
        auto queue=newQueue();
        auto command=queue?[queue commandBuffer]:nil;
        auto encoder=command?[command computeCommandEncoder]:nil;
        workGraphSupport_=encoder&&[encoder respondsToSelector:sel_registerName("encodeStartDoWhile")]&&
            [encoder respondsToSelector:sel_registerName("encodeEndDoWhile:offset:comparison:referenceValue:")];
        [encoder endEncoding];
        [queue release];
    });
    return workGraphSupport_;
}

id<MTLBuffer> MetalDevice::raytracingDummyBuffer() const
{
    std::lock_guard<std::mutex> lock(raytracingDummyMutex_);
    if(!raytracingDummy_){
        auto buffer=[device_ newBufferWithLength:256 options:MTLResourceStorageModeShared];
        if(!buffer)return nil;
        std::memset(buffer.contents,0,buffer.length);
        raytracingDummy_=buffer;
    }
    return raytracingDummy_;
}

id<MTLAccelerationStructure> MetalDevice::nullRaytracingAccelerationStructure() const
{
    auto dummy=raytracingDummyBuffer();
    if(!dummy)return nil;
    std::lock_guard<std::mutex> lock(raytracingDummyMutex_);
    if(raytracingNull_)return raytracingNull_;
    auto primitive=[MTLPrimitiveAccelerationStructureDescriptor new];
    auto triangle=[MTLAccelerationStructureTriangleGeometryDescriptor new];
    triangle.vertexBuffer=dummy;triangle.indexBuffer=dummy;triangle.triangleCount=0;
    primitive.geometryDescriptors=@[triangle];
    const auto sizes=[device_ accelerationStructureSizesWithDescriptor:primitive];
    auto result=[device_ newAccelerationStructureWithDescriptor:primitive];
    auto scratch=[device_ newBufferWithLength:std::max<NSUInteger>(16,sizes.buildScratchBufferSize)
        options:MTLResourceStorageModePrivate];
    auto queue=[device_ newCommandQueue];
    if(result&&scratch&&queue){
        auto command=[queue commandBuffer];auto encoder=[command accelerationStructureCommandEncoder];
        if(encoder){
            [encoder buildAccelerationStructure:result descriptor:primitive scratchBuffer:scratch scratchBufferOffset:0];
            [encoder endEncoding];[command commit];[command waitUntilCompleted];
            if(command.status==MTLCommandBufferStatusCompleted){raytracingNull_=result;result=nil;}
        }
    }
    [queue release];[scratch release];[result release];[triangle release];[primitive release];
    return raytracingNull_;
}

id<MTL4Compiler> MetalDevice::modernCompiler() const
{
    std::lock_guard<std::mutex> lock(modernCompilerMutex_);
    if(!modernCompilerAttempted_){
        modernCompilerAttempted_=true;
        if([device_ respondsToSelector:@selector(newCompilerWithDescriptor:error:)]){
            auto descriptor=[MTL4CompilerDescriptor new];NSError *error=nil;
            modernCompiler_=[device_ newCompilerWithDescriptor:descriptor error:&error];
            [descriptor release];
            if(!modernCompiler_&&error)NSLog(@"ASB native Metal4 compiler: %@",error);
        }
    }
    return modernCompiler_;
}

NativeTransientStorage::~NativeTransientStorage()
{
    if(owner_&&!blocks_.empty()){
        std::lock_guard<std::mutex> lock(owner_->transientMutex_);
        for(auto &block:blocks_){
            if(owner_->transientCount_==owner_->transientBuffers_.size())break;
            if(block.storage!=MTLStorageModeShared||block.capacity!=BlockSize)continue;
            owner_->transientBuffers_[owner_->transientCount_++]=block.buffer;
            block.buffer=nil;
        }
    }
    for(const auto &block:blocks_)[block.buffer release];
}

NativeTransientStorage::Allocation NativeTransientStorage::allocate(id<MTLDevice> device,
    NSUInteger length,NSUInteger alignment,MTLStorageMode storage)
{
    if(storage!=MTLStorageModeShared&&storage!=MTLStorageModePrivate)return {};
    const bool cpuVisible=storage==MTLStorageModeShared;
    alignment=std::max<NSUInteger>(16,alignment);
    const auto maximum=std::numeric_limits<NSUInteger>::max();
    if(!length||length>maximum-15)return {};
    const auto rounded=(length+15)&~NSUInteger(15);
    for(auto it=blocks_.rbegin();it!=blocks_.rend();++it){
        auto &block=*it;
        if(block.storage!=storage)continue;
        const auto remainder=block.used%alignment;
        const auto padding=remainder?alignment-remainder:0;
        if(padding>block.capacity-block.used||rounded>block.capacity-block.used-padding)continue;
        const auto offset=block.used+padding;
        if(cpuVisible)std::memset(static_cast<std::byte *>(block.buffer.contents)+offset,0,rounded);
        block.used=offset+rounded;
        return {block.buffer,offset};
    }
    const auto capacity=std::max<NSUInteger>(BlockSize,rounded);
    id<MTLBuffer> buffer=nil;
    if(cpuVisible&&capacity==BlockSize&&owner_){
        if(owner_->native()!=device)return {};
        std::lock_guard<std::mutex> lock(owner_->transientMutex_);
        if(owner_->transientCount_)buffer=owner_->transientBuffers_[--owner_->transientCount_];
    }
    if(!buffer)buffer=[device newBufferWithLength:capacity
        options:cpuVisible?(MTLResourceStorageModeShared|MTLResourceCPUCacheModeWriteCombined):MTLResourceStorageModePrivate];
    if(!buffer||(cpuVisible&&!buffer.contents)){[buffer release];return {};}
    try{blocks_.push_back({buffer,rounded,capacity,storage});}
    catch(const std::bad_alloc &){[buffer release];return {};}
    if(cpuVisible)std::memset(buffer.contents,0,rounded);
    return {buffer,0};
}

NativeUtilityEncoding::~NativeUtilityEncoding()
{
    finish();
    for(const auto &entry:multisampleViews_)[entry.second release];
}

void NativeUtilityEncoding::finish()
{
    if(computeEncoder){
        [computeEncoder updateFence:fence];
        [computeEncoder endEncoding];
        computeEncoder=nil;
    }
    if(renderEncoder){
        [renderEncoder updateFence:fence afterStages:MTLRenderStageFragment];
        [renderEncoder endEncoding];
        renderEncoder=nil;
    }
    [attachment release];attachment=nil;
    [pass release];pass=nil;
    root=nil;level=0;format=MTLPixelFormatInvalid;
}

id<MTLComputeCommandEncoder> NativeUtilityEncoding::compute(id<MTLCommandBuffer> submission,bool wait)
{
    if(computeEncoder){
        if(wait)[computeEncoder memoryBarrierWithScope:MTLBarrierScopeBuffers|MTLBarrierScopeTextures];
        return computeEncoder;
    }
    finish();
    computeEncoder=[submission computeCommandEncoder];
    if(wait&&computeEncoder)[computeEncoder waitForFence:fence];
    return computeEncoder;
}

bool NativeUtilityEncoding::prepareColorArray(id<MTLTexture> texture,NSUInteger mip,MTLPixelFormat pixelFormat)
{
    if(!texture||texture.textureType!=MTLTextureType2DArray||texture.sampleCount!=1||
        mip>=texture.mipmapLevelCount||texture.arrayLength>UINT32_MAX/6)return false;
    if(root==texture&&level==mip&&format==pixelFormat)return attachment!=nil;
    finish();
    attachment=pixelFormat==texture.pixelFormat?[texture retain]:
        newNativeTextureView(texture,pixelFormat,texture.textureType,NSMakeRange(0,texture.mipmapLevelCount),
            NSMakeRange(0,texture.arrayLength),MTLTextureSwizzleChannelsDefault);
    if(!attachment)return false;
    root=texture;level=mip;format=pixelFormat;
    pass=[[MTLRenderPassDescriptor renderPassDescriptor] retain];
    pass.renderTargetArrayLength=texture.arrayLength;
    auto color=pass.colorAttachments[0];
    color.texture=attachment;color.level=mip;
    color.loadAction=MTLLoadActionLoad;color.storeAction=MTLStoreActionStore;
    return true;
}

id<MTLTexture> NativeUtilityEncoding::multisampleView(id<MTLTexture> texture,NSUInteger mip,NSUInteger slice,
    MTLPixelFormat pixelFormat)
{
    const auto key=std::make_tuple(texture,mip,slice,pixelFormat);
    const auto found=multisampleViews_.find(key);
    if(found!=multisampleViews_.end())return found->second;
    const auto view=texture.textureType==MTLTextureType2DMultisample&&pixelFormat==texture.pixelFormat&&!mip&&!slice?
        [texture retain]:[texture newTextureViewWithPixelFormat:pixelFormat textureType:MTLTextureType2DMultisample
            levels:NSMakeRange(mip,1) slices:NSMakeRange(slice,1)];
    if(!view)return nil;
    try{multisampleViews_.emplace(key,view);}
    catch(const std::bad_alloc &){[view release];return nil;}
    return view;
}

id<MTLCommandQueue> MetalDevice::newQueue() const
{
    return [device_ newCommandQueue];
}

bool NativeMemoryAccount::acquire(std::uint64_t bytes,bool shared)
{
    if ((shared&&!sharedBudget_)||!asb_gpu_budget_acquire(budget_.get(),bytes,shared)) return false;
    (shared?sharedUsed_:used_).fetch_add(bytes,std::memory_order_release);
    return true;
}

void NativeMemoryAccount::release(std::uint64_t bytes,bool shared)
{
    (shared?sharedUsed_:used_).fetch_sub(bytes,std::memory_order_release);
    asb_gpu_budget_release(budget_.get(),bytes,shared);
}

NativeMemoryCharge::~NativeMemoryCharge()
{
    if (bytes_) {
        if(resident_&&!shared_)account_->residentUsed_.fetch_sub(bytes_,std::memory_order_release);
        account_->release(bytes_,shared_);
    }
}

bool NativeMemoryCharge::resize(std::uint64_t bytes)
{
    if(bytes>bytes_){
        const auto additional=bytes-bytes_;
        if(account_->acquire(additional,shared_)){
            if(resident_&&!shared_)account_->residentUsed_.fetch_add(additional,std::memory_order_release);
        }else{
            if(!account_->acquire(bytes,!shared_))return false;
            if(resident_){
                if(shared_)account_->residentUsed_.fetch_add(bytes,std::memory_order_release);
                else account_->residentUsed_.fetch_sub(bytes_,std::memory_order_release);
            }
            account_->release(bytes_,shared_);
            shared_=!shared_;
        }
    }else if(bytes<bytes_){
        const auto released=bytes_-bytes;
        if(resident_&&!shared_)account_->residentUsed_.fetch_sub(released,std::memory_order_release);
        account_->release(released,shared_);
    }
    bytes_=bytes;
    return true;
}

void NativeMemoryCharge::setResident(bool resident)
{
    if(resident_==resident)return;
    if(!shared_){
        if(resident)account_->residentUsed_.fetch_add(bytes_,std::memory_order_release);
        else account_->residentUsed_.fetch_sub(bytes_,std::memory_order_release);
    }
    resident_=resident;
    const bool targetShared=!resident;
    if(bytes_&&shared_!=targetShared&&account_->acquire(bytes_,targetShared)){
        account_->release(bytes_,shared_);
        shared_=targetShared;
        if(resident&&!shared_)account_->residentUsed_.fetch_add(bytes_,std::memory_order_release);
    }
}

bool MetalDevice::reserveMemory(std::uint64_t bytes,NativeMemoryLease &lease) const
{
    if (!account_) return true;
    try {
        auto reservation=std::make_shared<NativeMemoryCharge>(account_);
        if (!reservation->resize(bytes)) return false;
        lease=std::move(reservation);
        return true;
    } catch (const std::bad_alloc &) { return false; }
}

template<class Factory>
static auto newBudgetedAllocation(const MetalDevice &device,std::uint64_t estimate,NativeMemoryLease &lease,Factory make)
    -> decltype(make())
{
    NativeMemoryLease reservation;
    if (!device.reserveMemory(estimate,reservation)) return nil;
    auto allocation=make();
    if (!allocation) return nil;
    if (reservation && !reservation->resize(allocation.allocatedSize)) {
        [allocation release];
        return nil;
    }
    lease=std::move(reservation);
    return allocation;
}

id<MTLBuffer> MetalDevice::newBuffer(NSUInteger length,MTLResourceOptions options,NativeMemoryLease &lease) const
{
    const auto estimate=account_?[device_ heapBufferSizeAndAlignWithLength:length options:options].size:0;
    return newBudgetedAllocation(*this,std::max<std::uint64_t>(length,estimate),lease,
        [&]{return [device_ newBufferWithLength:length options:options];});
}

id<MTLTexture> MetalDevice::newTexture(MTLTextureDescriptor *descriptor,NativeMemoryLease &lease) const
{
    const auto estimate=account_?[device_ heapTextureSizeAndAlignWithDescriptor:descriptor].size:0;
    return newBudgetedAllocation(*this,estimate,lease,[&]{return [device_ newTextureWithDescriptor:descriptor];});
}

id<MTLHeap> MetalDevice::newHeap(MTLHeapDescriptor *descriptor,NativeMemoryLease &lease) const
{
    return newBudgetedAllocation(*this,descriptor.size,lease,[&]{return [device_ newHeapWithDescriptor:descriptor];});
}

static MTLStencilDescriptor *newStencilFace(const std::uint8_t *face,
    std::uint8_t readMask,std::uint8_t writeMask)
{
    auto *target=[MTLStencilDescriptor new];
    target.stencilCompareFunction=static_cast<MTLCompareFunction>(face[0]);
    target.depthStencilPassOperation=static_cast<MTLStencilOperation>(face[1]);
    target.depthFailureOperation=static_cast<MTLStencilOperation>(face[2]);
    target.stencilFailureOperation=static_cast<MTLStencilOperation>(face[3]);
    target.readMask = readMask;
    target.writeMask = writeMask;
    return target;
}

id<MTLDepthStencilState> MetalDevice::depthStencilState(const std::uint8_t *bytes) const
{
    std::array<std::uint8_t,14> key;
    std::copy_n(bytes,key.size(),key.data());
    std::lock_guard<std::mutex> lock(depthStencilMutex_);
    auto &state=depthStencilStates_[key];
    if(state)return state;
    auto *front=newStencilFace(key.data()+4,key[2],key[3]);
    auto *back=newStencilFace(key.data()+8,key[12],key[13]);
    auto *descriptor=[MTLDepthStencilDescriptor new];
    descriptor.depthWriteEnabled=key[0]!=0;
    descriptor.depthCompareFunction=static_cast<MTLCompareFunction>(key[1]);
    descriptor.frontFaceStencil=front;
    descriptor.backFaceStencil=back;
    state=[device_ newDepthStencilStateWithDescriptor:descriptor];
    [descriptor release];
    [front release];[back release];
    return state;
}

id<MTLDepthStencilState> MetalDevice::invertedDepthBoundsState() const
{
    const std::uint8_t key[14]={0,MTLCompareFunctionNever,0xff,0,MTLCompareFunctionAlways,
        MTLStencilOperationKeep,MTLStencilOperationKeep,MTLStencilOperationKeep,
        MTLCompareFunctionAlways,MTLStencilOperationKeep,MTLStencilOperationKeep,MTLStencilOperationKeep,0xff,0};
    return depthStencilState(key);
}

struct DepthStencilVariants {
    bool depth=false,depthWrite=false,depthBounds=false,stencil=false;
    std::uint8_t depthComparison=MTLCompareFunctionAlways;
    std::uint8_t stencilRead=0,stencilWrite=0;
    std::array<std::uint8_t,8> faces{};
};

static DepthStencilVariants depthStencilVariants(const D3D12_DEPTH_STENCIL_DESC2 &description,bool independent)
{
    const auto &front=description.FrontFace;
    const auto &back=description.BackFace;
    DepthStencilVariants result{};
    result.depth=description.DepthEnable!=0;
    result.depthWrite=result.depth&&static_cast<std::uint8_t>(description.DepthWriteMask)==1;
    const auto compare=[](D3D12_COMPARISON_FUNC value){
        return static_cast<std::uint8_t>(metalCompareFunction(
            static_cast<std::uint32_t>(value)));
    };
    if(result.depth){
        result.depthComparison=compare(description.DepthFunc);
        result.depthBounds=description.DepthBoundsTestEnable!=0;
    }
    result.stencil=description.StencilEnable!=0;
    if(result.stencil){
        result.stencilRead=independent?0:front.StencilReadMask;
        result.stencilWrite=independent?0xff:front.StencilWriteMask;
        const auto operation=[](D3D12_STENCIL_OP value){
            return static_cast<std::uint8_t>(metalStencilOperation(
                static_cast<std::uint32_t>(value)));
        };
        result.faces={compare(front.StencilFunc),operation(front.StencilPassOp),
            operation(front.StencilDepthFailOp),operation(front.StencilFailOp),
            compare(back.StencilFunc),operation(back.StencilPassOp),
            operation(back.StencilDepthFailOp),operation(back.StencilFailOp)};
    }
    return result;
}

bool MetalDevice::newDepthStencilStates(const D3D12_DEPTH_STENCIL_DESC2 &description,
    std::array<id<MTLDepthStencilState>,16> &states) const
{
    const auto &front=description.FrontFace;
    const auto &back=description.BackFace;
    const bool independent=front.StencilReadMask!=back.StencilReadMask||front.StencilWriteMask!=back.StencilWriteMask;
    const auto desc=depthStencilVariants(description,independent);
    std::array<id<MTLDepthStencilState>,16> variants{};
    for(unsigned i=0;i<variants.size();++i){
        const auto alias=i&~((i<8?4u:0u)|(!(i&2)?1u:0u));
        if(alias!=i){
            variants[i]=variants[alias];
            continue;
        }
        std::uint8_t key[14]={0,MTLCompareFunctionAlways,0xff,0,MTLCompareFunctionAlways,0,0,0,
            MTLCompareFunctionAlways,0,0,0,0xff,0};
        if(i>=8){
            key[0]=desc.depthWrite&&!(i&4);
            if(desc.depth)key[1]=desc.depthComparison;
        }
        if(desc.stencil&&(i&2)){
            key[2]=key[12]=desc.stencilRead;
            if(!(i&1))key[3]=key[13]=desc.stencilWrite;
            std::copy(desc.faces.begin(),desc.faces.end(),key+4);
            if(independent){
                key[2]=front.StencilReadMask;key[12]=back.StencilReadMask;
                if(key[3]){key[3]=front.StencilWriteMask;key[13]=back.StencilWriteMask;}
            }
        }
        variants[i]=depthStencilState(key);
    }
    for(auto state:variants)if(!state)return false;
    for(unsigned i=0;i<states.size();++i)states[i]=[variants[i] retain];
    return true;
}

static NativeBlendState translateBlendDescription(const D3D12_BLEND_DESC &description)
{
    NativeBlendState result{};
    result.alphaToCoverage=description.AlphaToCoverageEnable!=0;
    result.independentBlend=description.IndependentBlendEnable!=0;
    for(unsigned i=0;i<std::size(result.renderTargets);++i){
        const auto &source=description.RenderTarget[i];
        auto &target=result.renderTargets[i];
        target.blendEnable=source.BlendEnable!=0;
        target.logicOpEnable=source.LogicOpEnable!=0;
        target.srcBlend=target.blendEnable?static_cast<std::uint8_t>(source.SrcBlend):1;
        target.destBlend=target.blendEnable?static_cast<std::uint8_t>(source.DestBlend):1;
        target.blendOp=target.blendEnable?static_cast<std::uint8_t>(source.BlendOp):1;
        target.srcBlendAlpha=target.blendEnable?static_cast<std::uint8_t>(source.SrcBlendAlpha):1;
        target.destBlendAlpha=target.blendEnable?static_cast<std::uint8_t>(source.DestBlendAlpha):1;
        target.blendOpAlpha=target.blendEnable?static_cast<std::uint8_t>(source.BlendOpAlpha):1;
        if(target.logicOpEnable)target.logicOp=static_cast<std::uint8_t>(source.LogicOp);
        target.renderTargetWriteMask=source.RenderTargetWriteMask;
    }
    return result;
}

template<class Descriptor>
static bool applyAttachmentPolicyImpl(Descriptor *pipeline,const NativeAttachmentPolicy &policy)
{
    std::uint64_t formats=0;
    bool logicRequested=false;
    const auto attachments=pipeline.colorAttachments;
    for(unsigned i=0;i<policy.targets.size();++i){
        formats|=std::uint64_t(attachments[i].pixelFormat)<<(i*8);
        logicRequested|=policy.targets[i].logic;
    }
    bool enabled=false;
    NSUInteger operation=0;
    for(unsigned i=0;i<policy.targets.size();++i){
        const auto format=static_cast<MTLPixelFormat>((formats>>(i*8))&255);
        if(format==MTLPixelFormatInvalid||(policy.dualSource&&i>=policy.count))continue;
        const auto attachment=attachments[i];
        attachment.pixelFormat=format;
        if(i>=policy.count){
            attachment.blendingEnabled=NO;
            attachment.writeMask=MTLColorWriteMaskNone;
            continue;
        }
        const auto &target=policy.targets[i];
        attachment.blendingEnabled=target.blend;
        attachment.sourceRGBBlendFactor=static_cast<MTLBlendFactor>(target.sourceRGB);
        attachment.destinationRGBBlendFactor=static_cast<MTLBlendFactor>(target.destRGB);
        attachment.rgbBlendOperation=static_cast<MTLBlendOperation>(target.rgbOperation);
        attachment.sourceAlphaBlendFactor=static_cast<MTLBlendFactor>(target.sourceAlpha);
        attachment.destinationAlphaBlendFactor=static_cast<MTLBlendFactor>(target.destAlpha);
        attachment.alphaBlendOperation=static_cast<MTLBlendOperation>(target.alphaOperation);
        auto mask=static_cast<MTLColorWriteMask>(target.writeMask);
        if(format==MTLPixelFormatRGB9E5Float&&mask!=MTLColorWriteMaskNone&&mask!=MTLColorWriteMaskAll){
            const auto rgb=MTLColorWriteMaskRed|MTLColorWriteMaskGreen|MTLColorWriteMaskBlue;
            mask=(mask&rgb)?MTLColorWriteMaskAll:MTLColorWriteMaskNone;
        }
        attachment.writeMask=mask;
        enabled|=target.logic;
        operation|=target.logicOperation;
    }
    if(enabled&&!nativeLogicOperations())return false;
    if(enabled||(logicRequested&&nativeLogicOperations())){
        reinterpret_cast<void(*)(id,SEL,BOOL)>(objc_msgSend)(pipeline,NSSelectorFromString(@"setLogicOperationEnabled:"),enabled);
        if(enabled)reinterpret_cast<void(*)(id,SEL,NSUInteger)>(objc_msgSend)(pipeline,
            NSSelectorFromString(@"setLogicOperation:"),operation);
    }
    return true;
}

template<class Descriptor>
static bool applyBlendStateImpl(Descriptor *pipeline,const D3D12_BLEND_DESC &description,
    unsigned colorAttachmentCount,NativeAttachmentPolicy &policy,std::uint8_t opaqueAlphaTargets)
{
    if(!pipeline||colorAttachmentCount>D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)return false;
    const auto decoded=translateBlendDescription(description);
    policy={};policy.count=static_cast<std::uint8_t>(colorAttachmentCount);
    policy.dualSource=IsDualSourceBlendingEnabled(decoded.renderTargets[0]);
    for(unsigned i=0;i<colorAttachmentCount;++i){
        const auto &source=decoded.renderTargets[decoded.independentBlend?i:0];
        if(pipeline.colorAttachments[i].pixelFormat==MTLPixelFormatInvalid)continue;
        if(source.logicOpEnable&&
            (source.blendEnable||decoded.independentBlend||!nativeLogicOperations()))return false;
        auto &target=policy.targets[i];
        target.blend=source.blendEnable;target.logic=source.logicOpEnable;
        const auto format=pipeline.colorAttachments[i].pixelFormat;
        const bool opaque=(opaqueAlphaTargets&(1u<<i))!=0;
        const bool opaqueUnorm=opaque&&(format==MTLPixelFormatBGRA8Unorm||format==MTLPixelFormatBGRA8Unorm_sRGB);
        const auto rgbFactor=[&](std::uint32_t factor){
            if(opaqueUnorm){
                if(factor==D3D12_BLEND_DEST_ALPHA)return MTLBlendFactorOne;
                if(factor==D3D12_BLEND_INV_DEST_ALPHA||factor==D3D12_BLEND_SRC_ALPHA_SAT)return MTLBlendFactorZero;
            }
            return metalBlendFactor(factor,false);
        };
        target.sourceRGB=static_cast<std::uint8_t>(rgbFactor(source.srcBlend));
        target.destRGB=static_cast<std::uint8_t>(rgbFactor(source.destBlend));
        target.rgbOperation=static_cast<std::uint8_t>(metalBlendOperation(static_cast<std::uint32_t>(source.blendOp)));
        target.sourceAlpha=static_cast<std::uint8_t>(metalBlendFactor(static_cast<std::uint32_t>(source.srcBlendAlpha),true));
        target.destAlpha=static_cast<std::uint8_t>(metalBlendFactor(static_cast<std::uint32_t>(source.destBlendAlpha),true));
        target.alphaOperation=static_cast<std::uint8_t>(metalBlendOperation(static_cast<std::uint32_t>(source.blendOpAlpha)));
        if(source.logicOpEnable)target.logicOperation=static_cast<std::uint8_t>(metalLogicOperation(static_cast<std::uint32_t>(source.logicOp)));
        target.writeMask=static_cast<std::uint8_t>(metalColorWriteMask(static_cast<std::uint32_t>(source.renderTargetWriteMask)));
        if(opaque)target.writeMask&=~static_cast<std::uint8_t>(MTLColorWriteMaskAlpha);
        if(format==MTLPixelFormatBGR5A1Unorm&&target.blend){
            const auto readsAlpha=[](std::uint8_t factor){
                return factor==MTLBlendFactorDestinationAlpha||factor==MTLBlendFactorOneMinusDestinationAlpha||
                    factor==MTLBlendFactorSourceAlphaSaturated;
            };
            policy.requiresStoredAlpha|=readsAlpha(target.sourceRGB)||readsAlpha(target.destRGB);
        }
    }
    pipeline.alphaToCoverageEnabled=decoded.alphaToCoverage;
    return applyAttachmentPolicyImpl(pipeline,policy);
}

bool applyBlendState(MTLRenderPipelineDescriptor *pipeline,const D3D12_BLEND_DESC &description,
    unsigned colorAttachmentCount,NativeAttachmentPolicy &policy,std::uint8_t opaqueAlphaTargets)
{return applyBlendStateImpl(pipeline,description,colorAttachmentCount,policy,opaqueAlphaTargets);}
bool applyBlendState(MTLMeshRenderPipelineDescriptor *pipeline,const D3D12_BLEND_DESC &description,
    unsigned colorAttachmentCount,NativeAttachmentPolicy &policy,std::uint8_t opaqueAlphaTargets)
{return applyBlendStateImpl(pipeline,description,colorAttachmentCount,policy,opaqueAlphaTargets);}
bool applyAttachmentPolicy(MTLRenderPipelineDescriptor *pipeline,const NativeAttachmentPolicy &policy)
{return applyAttachmentPolicyImpl(pipeline,policy);}
bool applyAttachmentPolicy(MTLMeshRenderPipelineDescriptor *pipeline,const NativeAttachmentPolicy &policy)
{return applyAttachmentPolicyImpl(pipeline,policy);}

bool encodeBufferCopy(id<MTLCommandBuffer> submission,
                      id<MTLBuffer> source, NSUInteger sourceOffset,
                      id<MTLBuffer> destination, NSUInteger destinationOffset,
                      NSUInteger bytes, id<MTLFence> fence, bool wait, id<MTLBlitCommandEncoder> batch)
{
    if (!submission || !source || !destination ||
        sourceOffset > source.length || bytes > source.length - sourceOffset ||
        destinationOffset > destination.length || bytes > destination.length - destinationOffset)
        return false;
    if (!bytes)
        return true;
    id<MTLBlitCommandEncoder> encoder = batch ? batch : [submission blitCommandEncoder];
    if (!encoder)
        return false;
    if (!batch && fence && wait)
        [encoder waitForFence:fence];
    [encoder copyFromBuffer:source sourceOffset:sourceOffset toBuffer:destination
          destinationOffset:destinationOffset size:bytes];
    if (!batch) {
        if (fence)
            [encoder updateFence:fence];
        [encoder endEncoding];
    }
    return true;
}

void encodeSignal(id<MTLCommandBuffer> submission, id<MTLEvent> event, std::uint64_t value)
{
    [submission encodeSignalEvent:event value:value];
}

void encodeWait(id<MTLCommandBuffer> submission, id<MTLEvent> event, std::uint64_t value)
{
    encodeTimedWaitForEvent(submission, event, value);
}

void encodeWait(id<MTL4CommandQueue> queue, id<MTLEvent> event, std::uint64_t value)
{
    const auto selector=@selector(waitForEvent:value:timeout:);
    const auto method=class_getInstanceMethod(object_getClass(queue),selector);
    const auto encoding=method?method_getTypeEncoding(method):nullptr;
    if(encoding&&std::strcmp(encoding,"v36@0:8@16Q24S32")==0)
        encodeTimedWaitForEvent(queue,event,value);
    else [queue waitForEvent:event value:value];
}

} // namespace asb
