#include "queue-bridge.h"
#include <cstdio>
#include <algorithm>
#include <chrono>
#include <thread>

namespace asb {

QueueBridge::QueueBridge(std::uint64_t epoch, Notify notify, SubmissionQueue::CompletionWake wake)
    : epoch_(epoch), notify_(std::move(notify)), completionWake_(std::move(wake)) {}

QueueBridge::~QueueBridge()
{
    drain();
    for(auto &entry:futures_)[entry.second.event release];
}

void QueueBridge::drain()
{
    for(auto &entry:queues_)entry.second.queue->abort();
    // The channel is being torn down, so unblock pending native waits to
    // let their actual Metal resources retire; no success is published.
    for(auto &entry:futures_)entry.second.event.signaledValue=1;
    bool pending;
    do{
        pending=false;
        for(auto &entry:queues_)pending|=!entry.second.queue->pollAborted();
        if(pending)std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }while(pending);
}

bool QueueBridge::notice(std::uint32_t type, std::uint64_t id, std::uint64_t value,
                         std::uint64_t serial)
{
    return notify_({ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION, type, epoch_,
                    id, value, 0, 0, serial, 0});
}

bool QueueBridge::registerQueue(std::uint64_t client, std::uint32_t processHandle,
    std::uint32_t processId,std::uint64_t id, std::shared_ptr<SubmissionQueue> queue)
{
    if (!client || clientFailed(client) || !processHandle || !id || (id & ASB_GPU_CONTROL_SYNC_QUEUE_TAG) || !queue)
        return false;
    queue->attachCompletionWake(completionWake_);
    Entry state{};state.queue=std::move(queue);state.client=client;state.processId=processId;
    if (!queues_.emplace(id, std::move(state)).second)
        return false;
    return notify_({ASB_GPU_CONTROL_MAGIC, ASB_GPU_CONTROL_VERSION, ASB_GPU_CONTROL_QUEUE_CREATE,
        epoch_, client, id, processHandle, 0, 0, 0});
}

bool QueueBridge::submitted(std::uint64_t id, std::uint64_t value)
{
    auto found = queues_.find(id);
    if (found == queues_.end() || found->second.retired || found->second.publication->failed ||
        !value || value != found->second.published + 1 || value != found->second.queue->submitted())
        return false;
    if (!notice(ASB_GPU_CONTROL_QUEUE_SUBMITTED, id, value))
        return false;
    found->second.published = value;
    return true;
}

std::shared_ptr<SubmissionQueue> QueueBridge::nativeQueue(std::uint64_t id, std::uint64_t required) const
{
    auto found = queues_.find(id);
    if (found == queues_.end() || found->second.retired || found->second.publication->failed || required > found->second.published)
        return nullptr;
    return found->second.queue;
}

void QueueBridge::retire(std::uint64_t id)
{
    auto found = queues_.find(id);
    if (found != queues_.end())
        found->second.retired = true;
}

void QueueBridge::retireClient(std::uint64_t client)
{
    for (auto &entry : queues_)
        if (entry.second.client == client && !entry.second.proxy)
            entry.second.retired = true;
}

void QueueBridge::failQueue(std::uint64_t id,bool peerKnows)
{
    auto found=queues_.find(id);if(found==queues_.end())return;
    const auto client=found->second.client;
    if(client&&!found->second.proxy)failedClients_.insert(client);
    for(auto &entry:queues_){
        auto &state=entry.second;
        if(entry.first!=id&&(!client||state.proxy||state.client!=client))continue;
        if(!state.publication->failed){state.publication->failed=true;state.waitPublications.clear();state.queue->abort();}
        if(entry.first==id&&peerKnows)state.failureSent=true;
    }
}

bool QueueBridge::poll()
{
    for (auto &entry : queues_) {
        auto &state = entry.second;
        if (state.published != state.queue->submitted()) {
            std::fprintf(stderr, "Native queue publication mismatch: queue=%llu client=%llu published=%llu submitted=%llu\n",
                static_cast<unsigned long long>(entry.first), static_cast<unsigned long long>(state.client),
                static_cast<unsigned long long>(state.published), static_cast<unsigned long long>(state.queue->submitted()));
            return false;
        }
        bool ok=state.publication->failed||state.queue->pollCompleted();
        auto complete = state.publication->failed ? state.publication->reported : state.queue->completed();
        while (!state.waitPublications.empty() && state.waitPublications.front().marker <= complete) {
            const auto &wait = state.waitPublications.front();
            if (!std::all_of(wait.dependencies.begin(), wait.dependencies.end(), [](const auto &dependency) {
                return dependency.producer->reported >= dependency.value;
            })) {
                complete = wait.marker - 1;
                break;
            }
            state.waitPublications.pop_front();
        }
        if (complete > state.publication->reported) {
            if(!notice(ASB_GPU_CONTROL_QUEUE_COMPLETED,entry.first,complete))return false;
            state.publication->reported=complete;
        }
        if (!ok) {
            std::fprintf(stderr, "Native queue retirement failed: pid=%u queue=%llu client=%llu reported=%llu submitted=%llu\n",
                state.processId,
                static_cast<unsigned long long>(entry.first), static_cast<unsigned long long>(state.client),
                static_cast<unsigned long long>(state.publication->reported), static_cast<unsigned long long>(state.published));
            failQueue(entry.first,false);
        }
        if (!state.publication->failed && std::any_of(state.waitPublications.begin(), state.waitPublications.end(), [](const auto &wait) {
            return std::any_of(wait.dependencies.begin(), wait.dependencies.end(), [](const auto &dependency) {
                return dependency.producer->failed && dependency.producer->reported < dependency.value;
            });
        })) failQueue(entry.first,false);
        if(state.publication->failed){
            if(!state.failureSent){
                if(!notify_({ASB_GPU_CONTROL_MAGIC,ASB_GPU_CONTROL_VERSION,ASB_GPU_CONTROL_QUEUE_FAILED,
                    epoch_,entry.first,state.publication->reported,ASB_GPU_CONTROL_DEVICE_REMOVED,0,0,0}))return false;
                state.failureSent=true;
            }
            state.drained=state.queue->pollAborted();
        }
        if (state.retired && !state.serial && (state.publication->failed?state.drained:state.publication->reported==state.published)) {
            if (releaseSerial_ == UINT64_MAX ||
                !notice(ASB_GPU_CONTROL_QUEUE_RELEASE, entry.first, state.published, releaseSerial_ + 1)) {
                std::fprintf(stderr, "GPU-PV queue release notification failed: queue=%llu value=%llu\n",
                    static_cast<unsigned long long>(entry.first), static_cast<unsigned long long>(complete));
                return false;
            }
            state.serial = ++releaseSerial_;
        }
    }
    return true;
}

bool QueueBridge::pending() const
{
    for (const auto &entry : queues_)
        if ((entry.second.publication->failed?(!entry.second.drained||!entry.second.failureSent):
            entry.second.published!=entry.second.publication->reported)||(entry.second.retired&&!entry.second.serial))
            return true;
    return false;
}

bool QueueBridge::acceptWait(AsbGpuControlMessage message, const SubmissionResult &result)
{
    message.type = ASB_GPU_CONTROL_NATIVE_WAIT_ACCEPTED;
    message.object = 0;
    if (result.status == SubmissionStatus::Submitted) {
        if (!submitted(message.client, result.completion))
            return false;
        message.status = 0;
        message.value = result.completion;
    } else {
        message.status = ASB_GPU_CONTROL_DEVICE_REMOVED;
        message.value = 0;
    }
    return notify_(message);
}

bool QueueBridge::createProxy(const AsbGpuControlMessage &message)
{
    if (!(message.client & ASB_GPU_CONTROL_SYNC_QUEUE_TAG) || !message.value || queues_.count(message.client))
        return false;
    id<MTLDevice> device = nil;
    auto found = queues_.find(message.object);
    if (found != queues_.end())
        device = [found->second.queue->nativeDevice() retain];
    else
        device = MTLCreateSystemDefaultDevice();
    if (!device)
        return false;
    std::shared_ptr<SubmissionQueue> queue(SubmissionQueue::create(device));
    [device release];
    if (!queue)
        return false;
    queue->attachCompletionWake(completionWake_);
    Entry proxy{};
    proxy.queue = std::move(queue);
    proxy.proxy = true;
    // QEMU already registered the synchronization-only context. Do not
    // generate a duplicate QUEUE_CREATE for its high-bit tagged ID.
    return queues_.emplace(message.client, std::move(proxy)).second;
}

bool QueueBridge::nativeWait(const AsbGpuControlMessage &message)
{
    if (!message.sequence || message.status > 1)
        return false;
    auto &group = waits_[message.sequence];
    if (!group.consumer)
        group.consumer = message.client;
    if (group.consumer != message.client)
        return false;
    auto producer = queues_.find(message.object);
    if (producer == queues_.end() || producer->second.publication->failed || !message.value || message.value > producer->second.published) {
        group.invalid = true;
    } else {
        group.owners.push_back(producer->second.queue);
        group.waits.push_back({producer->second.queue->nativeEvent(), message.value});
        if (producer->second.publication->reported < message.value)
            group.publications.push_back({producer->second.publication, message.value});
    }
    if (!message.status)
        return true; // QEMU publishes the complete ordered dependency group.
    auto consumer = queues_.find(message.client);
    SubmissionResult result{SubmissionStatus::InvalidResource, 0};
    if (!group.invalid && consumer != queues_.end() && !consumer->second.retired && !consumer->second.publication->failed) {
        auto &state = consumer->second;
        if (std::any_of(group.publications.begin(), group.publications.end(), [](const auto &dependency) {
            return dependency.producer->failed && dependency.producer->reported < dependency.value;
        })) {
            group.invalid = true;
        } else {
            const bool track = !group.publications.empty();
            if (track)
                state.waitPublications.push_back({state.published + 1, std::move(group.publications)});
            result = state.queue->submitWaits(group.waits);
            if (track && result.status != SubmissionStatus::Submitted)
                state.waitPublications.pop_back();
        }
    }
    waits_.erase(message.sequence);
    return acceptWait(message, result);
}

bool QueueBridge::futureWait(const AsbGpuControlMessage &message)
{
    auto consumer = queues_.find(message.client);
    SubmissionResult result{SubmissionStatus::InvalidResource, 0};
    if (!message.sequence || consumer == queues_.end() || consumer->second.retired || consumer->second.publication->failed ||
        futures_.count(message.sequence))
        return acceptWait(message, result);
    auto early = earlyWakes_.find(message.sequence);
    if (early != earlyWakes_.end() && early->second) {
        earlyWakes_.erase(early);
        return acceptWait(message, result);
    }
    const bool woken = early != earlyWakes_.end();
    if (woken)
        earlyWakes_.erase(early);
    id<MTLSharedEvent> event = [consumer->second.queue->nativeDevice() newSharedEvent];
    if (!event)
        return acceptWait(message, result);
    event.signaledValue = woken ? 1 : 0;
    try {
        futures_.emplace(message.sequence, Future{event,message.client,woken});
    } catch (...) {
        [event release];
        throw;
    }
    result = consumer->second.queue->submitWaits({NativeWait{event, 1}});
    if (result.status != SubmissionStatus::Submitted) {
        futures_.erase(message.sequence);
        [event release];
    }
    return acceptWait(message, result);
}

bool QueueBridge::handle(const AsbGpuControlMessage &message)
{
    switch (message.type) {
    case ASB_GPU_CONTROL_QUEUE_FAILED: {
        const auto found=queues_.find(message.client);
        if(found==queues_.end()||message.status!=ASB_GPU_CONTROL_DEVICE_REMOVED||
            message.object||message.value||message.sequence>found->second.published)return false;
        failQueue(message.client,true);return true;
    }
    case ASB_GPU_CONTROL_CREATE_SYNC_QUEUE:
        return createProxy(message);
    case ASB_GPU_CONTROL_DROP_SYNC_QUEUE:
        retire(message.client);
        return true;
    case ASB_GPU_CONTROL_NATIVE_WAIT:
        return nativeWait(message);
    case ASB_GPU_CONTROL_FUTURE_WAIT:
        return futureWait(message);
    case ASB_GPU_CONTROL_FENCE_WAKE: {
        // QEMU can resolve a fence before its queued wait is dispatched.
        auto found = futures_.find(message.sequence);
        if (found == futures_.end())
            earlyWakes_.emplace(message.sequence, message.status);
        else {
            // Deferred waits have not been submitted natively. A failed
            // kernel wait cancels them instead of pretending it signaled.
            if(message.status)failQueue(found->second.consumer,true);
            else found->second.event.signaledValue = 1;
            found->second.woken = true;
        }
        return true;
    }
    case ASB_GPU_CONTROL_DROP_FENCE_WAIT: {
        auto found = futures_.find(message.sequence);
        if (found != futures_.end()) {
            if (!found->second.woken)
                return false;
            [found->second.event release];
            futures_.erase(found);
        }
        earlyWakes_.erase(message.sequence);
        return true;
    }
    case ASB_GPU_CONTROL_RELEASE_ACK:
        if (message.sequence < releaseAck_ || message.sequence > releaseSerial_)
            return false;
        releaseAck_ = message.sequence;
        for (auto it = queues_.begin(); it != queues_.end();) {
            if (it->second.serial && it->second.serial <= releaseAck_)
                it = queues_.erase(it);
            else
                ++it;
        }
        return true;
    default:
        return false;
    }
}

} // namespace asb
