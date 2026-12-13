#pragma once

#include "gpupv-transport.h"
#include "ddi-trace.h"
#if defined(_WIN32)
#include <winternl.h>
#endif
#pragma warning(push)
#pragma warning(disable: 4201)
#include <d3d12umddi.h>
#pragma warning(pop)

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <map>
#include <unordered_set>
#include <array>
#include <bitset>
#include <string>

namespace asb {
namespace ddi {

struct DescriptorHeap;
struct QueueScheduler;
struct PatchPipelineState;
struct Pipeline;
struct VideoHeapState;

struct RuntimeTables {
    std::mutex mutex;
    std::array<D3D12DDI_HRTTABLE, 2> commandLists{};
    D3D12DDI_HRTTABLE videoDecodeList{};
    D3D12DDI_HRTTABLE videoProcessList{};
    D3D12DDI_HRTTABLE videoEncodeList{};
};

struct WorkGraphProgramDescription {
    std::string name;
    std::vector<std::uint32_t> entryRecordBytes;
    std::vector<std::pair<std::string,std::uint32_t>> entryIds;
    std::vector<std::pair<std::string,std::uint32_t>> nodeIds;
    std::vector<std::uint32_t> nodeRecordBytes;
};
struct Device {
    D3D12DDI_HRTDEVICE runtime{};
    D3D12DDI_CORELAYER_DEVICECALLBACKS_0062 callbacks{};
    const D3DDDI_DEVICECALLBACKS *kernelCallbacks = nullptr;
    std::mutex shaderCacheMutex;
    D3D12DDI_SHADERCACHE_CALLBACKS_0021 shaderCacheCallbacks{};
    bool shaderCacheEnabled=false;
    std::shared_ptr<RuntimeTables> tables;
    GpuPvTransport transport;
    UINT64 interfaceVersion=0;
    std::once_flag nativeVideoCapsOnce;
    UINT nativeVideoVersion=0;
    std::atomic<UINT> enabledVideoVersion{0};
    UINT nativeVideoProfiles=0;
    std::once_flag nativeEncodeCapsOnce;
    UINT nativeEncodeProfiles=0;
    UINT encodeSpeedProfiles=0;
    std::mutex encodeCapsMutex;
    VideoCodecDescription supportedEncodeDescription{};
    VideoEncoderConfiguration supportedEncodeOptions{};
    std::uint64_t nativeVideoFeatures=0;
    bool nativeHevcExtendedReferences=false;
    std::mutex formatMutex;
    std::array<FormatInfo,192> formatCache{};
    std::bitset<192> cachedFormats{};
    std::shared_mutex descriptorMutex;
    std::map<std::uintptr_t, DescriptorHeap *> descriptorHeaps;
    using ViewKey = std::array<std::byte, sizeof(ViewDescription)>;
    std::map<ViewKey,NativeViewRecord> viewRecords;
    std::unordered_set<ObjectId> liveTypedViewResources;
    std::mutex metaCommandMutex;
    ObjectId gdeflatePipeline=0;
    std::mutex shaderIdentifierMutex;
    std::map<std::uint64_t,std::weak_ptr<ShaderIdentifierWire>> shaderIdentifiers;
    std::map<std::pair<ObjectId,std::uint64_t>,std::weak_ptr<const WorkGraphProgramDescription>> workGraphPrograms;
    std::map<ObjectId,std::weak_ptr<Pipeline>> genericPrograms;
    std::mutex queueMutex;
    std::vector<std::shared_ptr<QueueScheduler>> scheduledQueues;

    // Device format records are immutable native capabilities. D3D12Core
    // asks each format about dozens of sample counts during device
    // initialization; query the same actual host record only once.
    HRESULT queryFormat(UINT format,FormatInfo &info)
    {
        if(format>=formatCache.size())return transport.queryFormatInfo(format,info);
        std::lock_guard<std::mutex> guard(formatMutex);
        if(cachedFormats[format]){info=formatCache[format];return S_OK;}
        const auto status=transport.queryFormatInfo(format,info);
        if(SUCCEEDED(status)){formatCache[format]=info;cachedFormats.set(format);}
        return status;
    }

    void error(HRESULT status, const char *where = __builtin_FUNCTION(), UINT line = __builtin_LINE()) const
    {
        if (FAILED(status)){
            traceDdi("DeviceError",0,0,status);
            traceDdi(where,line,0,status);
            if(callbacks.pfnSetErrorCb)callbacks.pfnSetErrorCb(runtime,status);
        }
    }
};

struct CommandQueueState {
    Device *device;
    ObjectId identity;
    MappedBuffer completion;
    ~CommandQueueState();
};
struct CommandQueue {
    std::shared_ptr<CommandQueueState> state;
    D3D12DDI_HRTCOMMANDQUEUE runtime{};
    HANDLE context = {};
    std::mutex execution;
    std::shared_ptr<QueueScheduler> scheduler;
    HRESULT schedule(std::function<HRESULT()> work);
};

struct CommandPoolState {
    explicit CommandPoolState(Device *owner) : device(owner) {}
    Device *device;
    std::mutex lock;
    std::uint64_t generation = 1;
    bool alive = true;
    struct Submission {
        std::shared_ptr<CommandQueueState> queue;
        std::uint64_t completion;
        std::shared_ptr<std::atomic<UINT64>> deferred;
    };
    std::vector<Submission> submissions;
};
struct CommandPool {
    std::shared_ptr<CommandPoolState> state;
};
struct CommandRecorder {
    Device *device;
    std::shared_ptr<CommandPoolState> pool;
};

struct PublishedRecording {
    Device *device;
    ObjectId identity = 0;
    explicit PublishedRecording(Device *owner) : device(owner) {}
    ~PublishedRecording();
};

struct CommandList {
    CommandList(Device *owner, D3D12DDI_HRTCOMMANDLIST runtimeHandle, D3D12DDI_COMMAND_LIST_TYPE listType)
        : device(owner), runtime(runtimeHandle), type(listType) {}
    Device *device;
    D3D12DDI_HRTCOMMANDLIST runtime;
    D3D12DDI_COMMAND_LIST_TYPE type;
    CommandStream stream;
    std::shared_ptr<CommandPoolState> pool;
    std::uint64_t generation = 0;
    std::shared_ptr<PublishedRecording> remote;
    bool executedInline = false;
    bool closed = true;
    HRESULT failure = S_OK;
    bool renderPassActive = false;
    std::vector<ResolveRegionCommand> renderPassResolves;
    std::vector<ObjectId> descriptorHeapIdentities;
    D3D_PRIMITIVE_TOPOLOGY patchTopology=D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    std::shared_ptr<const WorkGraphProgramDescription> graphProgram;
    std::shared_ptr<PatchPipelineState> patchPipeline;
    std::vector<std::shared_ptr<PatchPipelineState>> patchPipelines;
    std::vector<std::shared_ptr<VideoHeapState>> videoHeaps;


    // MSVC's C++17-compatible source-location builtins preserve the
    // actual call site even when the runtime reports only device removal.
    void error(HRESULT status, const char *where = __builtin_FUNCTION(),
               UINT line = __builtin_LINE());
    template<class Function>
    void record(Function &&function, const char *where = __builtin_FUNCTION(),
                UINT line = __builtin_LINE())
    {
        if (closed) {
            error(E_INVALIDARG, where, line);
            return;
        }
        if (FAILED(failure))
            return;
        try {
            function(stream);
        } catch (const std::bad_alloc &) {
            error(E_OUTOFMEMORY, where, line);
        } catch (const std::length_error &) {
            error(E_INVALIDARG, where, line);
        }
    }
};

SIZE_T APIENTRY commandListSize(D3D12DDI_HDEVICE,
    const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *);
HRESULT APIENTRY createCommandList(D3D12DDI_HDEVICE,
    const D3D12DDIARG_CREATE_COMMAND_LIST_0040 *, D3D12DDI_HCOMMANDLIST,
    D3D12DDI_HRTCOMMANDLIST);
void APIENTRY destroyCommandList(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDLIST);
void APIENTRY resetCommandList(D3D12DDI_HCOMMANDLIST,
    const D3D12DDIARG_RESETCOMMANDLIST_0040 *);
void APIENTRY closeCommandList(D3D12DDI_HCOMMANDLIST);
void APIENTRY draw(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT, UINT);
void APIENTRY drawIndexed(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT, INT, UINT);
void APIENTRY dispatch(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT);
void APIENTRY executeBundle(D3D12DDI_HCOMMANDLIST,D3D12DDI_HCOMMANDLIST);
void APIENTRY dispatchMesh(D3D12DDI_HCOMMANDLIST, UINT, UINT, UINT);
void APIENTRY setTopology(D3D12DDI_HCOMMANDLIST, D3D12DDI_PRIMITIVE_TOPOLOGY);
void APIENTRY setIndexBuffer(D3D12DDI_HCOMMANDLIST, const D3D12DDI_INDEX_BUFFER_VIEW *);
void APIENTRY setVertexBuffers(D3D12DDI_HCOMMANDLIST, UINT, UINT, const D3D12DDI_VERTEX_BUFFER_VIEW *);
void APIENTRY setStreamOutputTargets(D3D12DDI_HCOMMANDLIST,UINT,UINT,const D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *);
void APIENTRY setViewports(D3D12DDI_HCOMMANDLIST, UINT, const D3D12DDI_VIEWPORT *);
void APIENTRY setScissors(D3D12DDI_HCOMMANDLIST, UINT, const D3D12DDI_RECT *);
void APIENTRY setBlendFactor(D3D12DDI_HCOMMANDLIST, const FLOAT[4]);
void APIENTRY setStencilRef(D3D12DDI_HCOMMANDLIST, UINT);
void APIENTRY setStencilRefs(D3D12DDI_HCOMMANDLIST, UINT, UINT);
void APIENTRY setDepthBounds(D3D12DDI_HCOMMANDLIST,FLOAT,FLOAT);
void APIENTRY setDepthBias(D3D12DDI_HCOMMANDLIST,FLOAT,FLOAT,FLOAT);
void APIENTRY setViewInstanceMask(D3D12DDI_HCOMMANDLIST,UINT);
void APIENTRY setIndexStripCut(D3D12DDI_HCOMMANDLIST,D3D12DDI_INDEX_BUFFER_STRIP_CUT_VALUE);
void APIENTRY setSamplePositions(D3D12DDI_HCOMMANDLIST,UINT,UINT,D3D12DDI_SAMPLE_POSITION *);
void APIENTRY setRenderTargets(D3D12DDI_HCOMMANDLIST, UINT, const D3D12DDI_CPU_DESCRIPTOR_HANDLE *, BOOL,
                                const D3D12DDI_CPU_DESCRIPTOR_HANDLE *);
void APIENTRY beginRenderPass(D3D12DDI_HCOMMANDLIST, UINT, const D3D12DDIARG_RENDER_PASS_RENDER_TARGET_DESC_0053 *,
    const D3D12DDIARG_RENDER_PASS_DEPTH_STENCIL_DESC_0053 *, D3D12DDIARG_RENDER_PASS_FLAGS_0053);
void APIENTRY endRenderPass(D3D12DDI_HCOMMANDLIST);
void APIENTRY clearUAVUint(D3D12DDI_HCOMMANDLIST, D3D12DDI_GPU_DESCRIPTOR_HANDLE,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE, D3D12DDI_HRESOURCE, const UINT[4], UINT, const D3D12DDI_RECT *);
void APIENTRY clearUAVFloat(D3D12DDI_HCOMMANDLIST, D3D12DDI_GPU_DESCRIPTOR_HANDLE,
    D3D12DDI_CPU_DESCRIPTOR_HANDLE, D3D12DDI_HRESOURCE, const FLOAT[4], UINT, const D3D12DDI_RECT *);
void APIENTRY clearRTV(D3D12DDI_HCOMMANDLIST, D3D12DDI_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT,
                       const D3D12DDI_RECT *);
void APIENTRY clearDSV(D3D12DDI_HCOMMANDLIST, D3D12DDI_CPU_DESCRIPTOR_HANDLE, UINT, FLOAT, UINT8, UINT,
                       const D3D12DDI_RECT *);
void APIENTRY discardResource(D3D12DDI_HCOMMANDLIST, D3D12DDI_HRESOURCE, const D3D12DDIARG_DISCARD_RESOURCE_0003 *);
void APIENTRY setMarker(D3D12DDI_HCOMMANDLIST, UINT64);
void APIENTRY writeBufferImmediate(D3D12DDI_HCOMMANDLIST, UINT,
    const D3D12DDI_WRITEBUFFERIMMEDIATE_PARAMETER_0032 *, const D3D12DDI_WRITEBUFFERIMMEDIATE_MODE_0032 *);
void APIENTRY copyBuffer(D3D12DDI_HCOMMANDLIST, D3D12DDIARG_BUFFER_PLACEMENT,
    D3D12DDIARG_BUFFER_PLACEMENT, UINT64);
void APIENTRY atomicCopyBuffer(D3D12DDI_HCOMMANDLIST,D3D12DDIARG_BUFFER_PLACEMENT,
    D3D12DDIARG_BUFFER_PLACEMENT,UINT64);
void APIENTRY copyTiles(D3D12DDI_HCOMMANDLIST,D3D12DDI_HRESOURCE,const D3D12DDI_TILED_RESOURCE_COORDINATE *,
    const D3D12DDI_TILE_REGION_SIZE *,D3D12DDI_HRESOURCE,UINT64,D3D12DDI_TILE_COPY_FLAGS);
SIZE_T APIENTRY queueSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATECOMMANDQUEUE_0023 *);
HRESULT APIENTRY createQueue(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATECOMMANDQUEUE_0023 *,
    D3D12DDI_HCOMMANDQUEUE, D3D12DDI_HRTCOMMANDQUEUE);
void APIENTRY destroyQueue(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDQUEUE);
void APIENTRY executeLists(D3D12DDI_HCOMMANDQUEUE, UINT, const D3D12DDI_HCOMMANDLIST *);
SIZE_T APIENTRY poolSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *);
HRESULT APIENTRY createPool(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_COMMAND_POOL_0040 *,
    D3D12DDI_HCOMMANDPOOL_0040);
void APIENTRY destroyPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDPOOL_0040);
void APIENTRY resetPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDPOOL_0040);
SIZE_T APIENTRY recorderSize(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *);
HRESULT APIENTRY createRecorder(D3D12DDI_HDEVICE, const D3D12DDIARG_CREATE_COMMAND_RECORDER_0040 *,
    D3D12DDI_HCOMMANDRECORDER_0040);
void APIENTRY destroyRecorder(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040);
void APIENTRY setRecorderPool(D3D12DDI_HDEVICE, D3D12DDI_HCOMMANDRECORDER_0040,
    D3D12DDI_HCOMMANDPOOL_0040);

} // namespace ddi
} // namespace asb
