#pragma once
#include "platform.h"
#include <atomic>
#include <vector>
#include "backend-wire.h"
#include "standard-surface.h"
#include "gpu-control.h"

struct AsbD3DPoolArena;
struct AsbD3DSharedBuffer {
    uint32_t resource = 0, allocation = 0;
    void *cpu = nullptr;
    void *rpcStorage = nullptr;
    AsbStandardSurface surface = {};
    AsbD3DPoolArena *arena = nullptr;
    uint32_t arenaOffset = 0, arenaBytes = 0;
    uint64_t logicalBytes = 0, alignedParent = 0;
    uint32_t dataOffset = 0;
};
struct AsbD3DPoolClient;

/* A connection belongs to one UMD adapter instance. Host objects are scoped
 * to its random client ID; a host restart invalidates the connection. */
class AsbD3DBackend
{
  public:
    AsbD3DBackend() = default;
    ~AsbD3DBackend();
    AsbD3DBackend(const AsbD3DBackend &) = delete;
    AsbD3DBackend &operator=(const AsbD3DBackend &) = delete;
    HRESULT open();
    bool usesHdv() const { return hdv_; }
    bool hdvWriteWatch() const { return hdvWriteWatch_; }
    bool hdvExistingHeap() const { return hdvExistingHeap_; }
    uint64_t epoch() const
    {
        return epoch_;
    }
    HRESULT call(uint32_t op, const uint64_t (&args)[8], const void *input, uint32_t inputBytes,
                 AsbD3DReply *reply, void *output = nullptr, uint32_t outputCapacity = 0);
    HRESULT publish_clock_anchor();
#if defined(_WIN32)
    HRESULT sample_clock(std::uint64_t &frequency, std::uint64_t &ticks);
#endif

    HRESULT connection_status() const;
    bool queue_binding(uint64_t queue, AsbGpuQueueBinding &binding) const
    {
        if (!rpcTransport_ || !epoch_ || !client_ || !queue)
            return false;
        binding = {ASB_GPU_QUEUE_BINDING_MAGIC,   epoch_, client_, queue,
                   ASB_GPU_QUEUE_BINDING_VERSION, 0};
        return true;
    }
    HRESULT create_shared_allocation(uint64_t device, uint64_t bytes, uint64_t type,
                                     AsbD3DSharedBuffer *allocation, AsbD3DReply *reply,
                                     bool alignedWriteBack, bool alignmentAnchor,
                                     bool externalHeap = false, bool writeCombine = false, void *pages = nullptr,
                                     bool existing = false);
    HRESULT bind_existing_heap(AsbD3DSharedBuffer &allocation);
    HRESULT import_shared_aligned(uint64_t device, AsbD3DSharedBuffer *allocation, AsbD3DReply *reply);
    HRESULT free_shared_buffer(AsbD3DSharedBuffer *allocation, bool retired = false, uint64_t *releasedArenaBytes = nullptr);
    HRESULT trim_shared_buffer_arenas(uint64_t &releasedArenaBytes);
    HRESULT reserve_surface(AsbStandardSurface *surface);
    HRESULT cancel_surface(const AsbStandardSurface &surface);
    HRESULT import_native_heap(const AsbStandardSurface &surface,std::uint64_t &heap);

  private:
    HRESULT call_impl(uint32_t op, const uint64_t (&args)[8], const void *input,
                      uint32_t inputBytes, AsbD3DReply *reply, void *output, uint32_t capacity);
    HRESULT rpc(uint32_t op, const uint64_t (&args)[8], const void *input, uint32_t inputBytes,
                AsbD3DReply *reply, void *output = nullptr, uint32_t capacity = 0);
#if defined(_M_X64) && !defined(_M_ARM64EC)
    friend struct AsbD3DPoolClient;
    static void start_display(LUID adapter, uint64_t client);
    static thread_local uint64_t *displaySurface;
#endif
    void close();
    void device_loss(HRESULT status);
    HRESULT retire_lost_client();
    HRESULT pool_client(AsbD3DPoolClient **client);
    HRESULT bind_rpc_channel(uint64_t *epoch, uint32_t *features);
    HRESULT rpc_channel(uint32_t op, const uint64_t (&args)[8], const void *input,
                        uint32_t inputBytes, AsbD3DReply *reply, void *output, uint32_t capacity);
    bool rpcTransport_ = false;
    bool hdv_ = false;
    bool hdvWriteWatch_ = false;
    bool hdvExistingHeap_ = false;
    std::atomic<uint64_t> rpcBoundClient_{0};
    SRWLOCK rpcInfoLock_ = SRWLOCK_INIT;
    uint64_t epoch_ = 0, client_ = 0;
    std::atomic<bool> poisoned_{false};
    std::atomic<bool> clientRetired_{false}, cleanupInProgress_{false};
    SRWLOCK poolInitLock_ = SRWLOCK_INIT;
    std::atomic<AsbD3DPoolClient *> pool_{nullptr};
};
