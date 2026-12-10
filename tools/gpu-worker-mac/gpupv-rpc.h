#pragma once

#include "device-service.h"
#include "queue-bridge.h"
#include "gpu-rpc.h"
#include "viewer-bridge.h"
#include <functional>
#include <mach/mach.h>
#include <dispatch/dispatch.h>

namespace asb {

// GPU-PV envelope adapter. D3D12 translation remains in the new device
// service, which only receives a private request and payload snapshot.
class GpuPvRpc {
public:
    using Notify = std::function<bool(const AsbGpuControlMessage &)>;
    GpuPvRpc(std::shared_ptr<void> pool, std::size_t poolBytes, Notify notify,
        std::shared_ptr<ViewerBridge> viewer, SubmissionQueue::CompletionWake wake,
        mach_port_t heapInbox,std::shared_ptr<AsbGpuBudgetPage> budget);
    ~GpuPvRpc();
    bool initialized() const { return epoch_!=0; }
    bool handle(const AsbGpuControlMessage &message,int memoryFd,
                const std::vector<AsbGpuSystemMemoryRange> &ranges);
    bool reapExitedProcesses();
    bool pollQueues();
    bool hasPendingQueues() const { return !pendingPipelines_.empty() || !retiredDevices_.empty() || (queueBridge_ && queueBridge_->pending()); }

private:
    struct Client {
        std::uint64_t processKey;
        std::uint32_t processId;
        std::unique_ptr<DeviceService> device;
    };
    struct PreparedExternalHeap {
        std::uint64_t client, device;
        std::shared_ptr<void> pin;
        std::shared_ptr<ExternalHeapBacking> backing;
    };
    struct SystemHeap {
        AsbStandardSurface surface{};
        std::uint64_t processKey=0,client=0,object=0;
        std::shared_ptr<void> prepared;
        std::weak_ptr<void> imported,pin;
        bool released=false;
    };
    std::byte *pool_;
    std::shared_ptr<void> poolOwner_;
    std::size_t poolBytes_;
    std::uint32_t slots_ = 0, processOffset_ = 0, dataOffset_ = 0;
    std::shared_ptr<AsbGpuBudgetPage> budget_;
    std::unordered_map<std::uint64_t,std::weak_ptr<NativeMemoryAccount>> memoryAccounts_;
    std::uint64_t epoch_ = 0;
    bool backingAccounting_ = false;
    bool exactRpcProcess_ = false;
    bool nativeAllocation_ = false;
    bool sharedBudget_ = false;
    Notify notify_;
    std::shared_ptr<ViewerBridge> viewer_;
    std::unique_ptr<QueueBridge> queueBridge_;
    std::unordered_map<std::uint64_t, Client> clients_;
    mach_port_t heapInbox_;
    std::vector<Client> retiredDevices_;
    std::unordered_map<std::uint64_t, PreparedExternalHeap> preparedExternalHeaps_;
    std::unordered_map<std::uint64_t,SystemHeap> systemHeaps_;
    struct SharedHeap {
        std::uint64_t owner,bytes;
        std::shared_ptr<NativeSharedHeap> backing;
        bool published=false;
    };
    std::unordered_map<std::uint64_t,SharedHeap> sharedHeaps_;
    struct PendingPipeline;
    std::map<std::pair<std::uint64_t,std::uint64_t>,std::unique_ptr<PendingPipeline>> pendingPipelines_;
    SubmissionQueue::CompletionWake pipelineWake_;
    dispatch_queue_t pipelineQueue_=nullptr;
    bool pollPipelineCompilations();
    bool completeRpc(const AsbGpuControlMessage &message,std::uint32_t opcode,std::byte *address,const DeviceReply &reply,
        std::uint64_t nativeObject=0,std::uint64_t nativeBytes=0);
    bool prepareExternalHeap(const AsbGpuControlMessage &message);
    bool closeSurface(const AsbGpuControlMessage &message);
    bool handleNativeShare(const AsbGpuControlMessage &message);
    bool prepareSystemHeap(const AsbGpuControlMessage &,int,const std::vector<AsbGpuSystemMemoryRange> &);
    DeviceReply openSystemHeap(std::uint64_t,Client &,const DeviceRequest &,const AsbStandardSurface &);
    DeviceReply openExternalHeap(std::uint64_t client, DeviceService &device,
        const DeviceRequest &request, const std::vector<std::byte> &input);
    void retireClient(std::uint64_t client, Client &state);
    void discardPreparedExternalHeaps(std::uint64_t client);
    bool handleBlit(const AsbGpuControlMessage &message);
    std::shared_ptr<NativeMemoryAccount> memoryAccount(std::uint64_t processKey);
    void pruneMemoryAccounts();
    bool handleMemoryQuery(const AsbGpuControlMessage &message);
    bool handleClockQuery(const AsbGpuControlMessage &message);
};

} // namespace asb
