#include "native-diagnostics.h"
#include "gpupv-rpc.h"
#include "gpu-clock.h"
#include "backend-wire.h"
#include "metal-bridge-protocol.h"
#include "texture-resources.h"
#include "asb-mach-rendezvous.h"

#include <algorithm>
#include <atomic>
#include <utility>
#include <cstring>
#include <cstdlib>
#include <new>
#include <cstdio>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace asb {
namespace {
constexpr std::uint32_t invalidArgument = 0x80070057;
constexpr std::uint32_t outOfMemory = 0x8007000e;
constexpr std::uint32_t notImplemented = 0x80004001;

bool readHeader(const std::byte *pool, std::size_t bytes, AsbSurfacePoolHeader &header,
                std::uint32_t *dataOffset = nullptr)
{
    if (!pool || bytes < sizeof(header))
        return false;
    asb_gpu_read(&header, pool, sizeof(header));
    asb_gpu_barrier();
    return header.magic == ASB_SURFACE_POOL_MAGIC && header.epoch &&
           header.bytes == bytes && header.version == ASB_STANDARD_SURFACE_VERSION &&
           header.process_magic == ASB_PROCESS_POOL_MAGIC &&
           asb_surface_pool_header_layout(&header, dataOffset) &&
           (header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_LEASES);
}

std::uint64_t processIdentity(const std::byte *pool, std::uint32_t processOffset,
                              std::uint32_t pid, std::uint64_t exact = 0)
{
    if (!pool || !pid || !processOffset)
        return 0;
    std::uint64_t newest = 0;
    for (unsigned i = 0; i < ASB_PROCESS_POOL_SLOTS; ++i) {
        auto *entry = reinterpret_cast<const AsbGpuProcessSlot *>(
            pool + processOffset + i * sizeof(AsbGpuProcessSlot));
        const auto key = __atomic_load_n(&entry->key, __ATOMIC_ACQUIRE);
        if (!key || (exact && key != exact))
            continue;
        AsbGpuProcessSlot slot{};
        asb_gpu_read(&slot, entry, sizeof(slot));
        if (slot.key == key && slot.process_id == pid &&
            __atomic_load_n(&entry->key, __ATOMIC_ACQUIRE) == key)
            newest = std::max(newest, key);
    }
    return newest;
}

bool textureSurfaceKind(std::uint32_t kind)
{
    return kind == 1 || kind == 2 || kind == ASB_SURFACE_KIND_STAGING;
}

// Existing GPU-PV allocation-lease contract. A native reader holds a pin
// until the RPC frame has been completed or rejected.
class PoolPin {
public:
    PoolPin(std::shared_ptr<void> owner, const GpuPvRpc::Notify &notify, std::uint64_t epoch)
        : owner_(std::move(owner)), notify_(notify), epoch_(epoch) {}
    PoolPin(PoolPin &&other) noexcept
        :owner_(std::move(other.owner_)),entry_(std::exchange(other.entry_,nullptr)),surface_(other.surface_),
         notify_(std::move(other.notify_)),epoch_(other.epoch_),dataOffset_(other.dataOffset_){}
    PoolPin(const PoolPin &) = delete;
    PoolPin &operator=(const PoolPin &) = delete;
    ~PoolPin()
    {
        if (!entry_)
            return;
        auto prior = __atomic_fetch_sub(&entry_->native_lease, 1, __ATOMIC_ACQ_REL);
        if ((prior >> 32) != surface_.resource_key || !(prior & ASB_SURFACE_LEASE_COUNT))
            asb_gpu_abort();
        if ((surface_.flags&ASB_SURFACE_SYSTEM_MEMORY) &&
            (prior & ASB_SURFACE_LEASE_COUNT)==1) {
            AsbGpuControlMessage message{ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION,
                ASB_GPU_CONTROL_SYSTEM_HEAP_RELEASED, epoch_, std::uint64_t(surface_.slot) + 1,
                surface_.resource_key, 0, 0, surface_.epoch, 0};
            notify_(message);
        }
        if ((prior & (ASB_SURFACE_LEASE_CLOSED | ASB_SURFACE_LEASE_COUNT)) ==
            (ASB_SURFACE_LEASE_CLOSED | 1)) {
            AsbGpuControlMessage message{ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION,
                ASB_GPU_CONTROL_SURFACE_RETIRED, epoch_, std::uint64_t(surface_.slot) + 1,
                surface_.resource_key, 0, 0, surface_.epoch, 0};
            notify_(message);
        }
    }

    bool live() const noexcept
    {
        if(!entry_)return false;
        const auto lease=__atomic_load_n(&entry_->native_lease,__ATOMIC_ACQUIRE);
        return (lease>>32)==surface_.resource_key&&!(lease&ASB_SURFACE_LEASE_CLOSED)&&(lease&ASB_SURFACE_LEASE_COUNT);
    }

    std::byte *acquireFrame(std::size_t bytes, const AsbGpuControlMessage &message)
    {
        const auto key = static_cast<std::uint32_t>(message.object >> 32);
        const auto slot = static_cast<std::uint32_t>(message.object);
        const auto offset = message.value >> 32;
        const auto length = static_cast<std::uint32_t>(message.value);
        auto *base = acquire(bytes, key, slot);
        if (!base)
            return nullptr;
        if (message.type == ASB_GPU_CONTROL_BLIT) {
            if (offset || length > surface_.bytes) return nullptr;
        } else if (!asb_gpu_rpc_range_valid(surface_.bytes, offset, length)) {
            return nullptr;
        }
        return base + offset;
    }

    std::byte *acquireSurface(std::size_t bytes, const AsbStandardSurface &expected, bool allowStaging = false)
    {
        if (!expected.resource_key || expected.resource_key > UINT32_MAX || expected.epoch != epoch_ ||
            (!allowStaging && expected.kind == ASB_SURFACE_KIND_STAGING))
            return nullptr;
        const bool texture = textureSurfaceKind(expected.kind);
        auto *base = acquire(bytes, static_cast<std::uint32_t>(expected.resource_key), expected.slot, texture);
        if (!base || std::memcmp(&expected, &surface_, sizeof(expected)))
            return nullptr;
        return base;
    }

    bool acquireSystem(std::size_t bytes,std::uint32_t key,std::uint32_t slot,std::uint64_t length,
                       AsbStandardSurface &surface)
    {
        if(!pin(bytes,key,slot))return false;
        AsbSurfacePoolEntry snapshot{};
        asb_gpu_read(&snapshot,entry_,sizeof(snapshot));
        asb_gpu_barrier();
        const auto &value=snapshot.surface;
        if(!live()||value.magic!=ASB_STANDARD_SURFACE_MAGIC||value.version!=ASB_STANDARD_SURFACE_VERSION||
            value.kind!=ASB_SURFACE_KIND_BUFFER||value.flags!=(ASB_SURFACE_SYSTEM_MEMORY|ASB_SURFACE_EXISTING_SYSMEM|ASB_SURFACE_WRITE_WATCH)||
            value.width||value.height||value.format||value.row_pitch||value.resource_key!=key||value.slot!=slot||
            value.epoch!=epoch_||snapshot.offset||value.bytes!=length||!length||(length&65535))return false;
        surface_=surface=value;
        return true;
    }

    bool acquireExternal(std::size_t bytes, std::uint32_t key, std::uint32_t slot, std::uint64_t length)
    {
        AsbSurfacePoolEntry snapshot{};
        if (!pin(bytes, key, slot) || !externalSnapshot(snapshot, length, ASB_SURFACE_RESERVED))
            return false;
        surface_ = snapshot.surface;
        return true;
    }

    bool publishedExternal(const AsbStandardSurface &expected) const
    {
        AsbSurfacePoolEntry snapshot{};
        return externalSnapshot(snapshot, surface_.bytes, 0) &&
            !std::memcmp(&expected, &snapshot.surface, sizeof(expected));
    }

private:
    bool pin(std::size_t bytes, std::uint32_t key, std::uint32_t slot)
    {
        auto *pool = static_cast<std::byte *>(owner_.get());
        AsbSurfacePoolHeader header{};
        if (!readHeader(pool, bytes, header, &dataOffset_) || header.epoch != epoch_ ||
            !key || slot >= header.slots || entry_)
            return false;
        auto *entry = reinterpret_cast<AsbSurfacePoolEntry *>(
            pool + sizeof(header) + slot * sizeof(AsbSurfacePoolEntry));
        std::uint64_t lease = __atomic_load_n(&entry->native_lease, __ATOMIC_ACQUIRE);
        for (;;) {
            if ((lease >> 32) != key || (lease & ASB_SURFACE_LEASE_CLOSED) ||
                (lease & ASB_SURFACE_LEASE_COUNT) == ASB_SURFACE_LEASE_COUNT)
                return false;
            if (__atomic_compare_exchange_n(&entry->native_lease, &lease, lease + 1, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
        }
        entry_ = entry;
        surface_.resource_key = key;
        surface_.slot = slot;
        surface_.epoch = epoch_;
        return true;
    }

    bool externalSnapshot(AsbSurfacePoolEntry &snapshot, std::uint64_t length, std::uint32_t flags) const
    {
        if (!entry_ || !length || (length & (SparsePageBytes - 1)))
            return false;
        asb_gpu_read(&snapshot, entry_, sizeof(snapshot));
        asb_gpu_barrier();
        const auto lease = __atomic_load_n(&entry_->native_lease, __ATOMIC_ACQUIRE);
        const auto &surface = snapshot.surface;
        return (lease >> 32) == surface_.resource_key && !(lease & ASB_SURFACE_LEASE_CLOSED) &&
            (lease & ASB_SURFACE_LEASE_COUNT) &&
            surface.magic == ASB_STANDARD_SURFACE_MAGIC && surface.version == ASB_STANDARD_SURFACE_VERSION &&
            surface.kind == ASB_SURFACE_KIND_BUFFER &&
            (surface.flags & ~ASB_SURFACE_CPU_WRITE_COMBINE) == (ASB_SURFACE_EXTERNAL_HEAP | flags) &&
            !surface.width && !surface.height && !surface.format && !surface.row_pitch &&
            surface.resource_key == surface_.resource_key && surface.slot == surface_.slot &&
            surface.epoch == epoch_ && !snapshot.offset && surface.bytes == length;
    }

    std::byte *acquire(std::size_t bytes, std::uint32_t key, std::uint32_t slot, bool texture = false)
    {
        if (!pin(bytes, key, slot))
            return nullptr;
        AsbSurfacePoolEntry snapshot{};
        asb_gpu_read(&snapshot, entry_, sizeof(snapshot));
        asb_gpu_barrier();
        const auto &surface = snapshot.surface;
        const auto texel = asb_surface_format_bytes(surface.format);
        const bool staging = surface.kind == ASB_SURFACE_KIND_STAGING;
        const bool validKind = texture
            ? (textureSurfaceKind(surface.kind) && texel && surface.width && surface.height &&
               surface.row_pitch >= std::uint64_t(surface.width) * texel && !(surface.row_pitch & 255) &&
               std::uint64_t(surface.row_pitch) * surface.height <= surface.bytes &&
               (staging ? surface.format == 88 && !surface.flags :
                   !(surface.flags & ~(ASB_SURFACE_EXISTING_SYSMEM | ASB_SURFACE_SIMULTANEOUS_ACCESS))))
            : (surface.kind == ASB_SURFACE_KIND_BUFFER && !(surface.flags & ~ASB_SURFACE_CPU_WRITE_COMBINE) && !surface.width && !surface.height &&
               !surface.format && !surface.row_pitch);
        if (surface.magic != ASB_STANDARD_SURFACE_MAGIC ||
            surface.version != ASB_STANDARD_SURFACE_VERSION ||
            !validKind || surface.resource_key != key ||
            surface.slot != slot || surface.epoch != epoch_ ||
            !surface.bytes || (surface.bytes % (texture && (surface.kind == 2 || staging) ? 4096 : 65536)) ||
            surface.bytes > (texture ? ASB_STANDARD_SURFACE_MAX_BYTES : bytes - dataOffset_) ||
            snapshot.offset < dataOffset_ || (snapshot.offset % 65536) ||
            snapshot.offset > bytes || ((surface.bytes + 65535) & ~UINT64_C(65535)) > bytes - snapshot.offset)
            return nullptr;
        surface_ = surface;
        return static_cast<std::byte *>(owner_.get()) + snapshot.offset;
    }

    std::shared_ptr<void> owner_;
    AsbSurfacePoolEntry *entry_ = nullptr;
    AsbStandardSurface surface_{};
    GpuPvRpc::Notify notify_;
    std::uint64_t epoch_;
    std::uint32_t dataOffset_ = 0;
};
}

struct GpuPvRpc::PendingPipeline {
    struct Completion {
        std::atomic<bool> ready{false},cancelled{false};
        DeviceService::PipelineResult result;
    };
    AsbGpuControlMessage message{};
    AsbGpuRpcFrame frame{};
    std::uint64_t processKey=0;
    std::uint32_t opcode=0;
    std::byte *address=nullptr;
    std::shared_ptr<PoolPin> pin;
    std::shared_ptr<Completion> completion=std::make_shared<Completion>();
};

GpuPvRpc::GpuPvRpc(std::shared_ptr<void> pool, std::size_t poolBytes, Notify notify,
    std::shared_ptr<ViewerBridge> viewer, SubmissionQueue::CompletionWake wake, mach_port_t heapInbox,
    std::shared_ptr<AsbGpuBudgetPage> budget)
    : pool_(static_cast<std::byte *>(pool.get())), poolOwner_(std::move(pool)),
      poolBytes_(poolBytes), budget_(std::move(budget)), notify_(std::move(notify)), viewer_(std::move(viewer)), heapInbox_(heapInbox),pipelineWake_(wake)
{
    AsbSurfacePoolHeader header{};
    if (readHeader(pool_, poolBytes_, header, &dataOffset_)) {
        epoch_ = header.epoch;
        slots_ = header.slots;
        processOffset_ = header.process_offset;
        backingAccounting_ = (header.features & ASB_SURFACE_POOL_FEATURE_BACKING_ACCOUNTING) != 0;
        exactRpcProcess_ = (header.features & ASB_SURFACE_POOL_FEATURE_EXACT_RPC_PROCESS) != 0;
        nativeAllocation_ = (header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION) != 0;
        sharedBudget_ = budget_ && (header.features & ASB_SURFACE_POOL_FEATURE_SHARED_BUDGET);
        pipelineQueue_=dispatch_queue_create("AppSandbox.PSOCompilationQueue",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT,QOS_CLASS_USER_INITIATED,0));
        queueBridge_ = std::make_unique<QueueBridge>(epoch_, notify_,std::move(wake));
        if(viewer_)viewer_->setProcessIdentity([owner=poolOwner_,bytes=poolBytes_,epoch=epoch_](std::uint32_t pid){
            const auto *pool=static_cast<const std::byte *>(owner.get());AsbSurfacePoolHeader live{};
            return readHeader(pool,bytes,live)&&live.epoch==epoch?processIdentity(pool,live.process_offset,pid):UINT64_C(0);
        });
    }
}

GpuPvRpc::~GpuPvRpc()
{
    for(const auto &entry:pendingPipelines_)entry.second->completion->cancelled.store(true,std::memory_order_release);
    if(queueBridge_)queueBridge_->drain();
    if(pipelineQueue_)dispatch_release(pipelineQueue_);
}

bool GpuPvRpc::pollPipelineCompilations()
{
    for(auto it=pendingPipelines_.begin();it!=pendingPipelines_.end();){
        auto &pending=*it->second;
        if(!pending.completion->ready.load(std::memory_order_acquire)){++it;continue;}
        const auto message=pending.message;
        AsbSurfacePoolHeader header{};
        if(!readHeader(pool_,poolBytes_,header)||header.epoch!=epoch_)return false;
        if(processIdentity(pool_, processOffset_,message.status,message.reserved)==pending.processKey){
            AsbGpuRpcFrame live{};
            asb_gpu_read(&live,pending.address,sizeof(live));
            if(!pending.pin->live()||std::memcmp(&live,&pending.frame,offsetof(AsbGpuRpcFrame,reply))||
                std::memcmp(live.padding,pending.frame.padding,sizeof(live.padding))){
                auto receipt=message;
                receipt.type=ASB_GPU_CONTROL_COMPLETE;receipt.object=0;
                receipt.value=ASB_GPU_RPC_NOT_ACCEPTED;receipt.status=invalidArgument;receipt.reserved=0;
                if(!notify_(receipt))return false;
            }else{
                DeviceReply reply{};
                const auto client=clients_.find(message.client);
                if(client==clients_.end()||client->second.processKey!=pending.processKey||
                    client->second.processId!=message.status||queueBridge_->clientFailed(message.client))
                    reply.status=ASB_GPU_CONTROL_DEVICE_REMOVED;
                else
                    reply=client->second.device->publishPipeline(std::move(pending.completion->result));
                if(!completeRpc(message,pending.opcode,pending.address,reply))return false;
            }
        }
        it=pendingPipelines_.erase(it);
    }
    return true;
}

bool GpuPvRpc::pollQueues()
{
    if (!queueBridge_ || !queueBridge_->poll() || !pollPipelineCompilations())
        return false;
    if (budget_ || MACH_PORT_VALID(heapInbox_)) {
        for (const auto &entry : clients_)
            entry.second.device->collectBackingRetirements();
    }
    retiredDevices_.erase(std::remove_if(retiredDevices_.begin(), retiredDevices_.end(),
        [](const auto &client) { return client.device->drainBackingWork(); }), retiredDevices_.end());
    for(auto it=systemHeaps_.begin();it!=systemHeaps_.end();){
        if(!it->second.prepared&&it->second.imported.expired())it=systemHeaps_.erase(it);
        else ++it;
    }
    return true;
}

void GpuPvRpc::retireClient(std::uint64_t client, Client &state)
{
    for(auto it=pendingPipelines_.lower_bound({client,0});it!=pendingPipelines_.end()&&it->first.first==client;++it)
        it->second->completion->cancelled.store(true,std::memory_order_release);
    if (!state.device->drainBackingWork())
        retiredDevices_.push_back(std::move(state));
    discardPreparedExternalHeaps(client);
    queueBridge_->retireClient(client);
}

void GpuPvRpc::discardPreparedExternalHeaps(std::uint64_t client)
{
    for (auto it = preparedExternalHeaps_.begin(); it != preparedExternalHeaps_.end();) {
        if (it->second.client == client)
            it = preparedExternalHeaps_.erase(it);
        else
            ++it;
    }
}

bool GpuPvRpc::prepareExternalHeap(const AsbGpuControlMessage &message)
{
    auto reply = message;
    reply.type = ASB_GPU_CONTROL_EXTERNAL_HEAP_RESULT;
    reply.status = invalidArgument;
    const auto found = clients_.find(message.client);
    if (!MACH_PORT_VALID(heapInbox_))
        reply.status = notImplemented;
    else if (found != clients_.end() && !message.status && message.object &&
        processIdentity(pool_, processOffset_, found->second.processId, exactRpcProcess_ ? found->second.processKey : 0) == found->second.processKey &&
        !preparedExternalHeaps_.count(message.sequence)) {
        AsbSurfacePoolHeader header{};
        if (!readHeader(pool_, poolBytes_, header) || header.epoch != epoch_ ||
            !(header.features & ASB_SURFACE_POOL_FEATURE_EXTERNAL_HEAP))
            reply.status = notImplemented;
        else if (queueBridge_->clientFailed(message.client))
            reply.status = ASB_GPU_CONTROL_DEVICE_REMOVED;
        else {
            mach_port_t memory = MACH_PORT_NULL;
            try {
                const auto key = static_cast<std::uint32_t>(message.sequence >> 32);
                const auto slot = static_cast<std::uint32_t>(message.sequence);
                auto lease = std::make_shared<PoolPin>(poolOwner_, notify_, epoch_);
                if (lease->acquireExternal(poolBytes_, key, slot, message.value)) {
                    PreparedExternalHeap prepared{message.client, message.object, lease, {}};
                    reply.status = found->second.device->prepareExternalHeap(message.object, message.value,
                        std::move(lease), prepared.backing, memory);
                    if (!reply.status) {
                        auto pending = preparedExternalHeaps_.emplace(message.sequence, std::move(prepared)).first;
                        AsbGpuMachExternalHeapMessage offer{};
                        offer.port.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
                        offer.port.header.msgh_size = sizeof(offer);
                        offer.port.header.msgh_remote_port = heapInbox_;
                        offer.port.header.msgh_id = ASB_GPU_MACH_EXTERNAL_HEAP;
                        offer.port.body.msgh_descriptor_count = 1;
                        offer.port.port.name = memory;
                        offer.port.port.disposition = MACH_MSG_TYPE_MOVE_SEND;
                        offer.port.port.type = MACH_MSG_PORT_DESCRIPTOR;
                        offer.epoch = epoch_;
                        offer.client = message.client;
                        offer.sequence = message.sequence;
                        offer.bytes = message.value;
                        const auto status = mach_msg(&offer.port.header,
                            MACH_SEND_MSG | MACH_SEND_TIMEOUT | MACH_SEND_INTERRUPT,
                            sizeof(offer), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
                        memory = MACH_PORT_NULL;
                        if (status != MACH_MSG_SUCCESS) {
                            mach_msg_destroy(&offer.port.header);
                            reply.status = status == MACH_SEND_INVALID_DEST ? notImplemented : outOfMemory;
                            preparedExternalHeaps_.erase(pending);
                        }
                    }
                }
            } catch (const std::bad_alloc &) {
                reply.status = outOfMemory;
            }
            if (MACH_PORT_VALID(memory))
                mach_port_deallocate(mach_task_self(), memory);
        }
    }
    const bool sent = notify_(reply);
    if (!sent && !reply.status)
        preparedExternalHeaps_.erase(message.sequence);
    return sent;
}

bool GpuPvRpc::handleNativeShare(const AsbGpuControlMessage &message)
{
    if(!nativeAllocation_||message.status||message.reserved||!message.object)return false;
    const auto client=clients_.find(message.client);
    if(message.type==ASB_GPU_CONTROL_NATIVE_SHARE_PUBLISHED){
        if(!message.client||message.sequence||!message.value)return false;
        const auto found=sharedHeaps_.find(message.object);
        if(found==sharedHeaps_.end()||found->second.owner!=message.client||
            found->second.bytes!=message.value||found->second.published)return false;
        found->second.published=true;
        if(client!=clients_.end())client->second.device->markNativeHeapShared(message.object);
        return true;
    }
    if(message.type==ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED){
        if(!message.client||message.sequence||message.value)return false;
        const auto found=sharedHeaps_.find(message.object);
        if(found!=sharedHeaps_.end()){
            if(found->second.owner!=message.client)return false;
            sharedHeaps_.erase(found);
        }
        return true;
    }
    if(message.type==ASB_GPU_CONTROL_NATIVE_SHARE_DROP_VIEW){
        if(!message.client||message.sequence||message.value)return false;
        if(client!=clients_.end()){
            DeviceRequest request{};
            request.opcode=static_cast<std::uint32_t>(DeviceOperation::ReleaseObject);
            request.args[0]=message.object;
            client->second.device->dispatch(request,{});
        }
        return true;
    }
    if(message.type!=ASB_GPU_CONTROL_NATIVE_SHARE_OPEN||!message.client||!message.sequence||message.value)return false;
    const auto found=sharedHeaps_.find(message.object);
    AsbGpuControlMessage result=message;
    result.type=ASB_GPU_CONTROL_NATIVE_SHARE_RESULT;
    result.object=0;
    result.status=invalidArgument;
    if(client!=clients_.end()&&found!=sharedHeaps_.end()&&found->second.published){
        try{
            const auto reply=client->second.device->importNativeHeap(found->second.backing);
            result.status=reply.status;
            if(!reply.status)result.object=reply.values[0];
        }catch(const std::bad_alloc &){result.status=outOfMemory;}
    }
    return notify_(result);
}

bool GpuPvRpc::closeSurface(const AsbGpuControlMessage &message)
{
    if (message.client == 0 || message.client > slots_ ||
        message.object != epoch_ || !message.sequence || message.sequence > UINT32_MAX ||
        message.status || message.value)
        return true;
    const auto sequence = (message.sequence << 32) | (message.client - 1);
    preparedExternalHeaps_.erase(sequence);
    const auto system=systemHeaps_.find(sequence);
    if(system!=systemHeaps_.end()){
        const auto owner=system->second.client;
        const bool active=owner&&!system->second.released&&!system->second.imported.expired();
        systemHeaps_.erase(system);
        if(active){
            const auto client=clients_.find(owner);
            if(client!=clients_.end()){
                try{retireClient(client->first,client->second);clients_.erase(client);}
                catch(const std::bad_alloc &){return false;}
            }
        }
    }
    return true;
}

bool GpuPvRpc::prepareSystemHeap(const AsbGpuControlMessage &message,int fd,
                                const std::vector<AsbGpuSystemMemoryRange> &ranges)
{
    if(fd<0||!message.client||message.client>slots_||!message.sequence||
        message.sequence>UINT32_MAX||!message.status||!message.object||
        message.value!=ranges.size()||message.object>SIZE_MAX)return false;
    const auto slot=static_cast<std::uint32_t>(message.client-1);
    const auto key=static_cast<std::uint32_t>(message.sequence);
    const auto identity=(std::uint64_t(key)<<32)|slot;
    const auto release=[&]{
        AsbGpuControlMessage reply{ASB_GPU_CONTROL_MAGIC,ASB_GPU_CONTROL_VERSION,
            ASB_GPU_CONTROL_SYSTEM_HEAP_RELEASED,epoch_,message.client,message.sequence,0,0,epoch_,0};
        return notify_(reply);
    };
    if(systemHeaps_.count(identity))return false;
    AsbSurfacePoolHeader header{};
    if(!readHeader(pool_,poolBytes_,header)||!(header.features&ASB_SURFACE_POOL_FEATURE_SYSTEM_MEMORY))
        return false;
    struct stat info{};
    const auto length=static_cast<std::size_t>(message.object);
    const auto page=static_cast<std::size_t>(getpagesize());
    if(fstat(fd,&info)||info.st_size<0||!page||
        length%page||length>static_cast<std::uint64_t>(info.st_size)||ranges.empty())return release();
    const auto fileBytes=static_cast<std::uint64_t>(info.st_size);
    std::size_t total=0;
    for(const auto &range:ranges){
        if(!range.bytes||range.bytes%page||range.offset%page||range.offset>fileBytes||
            range.bytes>fileBytes-range.offset||range.bytes>length-total)return release();
        total+=static_cast<std::size_t>(range.bytes);
    }
    if(total!=length)return release();
    try{
        auto pin=std::make_shared<PoolPin>(poolOwner_,notify_,epoch_);
        SystemHeap entry;entry.processKey=message.status;
        if(!pin->acquireSystem(poolBytes_,key,slot,length,entry.surface)){
            pin.reset();return release();
        }
        auto *base=static_cast<std::byte *>(mmap(nullptr,length,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0));
        if(base==MAP_FAILED){pin.reset();return release();}
        entry.pin=pin;
        std::shared_ptr<void> mapping(base,[pin=std::move(pin),length](void *address) mutable {
            munmap(address,length);pin.reset();
        });
        total=0;
        for(const auto &range:ranges){
            auto *destination=base+total;
            if(mmap(destination,static_cast<std::size_t>(range.bytes),PROT_READ|PROT_WRITE,
                MAP_SHARED|MAP_FIXED,fd,static_cast<off_t>(range.offset))!=destination){
                mapping.reset();return release();
            }
            total+=static_cast<std::size_t>(range.bytes);
        }
        entry.prepared=std::move(mapping);
        systemHeaps_.emplace(identity,std::move(entry));
        return true;
    }catch(const std::bad_alloc &){return release();}
}

DeviceReply GpuPvRpc::openSystemHeap(std::uint64_t client,Client &owner,const DeviceRequest &request,
                                    const AsbStandardSurface &surface)
{
    DeviceReply reply{};reply.status=invalidArgument;
    const auto &args=request.args;
    if(!surface.resource_key||surface.resource_key>UINT32_MAX||surface.slot>=slots_||
        surface.epoch!=epoch_||args[1]!=ASB_D3D_BUFFER_CPU_READ_WRITE||args[2]||!args[3]||
        (args[3]&65535)||args[4]||args[5]!=ASB_D3D_SHARED_BUFFER_ALIGNED||args[6]||args[7]||
        args[3]>surface.bytes||surface.bytes-args[3]<65536)return reply;
    const auto key=(surface.resource_key<<32)|surface.slot;
    const auto found=systemHeaps_.find(key);
    if(found==systemHeaps_.end()||!found->second.prepared||found->second.processKey!=owner.processKey||
        std::memcmp(&surface,&found->second.surface,sizeof(surface)))return reply;
    const auto pin=std::static_pointer_cast<PoolPin>(found->second.pin.lock());
    if(!pin||!pin->live())return reply;
    const auto &mapping=found->second.prepared;
    reply=owner.device->importSharedBuffer(args[0],mapping.get(),surface.bytes,args[3],true,mapping);
    if(!reply.status){
        found->second.client=client;found->second.object=reply.values[0];
        found->second.imported=mapping;found->second.prepared.reset();
    }
    return reply;
}

DeviceReply GpuPvRpc::openExternalHeap(std::uint64_t client, DeviceService &device,
    const DeviceRequest &request, const std::vector<std::byte> &input)
{
    DeviceReply reply{};
    reply.status = invalidArgument;
    const auto &args = request.args;
    AsbStandardSurface surface{};
    if (input.size() != sizeof(surface) || args[1] != ASB_D3D_BUFFER_CPU_READ_WRITE ||
        args[2] || !args[3] || args[4] || args[6] || args[7])
        return reply;
    std::memcpy(&surface, input.data(), sizeof(surface));
    if (!surface.resource_key || surface.resource_key > UINT32_MAX ||
        surface.slot >= slots_ || surface.epoch != epoch_ || args[3] != surface.bytes)
        return reply;
    const auto sequence = (surface.resource_key << 32) | surface.slot;
    const auto found = preparedExternalHeaps_.find(sequence);
    if (found == preparedExternalHeaps_.end() || found->second.client != client || found->second.device != args[0] ||
        !std::static_pointer_cast<PoolPin>(found->second.pin)->publishedExternal(surface))
        return reply;
    reply = device.adoptExternalHeap(args[0], found->second.backing);
    if (!reply.status)
        preparedExternalHeaps_.erase(found);
    return reply;
}

bool GpuPvRpc::reapExitedProcesses()
{
    AsbSurfacePoolHeader header{};
    const bool live = readHeader(pool_, poolBytes_, header) && header.epoch == epoch_;
    try {
        for (auto it = clients_.begin(); it != clients_.end();) {
            if (!live || processIdentity(pool_, processOffset_, it->second.processId, exactRpcProcess_ ? it->second.processKey : 0) != it->second.processKey) {
                retireClient(it->first, it->second);
                it = clients_.erase(it);
            } else
                ++it;
        }
    } catch (const std::bad_alloc &) {
        return false;
    }
    pruneMemoryAccounts();
    return true;
}

bool GpuPvRpc::handleBlit(const AsbGpuControlMessage &message)
{
    auto receipt = message;
    receipt.type = ASB_GPU_CONTROL_BLIT_ACCEPTED;
    receipt.object = receipt.value = 0;
    auto reject = [&](std::uint32_t status) { receipt.status = status; return notify_(receipt); };
    if (!message.client || !message.sequence || message.status || message.value < sizeof(AsbGpuBlit) ||
        message.value > sizeof(AsbGpuBlit) + ASB_GPU_BLIT_MAX_RECTS * sizeof(AsbGpuRect))
        return reject(invalidArgument);
    auto queue = queueBridge_->nativeQueue(message.client);
    if (!queue) return reject(ASB_GPU_CONTROL_DEVICE_REMOVED);
    PoolPin packet(poolOwner_, notify_, epoch_);
    auto *memory = packet.acquireFrame(poolBytes_, message);
    if (!memory) return reject(invalidArgument);
    AsbGpuBlit blit{};
    asb_gpu_read(&blit, memory, sizeof(blit));
    asb_gpu_barrier();
    if (blit.reserved || blit.rect_count > ASB_GPU_BLIT_MAX_RECTS ||
        message.value != sizeof(blit) + blit.rect_count * sizeof(AsbGpuRect))
        return reject(invalidArgument);
    auto valid = [](const AsbGpuRect &r, std::uint32_t w, std::uint32_t h) {
        return r.left >= 0 && r.top >= 0 && r.right >= r.left && r.bottom >= r.top &&
            static_cast<std::uint32_t>(r.right) <= w && static_cast<std::uint32_t>(r.bottom) <= h;
    };
    if (!valid(blit.source_rect, blit.source.width, blit.source.height) ||
        !valid(blit.destination_rect, blit.destination.width, blit.destination.height))
        return reject(invalidArgument);
    auto const &s = blit.source_rect;
    auto const &d = blit.destination_rect;
    if (s.right - s.left != d.right - d.left || s.bottom - s.top != d.bottom - d.top)
        return reject(notImplemented);
    try {
        std::vector<AsbGpuRect> rects(blit.rect_count);
        if (!rects.empty()) asb_gpu_read(rects.data(), memory + sizeof(blit), rects.size() * sizeof(AsbGpuRect));
        else rects.push_back(d);
        std::vector<NativeBlitRegion> regions;
        for (const auto &r : rects) {
            if (!valid(r, blit.destination.width, blit.destination.height) || r.left < d.left || r.top < d.top ||
                r.right > d.right || r.bottom > d.bottom) return reject(invalidArgument);
            if (r.left == r.right || r.top == r.bottom) continue;
            regions.push_back({MTLOriginMake(s.left + (r.left - d.left),s.top + (r.top - d.top),0),
                MTLOriginMake(r.left,r.top,0),MTLSizeMake(r.right-r.left,r.bottom-r.top,1)});
        }
        std::vector<NativeWait> waits;
        std::vector<std::shared_ptr<SubmissionQueue>> owners;
        for (const auto &dep : blit.dependencies) {
            if (!dep.queue && !dep.value) continue;
            auto owner = queueBridge_->nativeQueue(dep.queue, dep.value);
            if (!owner || !dep.value) return reject(ASB_GPU_CONTROL_DEVICE_REMOVED);
            waits.push_back({owner->nativeEvent(),dep.value});
            owners.push_back(std::move(owner));
        }
        auto import = [&](const AsbStandardSurface &surface) -> id<MTLTexture> {
            if (!textureSurfaceKind(surface.kind)) return nil;
            auto lease = std::make_shared<PoolPin>(poolOwner_, notify_, epoch_);
            auto *base = lease->acquireSurface(poolBytes_, surface, true);
            if (!base) return nil;
            return newSharedSurfaceTexture(queue->nativeDevice(), base, (surface.bytes + 65535) & ~UINT64_C(65535),
                surface.width, surface.height, surface.format, surface.row_pitch, std::move(lease));
        };
        struct ScopedTexture { id<MTLTexture> value; ~ScopedTexture() { [value release]; } };
        ScopedTexture source{import(blit.source)}, destination{import(blit.destination)};
        if (!source.value || !destination.value) return reject(notImplemented);
        const auto result = queue->submitSurfaceBlit(source.value, destination.value, regions, waits);
        if (result.status != SubmissionStatus::Submitted)
            return reject(result.status == SubmissionStatus::UnsupportedCommand ? notImplemented : ASB_GPU_CONTROL_DEVICE_REMOVED);
        if (!queueBridge_->submitted(message.client, result.completion)) return false;
        receipt.object = result.completion;
        return notify_(receipt);
    } catch (const std::bad_alloc &) { return reject(outOfMemory); }
}

void GpuPvRpc::pruneMemoryAccounts()
{
    for (auto it=memoryAccounts_.begin();it!=memoryAccounts_.end();) {
        if (it->second.expired()) it=memoryAccounts_.erase(it);
        else ++it;
    }
}

std::shared_ptr<NativeMemoryAccount> GpuPvRpc::memoryAccount(std::uint64_t processKey)
{
    if (!budget_) return {};
    if (const auto it=memoryAccounts_.find(processKey);it!=memoryAccounts_.end())
        if (auto account=it->second.lock()) return account;
    pruneMemoryAccounts();
    auto account=std::make_shared<NativeMemoryAccount>(budget_,sharedBudget_);
    memoryAccounts_.emplace(processKey,account);
    return account;
}

bool GpuPvRpc::handleMemoryQuery(const AsbGpuControlMessage &message)
{
    auto receipt = message;
    receipt.type = ASB_GPU_CONTROL_MEMORY_INFO;
    receipt.object = receipt.value = 0;
    const auto processKey = message.object <= UINT32_MAX ? processIdentity(pool_, processOffset_, message.object, exactRpcProcess_ ? message.client : 0) : 0;
    if (!message.client || !message.sequence || message.status || !processKey || message.value > 1 ||
        (backingAccounting_ && processKey != message.client)) {
        receipt.status = invalidArgument;
        return notify_(receipt);
    }
    if (message.value) {
        if(sharedBudget_){
            if(const auto it=memoryAccounts_.find(processKey);it!=memoryAccounts_.end())
                if(const auto account=it->second.lock())receipt.value=account->sharedUsed();
        }
        return notify_(receipt);
    }
    id<MTLDevice> metal = MTLCreateSystemDefaultDevice();
    if (!metal) { receipt.status = ASB_GPU_CONTROL_DEVICE_REMOVED; return notify_(receipt); }
    const auto limit = budget_ ? budget_->capacity : static_cast<std::uint64_t>(poolBytes_ - dataOffset_);
    receipt.object = std::min<std::uint64_t>(metal.recommendedMaxWorkingSetSize, limit);
    [metal release];
    std::uint64_t usage = 0;
    if (budget_) {
        if (const auto it=memoryAccounts_.find(processKey);it!=memoryAccounts_.end())
            if (const auto account=it->second.lock()) usage=account->residentUsed();
    } else {
        try {
            std::unordered_set<const void *> seen;
            const auto limit = backingAccounting_ ? UINT64_MAX : receipt.object;
            const auto account = [&](const Client &client) {
                if (client.processId != message.object || client.processKey != processKey) return;
                const auto bytes = client.device->allocatedBytes(seen, backingAccounting_);
                usage += std::min(bytes, limit - usage);
            };
            for (const auto &entry : clients_) account(entry.second);
            if (backingAccounting_) for (const auto &client : retiredDevices_) account(client);
        } catch (const std::bad_alloc &) {
            receipt.object = 0;
            receipt.status = outOfMemory;
            return notify_(receipt);
        }
    }
    receipt.value = usage;
    std::fprintf(stderr, "GPU-PV memory: pid=%llu budget=%llu usage=%llu\n",
        static_cast<unsigned long long>(message.object), static_cast<unsigned long long>(receipt.object),
        static_cast<unsigned long long>(receipt.value));
    return notify_(receipt);
}

bool GpuPvRpc::handleClockQuery(const AsbGpuControlMessage &message)
{
    auto receipt = message;
    receipt.type = ASB_GPU_CONTROL_CLOCK_SAMPLE;
    auto device = MTLCreateSystemDefaultDevice();
    std::uint64_t frequency = 0, ticks = 0, uptime = 0;
    const bool sampled = sampleNativeClock(device,frequency,ticks,uptime);
    [device release];
    // Native GPU-PV control clock reply. QEMU maps host uptime to the guest
    // QPC using its own clock anchor; do not substitute a host CPU counter.
    receipt.status = sampled ? 0 : 0x887a0004u; // DXGI_ERROR_UNSUPPORTED
    receipt.client = sampled ? frequency : 0;
    receipt.object = sampled ? ticks : 0;
    receipt.value = sampled ? uptime : 0;
    return notify_(receipt);
}

bool GpuPvRpc::handle(const AsbGpuControlMessage &message,int memoryFd,
                      const std::vector<AsbGpuSystemMemoryRange> &ranges)
{
    if (!epoch_ || message.magic != ASB_GPU_CONTROL_MAGIC ||
        message.version != ASB_GPU_CONTROL_VERSION || message.epoch != epoch_ ||
        bool(message.reserved) != (message.type == ASB_GPU_CONTROL_RPC_CALL && exactRpcProcess_))
        return false;
    if (message.type == ASB_GPU_CONTROL_CLIENT_EXIT) {
        if (!message.client || !message.sequence || message.status || message.object || message.value)
            return false;
        const auto found = clients_.find(message.client);
        if (found == clients_.end())
            return true;
        if (found->second.processKey != message.sequence)
            return false;
        try {
            retireClient(found->first, found->second);
            clients_.erase(found);
        } catch (const std::bad_alloc &) {
            return false;
        }
        pruneMemoryAccounts();
        return true;
    }
    if (message.type == ASB_GPU_CONTROL_PREPARE_EXTERNAL_HEAP)
        return prepareExternalHeap(message);
    if (message.type == ASB_GPU_CONTROL_PREPARE_SYSTEM_HEAP)
        return prepareSystemHeap(message,memoryFd,ranges);
    if (message.type == ASB_GPU_CONTROL_SURFACE_CLOSED)
        return closeSurface(message);
    if(message.type==ASB_GPU_CONTROL_NATIVE_SHARE_PUBLISHED||
        message.type==ASB_GPU_CONTROL_NATIVE_SHARE_CLOSED||
        message.type==ASB_GPU_CONTROL_NATIVE_SHARE_OPEN||
        message.type==ASB_GPU_CONTROL_NATIVE_SHARE_DROP_VIEW)
        return handleNativeShare(message);
    if (message.type == ASB_GPU_CONTROL_BLIT)
        return queueBridge_ && handleBlit(message);
    if (message.type == ASB_GPU_CONTROL_QUERY_MEMORY)
        return handleMemoryQuery(message);
    if (message.type == ASB_GPU_CONTROL_QUERY_CLOCK)
        return handleClockQuery(message);
    if (message.type != ASB_GPU_CONTROL_RPC_CALL)
        return queueBridge_ && queueBridge_->handle(message);
    if (!message.client || !message.sequence || !message.status)
        return false;
    auto receipt = message;
    receipt.type = ASB_GPU_CONTROL_COMPLETE;
    receipt.reserved = 0;
    receipt.object = 0;
    receipt.value = 0;
    receipt.status = 0;
    PoolPin pin(poolOwner_, notify_, epoch_);
    auto *address = pin.acquireFrame(poolBytes_, message);
    if (!address) {
        receipt.status = invalidArgument;
        receipt.value = ASB_GPU_RPC_NOT_ACCEPTED;
        return notify_(receipt);
    }
    AsbGpuRpcFrame frame{};
    asb_gpu_read(&frame, address, sizeof(frame));
    const auto bytes = static_cast<std::uint32_t>(message.value);
    if (frame.magic != ASB_GPU_RPC_MAGIC || frame.version != ASB_GPU_RPC_VERSION ||
        frame.epoch != epoch_ || frame.client != message.client ||
        frame.sequence != message.sequence || frame.frame_bytes != bytes ||
        frame.input_bytes > bytes - ASB_GPU_RPC_DATA_OFFSET ||
        frame.output_capacity > bytes - ASB_GPU_RPC_DATA_OFFSET ||
        (frame.completed && frame.completed != frame.sequence) ||
        frame.reserved[0] || frame.reserved[1] ||
        std::any_of(std::begin(frame.padding), std::end(frame.padding),
                    [](std::uint8_t byte) { return byte != 0; })) {
        receipt.status = invalidArgument;
        receipt.value = ASB_GPU_RPC_NOT_ACCEPTED;
        return notify_(receipt);
    }
    DeviceRequest request{};
    std::memcpy(&request, frame.request, sizeof(request));
    if (request.client != message.client || request.epoch != epoch_ ||
        request.sequence != message.sequence || request.dataBytes != frame.input_bytes) {
        receipt.status = invalidArgument;
        receipt.value = ASB_GPU_RPC_NOT_ACCEPTED;
        return notify_(receipt);
    }
    if (frame.completed == frame.sequence)
        return notify_(receipt);
    const auto pipelineKey=std::make_pair(message.client,message.sequence);
    if(const auto pending=pendingPipelines_.find(pipelineKey);pending!=pendingPipelines_.end())
        return !std::memcmp(&pending->second->message,&message,sizeof(message));
    DeviceReply reply{};
    std::uint64_t nativeObject=0,nativeBytes=0;
    std::shared_ptr<PoolPin> retainedPin;
    try {
        auto found = clients_.find(message.client);
        const auto key = processIdentity(pool_, processOffset_, message.status, message.reserved);
        if (!key || (found != clients_.end() &&
            (found->second.processId != message.status || found->second.processKey != key))) {
            reply.status = ASB_GPU_CONTROL_ACCESS_DENIED;
        } else if (request.opcode == ASB_D3D_RELEASE_CLIENT ||
                   request.opcode == static_cast<std::uint32_t>(DeviceOperation::ReleaseClient)) {
            if (request.dataBytes)
                reply.status = invalidArgument;
            else if(found!=clients_.end()){
                retireClient(message.client, found->second);
                clients_.erase(found);
            }
        } else if (queueBridge_->clientFailed(message.client) &&
            request.opcode!=ASB_D3D_RELEASE &&
            request.opcode!=static_cast<std::uint32_t>(DeviceOperation::ReleaseObject) &&
            request.opcode!=static_cast<std::uint32_t>(DeviceOperation::ReleaseMappedBuffer)) {
            // Report the real removed D3D12 device while preserving
            // unrelated clients and the ability to retire its resources.
            reply.status=ASB_GPU_CONTROL_DEVICE_REMOVED;
        } else {
            if (found == clients_.end()) {
                if (request.opcode != static_cast<std::uint32_t>(DeviceOperation::CreateDevice) ||
                    request.args[0] != message.status)
                    reply.status = ASB_GPU_CONTROL_ACCESS_DENIED;
                else if (clients_.size() >= ASB_GPU_RPC_MAX_CLIENTS)
                    reply.status = outOfMemory;
                else
                    found = clients_.emplace(message.client,
                        Client{key, message.status, std::make_unique<DeviceService>(viewer_,message.status,key,memoryAccount(key),exactRpcProcess_)}).first;
            }
            if (!reply.status) {
                std::vector<std::byte> input(frame.input_bytes);
                if (!input.empty())
                    asb_gpu_read(input.data(), address + ASB_GPU_RPC_DATA_OFFSET, input.size());
                if (request.opcode == ASB_D3D_OPEN_SHARED_BUFFER) {
                    // Reuse the GPU-PV allocation import envelope only. The
                    // implementing resource belongs to the new native system.
                    const auto &args = request.args;
                    AsbStandardSurface surface{};
                    if (args[5] == ASB_D3D_SHARED_BUFFER_EXTERNAL_HEAP) {
                        reply = openExternalHeap(message.client, *found->second.device, request, input);
                    } else if (input.size() != sizeof(surface) || args[1] < 2 ||
                        args[1] > ASB_D3D_BUFFER_CPU_READ_WRITE || args[6] || args[7] ||
                        args[5] > ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR ||
                        (args[4] && (args[5] || !args[3] || args[1] != ASB_D3D_BUFFER_CPU_READ_WRITE))) {
                        reply.status = invalidArgument;
                    } else {
                        std::memcpy(&surface, input.data(), sizeof(surface));
                        if(surface.flags&ASB_SURFACE_SYSTEM_MEMORY){
                            reply=openSystemHeap(message.client,found->second,request,surface);
                        }else{
                            const auto length = args[3] ? args[3] : surface.bytes;
                            const bool anchor = args[5] == ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR;
                            const bool aligned = anchor || args[5] == ASB_D3D_SHARED_BUFFER_ALIGNED;
                            if (!length || (length & 65535) || (args[2] & (args[4] ? 16383 : 65535)) ||
                                (!args[3] && args[2]) || args[2] > surface.bytes ||
                                length > surface.bytes - args[2] ||
                                (aligned && (args[1] != ASB_D3D_BUFFER_CPU_READ_WRITE || args[2] ||
                                             !args[3] || surface.bytes - length < 65536))) {
                                reply.status = invalidArgument;
                            } else {
                                auto lease = std::make_shared<PoolPin>(poolOwner_, notify_, epoch_);
                                auto *base = lease->acquireSurface(poolBytes_, surface);
                                if (!base)
                                    reply.status = invalidArgument;
                                else if (args[4])
                                    reply = found->second.device->importSharedBufferSlice(args[0], args[4],
                                        base + args[2], length);
                                else
                                    reply = found->second.device->importSharedBuffer(args[0], base + args[2],
                                        aligned ? surface.bytes : length, length, aligned, std::move(lease), anchor);
                            }
                        }
                    }
                } else if (request.opcode == ASB_D3D_RELEASE) {
                    // The inherited pool allocator retires its alignment
                    // anchor through this transport opcode; no legacy
                    // rendering/resource dispatch is exposed here.
                    if (!input.empty() || request.args[1] || request.args[2] || request.args[3] ||
                        request.args[4] || request.args[5] || request.args[6] || request.args[7])
                        reply.status = invalidArgument;
                    else reply = found->second.device->releaseTransportAnchor(request.args[0]);
                } else if (request.opcode == ASB_D3D_OPEN_PRIMARY_SURFACE) {
                    AsbStandardSurface surface{};
                    if (input.size() != sizeof(surface)) {
                        reply.status = invalidArgument;
                    } else {
                        std::memcpy(&surface, input.data(), sizeof(surface));
                        auto lease = std::make_shared<PoolPin>(poolOwner_, notify_, epoch_);
                        auto *base = (surface.kind == 1 || surface.kind == 2)
                            ? lease->acquireSurface(poolBytes_, surface) : nullptr;
                        if (!base) reply.status = invalidArgument;
                        // QEMU reserves full 64-KiB pool blocks even for a
                        // 4-KiB-aligned system-memory surface description.
                        else reply = found->second.device->importSurface(request.args[0], base,
                            (surface.bytes + 65535) & ~UINT64_C(65535),
                            surface.width, surface.height, surface.format, surface.row_pitch, std::move(lease));
                    }
                } else if (request.opcode == static_cast<std::uint32_t>(DeviceOperation::ImportVideoBuffer)) {
                    const auto &args = request.args;
                    if (!exactRpcProcess_) {
                        reply.status = notImplemented;
                    } else if (!input.empty() || args[3] || args[4] || args[5] || args[6] || args[7]) {
                        reply.status = invalidArgument;
                    } else {
                        reply.status = notImplemented;
                        for (const auto &item : clients_) {
                            const auto &source = item.second;
                            if (item.first == message.client || source.processKey != key ||
                                source.processId != message.status || queueBridge_->clientFailed(item.first)) continue;
                            reply = found->second.device->importVideoBuffer(args[0], args[1], args[2], *source.device);
                            if (reply.status != notImplemented) break;
                        }
                    }
                } else {
                    const auto operation=static_cast<DeviceOperation>(request.opcode);
                    bool deferred=false;
                    DeviceService::DeferPipeline defer;
                    if(pipelineQueue_&&(operation==DeviceOperation::CreateComputePipeline||operation==DeviceOperation::CreateGraphicsPipeline||
                        operation==DeviceOperation::CreateStateObject)){
                        defer=[&](DeviceService::PipelineCompilation work){
                            auto pending=std::make_unique<PendingPipeline>();
                            pending->message=message;pending->frame=frame;pending->opcode=request.opcode;pending->processKey=key;
                            retainedPin=std::make_shared<PoolPin>(std::move(pin));
                            pending->pin=retainedPin;
                            pending->address=address;
                            auto completion=pending->completion;
                            auto compilation=std::make_shared<DeviceService::PipelineCompilation>(std::move(work));
                            auto wake=pipelineWake_;
                            pendingPipelines_.emplace(pipelineKey,std::move(pending));
                            dispatch_async(pipelineQueue_,^{
                                @autoreleasepool {
                                    try {
                                        if(completion->cancelled.load(std::memory_order_acquire))
                                            completion->result.reply.status=ASB_GPU_CONTROL_DEVICE_REMOVED;
                                        else completion->result=(*compilation)();
                                    } catch(const std::bad_alloc &){completion->result.reply.status=outOfMemory;}
                                    completion->ready.store(true,std::memory_order_release);
                                    if(wake)(*wake)();
                                }
                            });
                            deferred=true;
                        };
                    }
                    reply=found->second.device->dispatch(request,std::move(input),defer);
                    if(deferred)return true;
                    if (!reply.status) {
                        if (operation == DeviceOperation::CreateDevice) {
                            AsbSurfacePoolHeader header{};
                            const bool validPool=readHeader(pool_, poolBytes_, header)&&header.epoch==epoch_;
                            if(!validPool||!(header.features&ASB_SURFACE_POOL_FEATURE_ALPHA8_SHARED))
                                reply.values[1]&=~TransportFeatureSharedAlpha8;
                            if (validPool) {
                                if (header.features & ASB_SURFACE_POOL_FEATURE_WRITE_COMBINE)
                                    reply.values[5] |= ExtendedTransportFeatureWriteCombineMapping;
                                if (header.features & ASB_SURFACE_POOL_FEATURE_SYSTEM_MEMORY)
                                    reply.values[5] |= ExtendedTransportFeatureSystemMemory;
                                if (nativeAllocation_ && (header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION))
                                    reply.values[5] |= ExtendedTransportFeatureNativeAllocation;
                                if (header.features & ASB_SURFACE_POOL_FEATURE_FP16)
                                    reply.values[1] |= TransportFeatureSharedFP16;
                                if (header.features & ASB_SURFACE_POOL_FEATURE_RGB10A2)
                                    reply.values[1] |= TransportFeatureSharedRGB10A2;
                                if ((header.features & ASB_SURFACE_POOL_FEATURE_EXTERNAL_HEAP) &&
                                    MACH_PORT_VALID(heapInbox_) && found->second.device->supportsExternalHeap(reply.values[0]))
                                    reply.values[1] |= TransportFeatureExternalHeap;
                            }
                        } else if (nativeAllocation_&&
                                   operation==DeviceOperation::CreateHeap&&
                                   request.args[7]&&reply.values[1]==request.args[7]) {
                            const auto object=reply.values[0],bytes=reply.values[1];
                            try{
                                auto backing=found->second.device->shareNativeHeap(object,bytes);
                                if(backing&&sharedHeaps_.emplace(object,SharedHeap{message.client,bytes,std::move(backing)}).second){
                                    nativeObject=object;nativeBytes=bytes;
                                }else reply.status=invalidArgument;
                            }catch(const std::bad_alloc &){reply.status=outOfMemory;}
                            if(reply.status){
                                DeviceRequest release{};
                                release.opcode=static_cast<std::uint32_t>(DeviceOperation::ReleaseObject);
                                release.args[0]=object;
                                found->second.device->dispatch(release,{});
                                reply.values[0]=reply.values[1]=0;
                            }
                        } else if (operation == DeviceOperation::CreateQueue) {
                            const auto queue = reply.values[0];
                            // The RPC status carries the Windows PID, whereas
                            // QUEUE_CREATE carries QEMU's DXG process handle.
                            // The live published lease (key) is that handle;
                            // do not conflate identities or weaken binding.
                            if (key > UINT32_MAX || !queueBridge_->registerQueue(message.client, static_cast<std::uint32_t>(key),
                                    message.status,queue, found->second.device->queue(queue)))
                                return false;
                        } else if (operation == DeviceOperation::ExecuteRecordings || operation == DeviceOperation::UpdateSparseMappings ||
                                   operation == DeviceOperation::CopySparseMappings) {
                            if (!queueBridge_->submitted(request.args[0], reply.values[0]))
                                return false;
                        } else if (operation == DeviceOperation::ReleaseMappedBuffer) {
                            for(auto &entry:systemHeaps_)
                                if(entry.second.client==message.client&&entry.second.object==request.args[0])
                                    entry.second.released=true;
                        } else if (operation == DeviceOperation::ReleaseObject) {
                            if(nativeAllocation_)nativeObject=request.args[0];
                            queueBridge_->retire(request.args[0]);
                            if (found->second.device->releasePending()) {
                                for(auto it=pendingPipelines_.lower_bound({message.client,0});
                                    it!=pendingPipelines_.end()&&it->first.first==message.client;++it)
                                    it->second->completion->cancelled.store(true,std::memory_order_release);
                                retiredDevices_.push_back(std::move(found->second));
                                discardPreparedExternalHeaps(message.client);
                                clients_.erase(found);
                            }
                        }
                    }
                }
            }
        }
    } catch (const std::bad_alloc &) {
        reply.status = outOfMemory;
    }
    return completeRpc(message,request.opcode,address,reply,nativeObject,nativeBytes);
}

bool GpuPvRpc::completeRpc(const AsbGpuControlMessage &message,std::uint32_t opcode,std::byte *address,const DeviceReply &reply,
    std::uint64_t nativeObject,std::uint64_t nativeBytes)
{
    if (reply.status || opcode == static_cast<std::uint32_t>(DeviceOperation::CreateDevice) ||
        opcode == static_cast<std::uint32_t>(DeviceOperation::CreateQueue) ||
        opcode == static_cast<std::uint32_t>(DeviceOperation::QueryDeviceInfo)) {
        std::fprintf(stderr, "GPU-PV RPC: pid=%u op=0x%x status=0x%08x\n", message.status, opcode, reply.status);
    }
    std::memcpy(address + offsetof(AsbGpuRpcFrame, reply), &reply, sizeof(reply));
    asb_gpu_barrier();
    reinterpret_cast<volatile AsbGpuRpcFrame *>(address)->completed = message.sequence;
    asb_gpu_barrier();
    auto receipt=message;
    receipt.type=ASB_GPU_CONTROL_COMPLETE;
    receipt.object=reply.status?0:nativeObject;receipt.value=reply.status?0:nativeBytes;
    receipt.status=0;receipt.reserved=0;
    return notify_(receipt);
}

} // namespace asb
