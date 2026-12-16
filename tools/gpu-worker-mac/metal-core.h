#pragma once

#import <Metal/Metal.h>
#include <os/lock.h>
#include <cstdint>
#include <atomic>
#include <array>
#include <map>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <memory>
#include <vector>
#include <tuple>
#include <cstddef>
#include <string_view>
#include "../transport/standard-surface.h"

struct ASBApplicationProfile;
struct D3D12_BLEND_DESC;
struct D3D12_DEPTH_STENCIL_DESC2;

namespace asb {

struct NativeShader;
class NativeMemoryAccount {
public:
    NativeMemoryAccount(std::shared_ptr<AsbGpuBudgetPage> budget,bool sharedBudget):budget_(std::move(budget)),sharedBudget_(sharedBudget){}
    std::uint64_t used() const noexcept { return used_.load(std::memory_order_acquire)+sharedUsed_.load(std::memory_order_acquire); }
    std::uint64_t residentUsed() const noexcept { return residentUsed_.load(std::memory_order_acquire); }
    std::uint64_t sharedUsed() const noexcept { return sharedUsed_.load(std::memory_order_acquire); }
private:
    friend class NativeMemoryCharge;
    std::shared_ptr<AsbGpuBudgetPage> budget_;
    bool sharedBudget_;
    std::atomic<std::uint64_t> used_{0},residentUsed_{0},sharedUsed_{0};
    bool acquire(std::uint64_t bytes,bool shared);
    void release(std::uint64_t bytes,bool shared);
};

class NativeMemoryCharge {
public:
    explicit NativeMemoryCharge(std::shared_ptr<NativeMemoryAccount> account):account_(std::move(account)){}
    ~NativeMemoryCharge();
    NativeMemoryCharge(const NativeMemoryCharge &)=delete;
    NativeMemoryCharge &operator=(const NativeMemoryCharge &)=delete;
    bool resize(std::uint64_t bytes);
    void setResident(bool resident);
private:
    std::shared_ptr<NativeMemoryAccount> account_;
    std::uint64_t bytes_=0;
    bool resident_=true,shared_=false;
};
using NativeMemoryLease=std::shared_ptr<NativeMemoryCharge>;
using NativeMemoryLeases=std::vector<NativeMemoryLease>;

struct NativeMetal4CommandPair {
    id<MTL4CommandAllocator> allocator;
    id<MTL4CommandBuffer> command;
    id<MTLResidencySet> residency=nil;
};

class MetalDevice;

class NativeTransientStorage {
public:
    struct Allocation { id<MTLBuffer> buffer=nil; NSUInteger offset=0; };
    NativeTransientStorage()=default;
    explicit NativeTransientStorage(const std::shared_ptr<MetalDevice> &owner):owner_(owner){}
    ~NativeTransientStorage();
    NativeTransientStorage(const NativeTransientStorage &)=delete;
    NativeTransientStorage &operator=(const NativeTransientStorage &)=delete;
    Allocation allocate(id<MTLDevice>,NSUInteger length,NSUInteger alignment,
        MTLStorageMode storage=MTLStorageModeShared);
private:
    static constexpr NSUInteger BlockSize=0x8000;
    std::shared_ptr<MetalDevice> owner_;
    struct Block { id<MTLBuffer> buffer; NSUInteger used,capacity; MTLStorageMode storage; };
    std::vector<Block> blocks_;
};

class NativeUtilityEncoding {
public:
    explicit NativeUtilityEncoding(id<MTLFence> value):fence(value){}
    ~NativeUtilityEncoding();
    NativeUtilityEncoding(const NativeUtilityEncoding &)=delete;
    NativeUtilityEncoding &operator=(const NativeUtilityEncoding &)=delete;
    void finish();
    id<MTLComputeCommandEncoder> compute(id<MTLCommandBuffer>,bool wait);
    bool prepareColorArray(id<MTLTexture>,NSUInteger level,MTLPixelFormat);
    id<MTLTexture> multisampleView(id<MTLTexture>,NSUInteger level,NSUInteger slice,MTLPixelFormat);
    id<MTLFence> fence;
    id<MTLComputeCommandEncoder> computeEncoder=nil;
    id<MTLRenderCommandEncoder> renderEncoder=nil;
    id<MTLTexture> root=nil,attachment=nil;
    MTLRenderPassDescriptor *pass=nil;
    NSUInteger level=0;
    MTLPixelFormat format=MTLPixelFormatInvalid;
private:
    std::map<std::tuple<id<MTLTexture>,NSUInteger,NSUInteger,MTLPixelFormat>,id<MTLTexture>> multisampleViews_;
};

// The host owns the Metal objects. The Windows transport sees object IDs.
class MetalDevice {
public:
    static MetalDevice *create(std::string_view application={}, std::shared_ptr<NativeMemoryAccount> account={});
    ~MetalDevice();
    MetalDevice(const MetalDevice &) = delete;
    MetalDevice &operator=(const MetalDevice &) = delete;

    id<MTLDevice> native() const noexcept { return device_; }
    bool unsafePositionInvariance() const noexcept;
    id<MTL4Compiler> modernCompiler() const;
    id<MTLBuffer> tessellatorTables() const;
    id<MTLBuffer> raytracingDummyBuffer() const;
    id<MTLBuffer> atomic64Lock() const;
    bool workGraphsSupported() const;
    id<MTLAccelerationStructure> nullRaytracingAccelerationStructure() const;
    NativeMetal4CommandPair acquireCommandPair() const;
    void returnCommandPair(NativeMetal4CommandPair) const noexcept;
    id<MTLCommandQueue> newQueue() const;
    id<MTLBuffer> newBuffer(NSUInteger length, MTLResourceOptions options, NativeMemoryLease &) const;
    id<MTLTexture> newTexture(MTLTextureDescriptor *descriptor, NativeMemoryLease &) const;
    id<MTLHeap> newHeap(MTLHeapDescriptor *descriptor, NativeMemoryLease &) const;
    bool reserveMemory(std::uint64_t bytes, NativeMemoryLease &) const;
    bool newDepthStencilStates(const D3D12_DEPTH_STENCIL_DESC2 &description,
        std::array<id<MTLDepthStencilState>,16> &states) const;
    id<MTLDepthStencilState> depthStencilState(const std::uint8_t *key) const;
    id<MTLDepthStencilState> invertedDepthBoundsState() const;
    std::shared_ptr<const NativeShader> compileCachedShader(std::vector<std::byte> key,std::uint32_t &error,
        const std::function<std::shared_ptr<const NativeShader>(const std::vector<std::byte> &)> &compile) const;

private:
    explicit MetalDevice(id<MTLDevice> device,const ASBApplicationProfile *applicationProfile,
        std::shared_ptr<NativeMemoryAccount> account);
    id<MTLDevice> device_;
    std::shared_ptr<NativeMemoryAccount> account_;
    mutable std::once_flag workGraphSupportOnce_;
    mutable bool workGraphSupport_=false;
    const ASBApplicationProfile *applicationProfile_;
    struct CommandPairSlot { NativeMetal4CommandPair pair; std::uint64_t age; };
    struct CommandPairPool {
        std::vector<CommandPairSlot> slots;
        std::uint64_t age=0;
        os_unfair_lock mutex=OS_UNFAIR_LOCK_INIT;

        void clear() noexcept;
        NativeMetal4CommandPair acquire(id<MTLDevice>);
        void put(NativeMetal4CommandPair);
        void lock() noexcept { os_unfair_lock_lock(&mutex); }
        void unlock() noexcept { os_unfair_lock_unlock(&mutex); }
    };
    mutable CommandPairPool commandPairs_,presentCommandPairs_,flushEventCommandPairs_;
    friend class NativeTransientStorage;
    std::mutex transientMutex_;
    std::array<id<MTLBuffer>,32> transientBuffers_{};
    std::size_t transientCount_=0;
    NativeMetal4CommandPair acquirePresentCommandPair() const;
    NativeMetal4CommandPair acquireFlushEventCommandPair() const;
    mutable std::mutex modernCompilerMutex_;
    mutable id<MTL4Compiler> modernCompiler_=nil;
    mutable bool modernCompilerAttempted_=false;
    mutable std::mutex tessellatorTablesMutex_;
    mutable id<MTLBuffer> tessellatorTables_=nil;
    mutable std::mutex atomic64LockMutex_;
    mutable id<MTLBuffer> atomic64Lock_=nil;
    mutable std::mutex raytracingDummyMutex_;
    mutable id<MTLBuffer> raytracingDummy_=nil;
    mutable id<MTLAccelerationStructure> raytracingNull_=nil;
    mutable std::mutex depthStencilMutex_;
    mutable std::map<std::array<std::uint8_t,14>,id<MTLDepthStencilState>> depthStencilStates_;
    struct ShaderStageEntry {
        std::condition_variable ready;
        std::shared_ptr<const NativeShader> shader;
        std::uint32_t error=0;
        bool complete=false;
    };
    mutable std::mutex shaderMutex_;
    mutable std::map<std::vector<std::byte>,std::shared_ptr<ShaderStageEntry>> shaderStages_;
};

bool nativeLogicOperations();
bool setNativeColorAttachmentMapping(id descriptor,bool enabled);
bool nativeFamily10Features(id<MTLDevice> device);
bool nativeAtomicCopy32Supported(id<MTLDevice> device);
bool nativeSampleQuality(id<MTLDevice> device,std::uint32_t count,std::uint32_t quality);
std::uint8_t ordinaryRgb32TypedBuffersPolicy() noexcept;
bool nativeBufferViewPoolsEnabled(id<MTLBuffer> buffer);
bool applyNativeDepthBounds(id<MTLRenderCommandEncoder>,bool,float,float);
bool setPipelineColorSampleCount(id descriptor,NSUInteger samples);
bool setPassColorSampleCount(MTLRenderPassDescriptor *pass,NSUInteger samples);
bool applyNativeSamplePositions(MTLRenderPassDescriptor *,std::uint32_t,std::uint32_t,const std::int8_t *);
struct NativeAttachmentPolicy {
    struct Target {
        bool blend=false,logic=false;
        std::uint8_t sourceRGB=0,destRGB=0,rgbOperation=0,sourceAlpha=0,destAlpha=0,alphaOperation=0;
        std::uint8_t logicOperation=0,writeMask=0;
    };
    std::array<Target,8> targets{};
    std::uint8_t count=0;
    bool dualSource=false,requiresStoredAlpha=false;
};
bool applyBlendState(MTLMeshRenderPipelineDescriptor *pipeline,
                     const D3D12_BLEND_DESC &description, unsigned int colorAttachmentCount,NativeAttachmentPolicy &,std::uint8_t opaqueAlphaTargets);
bool applyBlendState(MTLRenderPipelineDescriptor *pipeline,
                     const D3D12_BLEND_DESC &description, unsigned int colorAttachmentCount,NativeAttachmentPolicy &,std::uint8_t opaqueAlphaTargets);
bool applyAttachmentPolicy(MTLRenderPipelineDescriptor *,const NativeAttachmentPolicy &);
bool applyAttachmentPolicy(MTLMeshRenderPipelineDescriptor *,const NativeAttachmentPolicy &);

// Operates on one native submission. A persistent recording layer will own
// and retain the resources required by each execution of a D3D12 list.
bool encodeBufferCopy(id<MTLCommandBuffer> submission,
                      id<MTLBuffer> source, NSUInteger sourceOffset,
                      id<MTLBuffer> destination, NSUInteger destinationOffset,
                      NSUInteger bytes, id<MTLFence> fence = nil, bool wait = false,
                      id<MTLBlitCommandEncoder> batch = nil);
void encodeSignal(id<MTLCommandBuffer> submission, id<MTLEvent> event,
                  std::uint64_t value);
void encodeWait(id<MTLCommandBuffer> submission, id<MTLEvent> event,
                std::uint64_t value);
void encodeWait(id<MTL4CommandQueue> queue, id<MTLEvent> event,
                std::uint64_t value);

} // namespace asb
