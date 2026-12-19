#pragma once

#include "device-protocol.h"
#include "gpu-aperture.h"
#ifdef __APPLE__
#include "../gpu-worker-mac/native-diagnostics.h"
#endif
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace asb {

struct NativePlanarPlacement {
    std::uint64_t chromaOffset,size,alignment;
    static NativePlanarPlacement calculate(std::uint64_t lumaBytes,std::uint64_t lumaAlignment,
                                            std::uint64_t chromaBytes,std::uint64_t chromaAlignment)
    {
        if(!lumaBytes||!chromaBytes||!lumaAlignment||!chromaAlignment||
            (lumaAlignment&(lumaAlignment-1))||(chromaAlignment&(chromaAlignment-1))||
            lumaBytes>UINT64_MAX-(chromaAlignment-1))return {};
        const auto offset=(lumaBytes+chromaAlignment-1)&~(chromaAlignment-1);
        if(chromaBytes>UINT64_MAX-offset)return {};
        return {offset,offset+chromaBytes,std::max(lumaAlignment,chromaAlignment)};
    }
};

inline void applyPoolFeatures(DeviceReply &reply, const AsbSurfacePoolHeader &header, bool nativeAllocation)
{
    if (!(header.features & ASB_SURFACE_POOL_FEATURE_ALPHA8_SHARED))
        reply.values[1] &= ~TransportFeatureSharedAlpha8;
    reply.values[1] |= TransportFeatureSharedFP16 | TransportFeatureSharedRGB10A2;
    reply.values[5] |= ExtendedTransportFeatureWriteCombineMapping;
    if (header.features & ASB_SURFACE_POOL_FEATURE_SYSTEM_MEMORY)
        reply.values[5] |= ExtendedTransportFeatureSystemMemory;
    if (nativeAllocation && (header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_ALLOCATION)) {
        reply.values[5] |= ExtendedTransportFeatureNativeAllocation;
        if (header.features & ASB_SURFACE_POOL_FEATURE_NATIVE_TEXTURE)
            reply.values[5] |= ExtendedTransportFeatureNativeTexture;
    }
    if (header.features & ASB_SURFACE_POOL_FEATURE_SHARED_VIDEO)
        reply.values[5] |= ExtendedTransportFeatureSharedVideo;
}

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

class NativeMemoryAccounts {
    std::unordered_map<std::uint64_t, std::weak_ptr<NativeMemoryAccount>> accounts_;
public:
    void prune()
    {
        for (auto it = accounts_.begin(); it != accounts_.end();) {
            if (it->second.expired()) it = accounts_.erase(it);
            else ++it;
        }
    }

    std::shared_ptr<NativeMemoryAccount> find(std::uint64_t processKey) const
    {
        const auto it = accounts_.find(processKey);
        return it == accounts_.end() ? nullptr : it->second.lock();
    }

    std::shared_ptr<NativeMemoryAccount> acquire(std::uint64_t processKey,
        const std::shared_ptr<AsbGpuBudgetPage> &budget, bool sharedBudget)
    {
        if (!budget) return {};
        if (auto current = find(processKey)) return current;
        prune();
        auto account = std::make_shared<NativeMemoryAccount>(budget, sharedBudget);
        accounts_.emplace(processKey, account);
        return account;
    }
};

class NativeMemoryCharge {
public:
    explicit NativeMemoryCharge(std::shared_ptr<NativeMemoryAccount> account):account_(std::move(account)){}
    ~NativeMemoryCharge();
    NativeMemoryCharge(const NativeMemoryCharge &)=delete;
    NativeMemoryCharge &operator=(const NativeMemoryCharge &)=delete;
    bool resize(std::uint64_t bytes);
    void setResident(bool resident);
    bool shared() const noexcept { return shared_; }
private:
    std::shared_ptr<NativeMemoryAccount> account_;
    std::uint64_t bytes_=0;
    bool resident_=true,shared_=false;
};
using NativeMemoryLease=std::shared_ptr<NativeMemoryCharge>;
using NativeMemoryLeases=std::vector<NativeMemoryLease>;

inline bool NativeMemoryAccount::acquire(std::uint64_t bytes,bool shared)
{
    if ((shared&&!sharedBudget_)||!asb_gpu_budget_acquire(budget_.get(),bytes,shared)) return false;
    (shared?sharedUsed_:used_).fetch_add(bytes,std::memory_order_release);
    return true;
}

inline void NativeMemoryAccount::release(std::uint64_t bytes,bool shared)
{
    (shared?sharedUsed_:used_).fetch_sub(bytes,std::memory_order_release);
    asb_gpu_budget_release(budget_.get(),bytes,shared);
}

inline NativeMemoryCharge::~NativeMemoryCharge()
{
    if (bytes_) {
        if(resident_&&!shared_)account_->residentUsed_.fetch_sub(bytes_,std::memory_order_release);
        account_->release(bytes_,shared_);
    }
}

inline bool NativeMemoryCharge::resize(std::uint64_t bytes)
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

inline void NativeMemoryCharge::setResident(bool resident)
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

inline bool reserveNativeMemory(const std::shared_ptr<NativeMemoryAccount> &account,
                                std::uint64_t bytes,NativeMemoryLease &lease)
{
    if (!account) return true;
    try {
        auto reservation=std::make_shared<NativeMemoryCharge>(account);
        if (!reservation->resize(bytes)) return false;
        lease=std::move(reservation);
        return true;
    } catch (const std::bad_alloc &) { return false; }
}

struct PrivateHeapRanges {
    static constexpr std::uint64_t maximumBytes=UINT64_C(64)*1024*1024;
    static std::uint64_t arenaBytes(std::uint64_t reserved,std::size_t count)
    {
        return std::max<std::uint64_t>(reserved,(maximumBytes/4)<<std::min<std::size_t>(count,2));
    }
    std::uint64_t capacity=0,cursor=0;
    std::size_t live=0;
    mutable std::mutex mutex;
    std::map<std::uint64_t,std::uint64_t> freeRanges;
    bool claim(std::uint64_t bytes,std::uint64_t alignment,std::uint64_t &offset,bool &reused){
        std::lock_guard<std::mutex> lock(mutex);
        for(auto it=freeRanges.begin();it!=freeRanges.end();++it){
            const auto begin=it->first;
            if(begin>UINT64_MAX-(alignment-1))continue;
            const auto aligned=(begin+alignment-1)&~(alignment-1);
            const auto prefix=aligned-begin;
            if(prefix>it->second||bytes>it->second-prefix)continue;
            const auto suffix=it->second-prefix-bytes;
            if(suffix)freeRanges.emplace(aligned+bytes,suffix);
            if(prefix)it->second=prefix;
            else freeRanges.erase(it);
            offset=aligned;++live;reused=true;return true;
        }
        if(cursor>UINT64_MAX-(alignment-1))return false;
        const auto aligned=(cursor+alignment-1)&~(alignment-1);
        if(aligned>capacity||bytes>capacity-aligned)return false;
        if(aligned!=cursor)freeRanges.emplace(cursor,aligned-cursor);
        offset=aligned;cursor=aligned+bytes;++live;reused=false;return true;
    }
    void releaseSpan(std::uint64_t offset,std::uint64_t bytes) noexcept{
        std::lock_guard<std::mutex> lock(mutex);
        --live;
        try{
            auto it=freeRanges.lower_bound(offset);
            if(it!=freeRanges.begin()){
                auto previous=std::prev(it);
                if(previous->first+previous->second==offset){offset=previous->first;bytes+=previous->second;freeRanges.erase(previous);}
            }
            if(it!=freeRanges.end()&&offset+bytes==it->first){bytes+=it->second;freeRanges.erase(it);}
            freeRanges.emplace(offset,bytes);
        }catch(...){}
    }
    bool empty() const {std::lock_guard<std::mutex> lock(mutex);return live==0;}
};

template<class Resource>
class BufferAddressRanges {
public:
    struct Entry {
        std::uint64_t base, end, maxEnd, minLength;
        std::size_t order;
        const Resource *resource;
        std::uint32_t flags;
        bool isolated = false;
    };

    void clear() noexcept { entries_.clear(); }
    void reserve(std::size_t count) { entries_.reserve(count); }

    void add(std::uint64_t address, std::uint64_t offset, std::uint64_t bytes, std::uint32_t flags,
             const Resource &resource)
    {
        if (offset > UINT64_MAX - address || bytes > UINT64_MAX - address - offset) return;
        const auto base = address + offset;
        entries_.push_back({base, base + bytes, base + bytes, bytes, entries_.size(), &resource, flags});
    }

    void build()
    {
        std::sort(entries_.begin(), entries_.end(), [](const Entry &a, const Entry &b) {
            return a.base < b.base || (a.base == b.base && a.order < b.order);
        });
        std::uint64_t end = 0;
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            auto &entry = entries_[i];
            entry.isolated = end <= entry.base && (i + 1 == entries_.size() || entry.end <= entries_[i + 1].base);
            end = std::max(end, entry.end);
        }
        summarize(0, entries_.size());
    }

    const std::vector<Entry> &entries() const { return entries_; }

    const Entry *find(std::uint64_t address, std::uint64_t bytes, std::uint32_t flags = 0) const
    {
        if (bytes > UINT64_MAX - address) return nullptr;
        const Entry *found = nullptr;
        search(0, entries_.size(), address, address + bytes, found, flags);
        return found;
    }

private:
    std::vector<Entry> entries_;

    const Entry *summarize(std::size_t first, std::size_t last)
    {
        if (first == last) return nullptr;
        const auto middle = first + (last - first) / 2;
        auto &entry = entries_[middle];
        const auto absorb = [&](const Entry *child) {
            if (child) {
                entry.maxEnd = std::max(entry.maxEnd, child->maxEnd);
                entry.minLength = std::min(entry.minLength, child->minLength);
            }
        };
        absorb(summarize(first, middle));
        absorb(summarize(middle + 1, last));
        return &entry;
    }

    void search(std::size_t first, std::size_t last, std::uint64_t address, std::uint64_t end,
                const Entry *&found, std::uint32_t flags) const
    {
        if (first == last) return;
        const auto middle = first + (last - first) / 2;
        const auto &entry = entries_[middle];
        if (entry.maxEnd < end || (found && entry.minLength > found->end - found->base)) return;
        if (entry.base <= address) {
            const auto length = entry.end - entry.base;
            if (entry.end >= end && (entry.flags & flags) == flags &&
                (!found || length < found->end - found->base ||
                 (length == found->end - found->base && entry.order < found->order))) found = &entry;
            search(middle + 1, last, address, end, found, flags);
        }
        search(first, middle, address, end, found, flags);
    }
};

using PoolNotify = std::function<bool(const AsbGpuControlMessage &)>;

inline std::uint64_t loadPoolWord(const std::uint64_t &word)
{
#ifdef _WIN32
    const auto value = *reinterpret_cast<const volatile std::uint64_t *>(&word);
    MemoryBarrier();
    return value;
#else
    return __atomic_load_n(&word, __ATOMIC_ACQUIRE);
#endif
}

inline bool validPoolBudget(const AsbSurfacePoolHeader &header, std::uint32_t dataOffset, const AsbGpuBudgetPage &page)
{
    return asb_gpu_budget_valid(&header, dataOffset, &page) && loadPoolWord(page.committed) <= page.capacity;
}

inline bool readPoolHeader(const std::byte *pool, std::size_t bytes, AsbSurfacePoolHeader &header,
                           std::uint32_t *dataOffset = nullptr)
{
    return asb_gpu_read_surface_pool(pool, bytes, &header, dataOffset) && header.bytes == bytes;
}

inline std::uint64_t processIdentity(const std::byte *pool, std::uint32_t processOffset,
                              std::uint32_t pid, std::uint64_t exact = 0)
{
    if (!pool || !pid || !processOffset)
        return 0;
    std::uint64_t newest = 0;
    for (unsigned i = 0; i < ASB_PROCESS_POOL_SLOTS; ++i) {
        auto *entry = reinterpret_cast<const AsbGpuProcessSlot *>(
            pool + processOffset + i * sizeof(AsbGpuProcessSlot));
        const auto key = loadPoolWord(entry->key);
        if (!key || (exact && key != exact))
            continue;
        AsbGpuProcessSlot slot{};
        asb_gpu_read(&slot, entry, sizeof(slot));
        if (slot.key == key && slot.process_id == pid &&
            loadPoolWord(entry->key) == key)
            newest = std::max(newest, key);
    }
    return newest;
}

inline bool textureSurfaceKind(std::uint32_t kind)
{
    return kind == 1 || kind == 2 || kind == ASB_SURFACE_KIND_STAGING;
}

class PoolPin {
public:
    PoolPin(std::shared_ptr<void> owner, const PoolNotify &notify, std::uint64_t epoch)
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
#ifdef _WIN32
        const auto prior = static_cast<std::uint64_t>(InterlockedExchangeAdd64(
            reinterpret_cast<volatile LONG64 *>(&entry_->native_lease), -1));
#else
        const auto prior = __atomic_fetch_sub(&entry_->native_lease, 1, __ATOMIC_ACQ_REL);
#endif
        if ((prior >> 32) != surface_.resource_key || !(prior & ASB_SURFACE_LEASE_COUNT)) {
#ifdef __APPLE__
            asb_gpu_abort();
#else
            std::abort();
#endif
        }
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
        const auto lease=loadPoolWord(entry_->native_lease);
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
        if (!readPoolHeader(pool, bytes, header, &dataOffset_) || header.epoch != epoch_ ||
            !key || slot >= header.slots || entry_)
            return false;
        auto *entry = reinterpret_cast<AsbSurfacePoolEntry *>(
            pool + sizeof(header) + slot * sizeof(AsbSurfacePoolEntry));
        std::uint64_t lease = loadPoolWord(entry->native_lease);
        for (;;) {
            if ((lease >> 32) != key || (lease & ASB_SURFACE_LEASE_CLOSED) ||
                (lease & ASB_SURFACE_LEASE_COUNT) == ASB_SURFACE_LEASE_COUNT)
                return false;
#ifdef _WIN32
            const auto previous = static_cast<std::uint64_t>(InterlockedCompareExchange64(
                reinterpret_cast<volatile LONG64 *>(&entry->native_lease), lease + 1, lease));
            if (previous == lease)
                break;
            lease = previous;
#else
            if (__atomic_compare_exchange_n(&entry->native_lease, &lease, lease + 1, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
#endif
        }
        entry_ = entry;
        surface_.resource_key = key;
        surface_.slot = slot;
        surface_.epoch = epoch_;
        return true;
    }

    bool externalSnapshot(AsbSurfacePoolEntry &snapshot, std::uint64_t length, std::uint32_t flags) const
    {
        if (!entry_ || !length || (length & 65535))
            return false;
        asb_gpu_read(&snapshot, entry_, sizeof(snapshot));
        asb_gpu_barrier();
        const auto lease = loadPoolWord(entry_->native_lease);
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
               surface.row_pitch * asb_surface_rows(surface.format, surface.height) <= surface.bytes &&
               asb_surface_valid_video_layout(&surface) &&
               (staging ? surface.format == 88 && !surface.flags :
                   (!(surface.flags & ~(ASB_SURFACE_EXISTING_SYSMEM | ASB_SURFACE_SIMULTANEOUS_ACCESS)) ||
                    (surface.kind == 1 && surface.flags == (ASB_SURFACE_SIMULTANEOUS_ACCESS | ASB_SURFACE_UNORDERED_ACCESS)))))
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
    PoolNotify notify_;
    std::uint64_t epoch_;
    std::uint32_t dataOffset_ = 0;
};

inline bool decodeSharedBuffer(const DeviceRequest &request, const std::vector<std::byte> &input,
                               AsbStandardSurface &surface)
{
    const auto &args = request.args;
    if (input.size() != sizeof(surface) || args[1] < 2 || args[1] > ASB_D3D_BUFFER_CPU_READ_WRITE ||
        args[6] || args[7] || args[5] > ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR ||
        (args[4] && (args[5] || !args[3] || args[1] != ASB_D3D_BUFFER_CPU_READ_WRITE)))
        return false;
    std::memcpy(&surface, input.data(), sizeof(surface));
    return true;
}

template<std::size_t SliceAlignment, class Service>
DeviceReply openPoolBuffer(Service &device, const DeviceRequest &request, const AsbStandardSurface &surface,
                           const std::shared_ptr<void> &pool, std::size_t bytes, const PoolNotify &notify)
{
    const auto &args = request.args;
    const auto length = args[3] ? args[3] : surface.bytes;
    const bool anchor = args[5] == ASB_D3D_SHARED_BUFFER_ALIGNMENT_ANCHOR;
    const bool aligned = anchor || args[5] == ASB_D3D_SHARED_BUFFER_ALIGNED;
    DeviceReply invalid{};
    invalid.status = 0x80070057;
    if (!length || (length & 65535) || args[2] % (args[4] ? SliceAlignment : 65536) ||
        (!args[3] && args[2]) || args[2] > surface.bytes || length > surface.bytes - args[2] ||
        (aligned && (args[1] != ASB_D3D_BUFFER_CPU_READ_WRITE || args[2] ||
                     !args[3] || surface.bytes - length < 65536)))
        return invalid;
    auto lease = std::make_shared<PoolPin>(pool, notify, request.epoch);
    auto *base = lease->acquireSurface(bytes, surface);
    if (!base)
        return invalid;
    if (args[4])
        return device.importSharedBufferSlice(args[0], args[4], base + args[2], length);
    return device.importSharedBuffer(args[0], base + args[2], aligned ? surface.bytes : length,
                                     length, aligned, std::move(lease), anchor);
}

template<class Lookup>
bool copyMappedPayload(const std::uint64_t (&args)[8], std::vector<std::byte> &payload,
                       std::size_t alignment, Lookup lookup)
{
    if (args[7])
        return false;
    if (!args[2])
        return !args[3] && !args[4];
    if (!payload.empty() || !args[4] || args[3] % alignment || args[4] % alignment || args[4] > payload.max_size())
        return false;
    std::uint64_t length = 0;
    const auto *data = lookup(args[2], length);
    if (!data || args[3] > length || args[4] > length - args[3])
        return false;
    const auto *begin = data + args[3];
    payload.assign(begin, begin + args[4]);
    return true;
}

using RetiredMappings = std::unordered_map<std::uint64_t, std::weak_ptr<void>>;

template<class Release>
bool retireMappedBuffer(RetiredMappings &retired, const DeviceRequest &request,
                        const void *input, DeviceReply &reply, Release release)
{
    const auto &args = request.args;
    const auto bytes = request.dataBytes;
    const bool track = args[1] == 1;
    if (args[1] > 1 || args[2] || args[3] || args[4] || args[5] || args[6] || args[7] ||
        (!track && bytes) || bytes % sizeof(std::uint64_t) ||
        bytes / sizeof(std::uint64_t) > mappedRetirementBatch || (!args[0] && (!track || !bytes)))
        return false;
    std::array<std::uint64_t, mappedRetirementBatch> pending;
    const auto count = bytes / sizeof(std::uint64_t);
    if (count)
        std::memcpy(pending.data(), input, bytes);
    for (std::size_t i = 0; i < count; ++i)
        if (!retired.count(pending[i]))
            return false;
    if (args[0] && !release(args[0], [&](const auto &lifetime) {
        reply.values[0] = lifetime.use_count() == 1;
        if (track && !reply.values[0])
            retired.emplace(args[0], lifetime);
    }))
        return false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto found = retired.find(pending[i]);
        if (found == retired.end() || found->second.expired()) {
            reply.values[1 + i / 64] |= UINT64_C(1) << (i % 64);
            if (found != retired.end())
                retired.erase(found);
        }
    }
    return true;
}

}
