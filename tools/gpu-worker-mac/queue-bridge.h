#pragma once

#include "submission.h"
#include "queue-failure-control.h"
#include <functional>
#include <deque>
#include <memory>
#include <unordered_map>
#include <unordered_set>

namespace asb {

// Windows/KMT sees a native queue timeline, while the new driver owns real
// Metal command buffers and shared events. This is transport glue only.
class QueueBridge {
public:
    using Notify = std::function<bool(const AsbGpuControlMessage &)>;
    QueueBridge(std::uint64_t epoch, Notify notify, SubmissionQueue::CompletionWake wake);
    ~QueueBridge();
    void drain();
    bool registerQueue(std::uint64_t client, std::uint32_t processHandle, std::uint32_t processId,std::uint64_t id,
                       std::shared_ptr<SubmissionQueue> queue);
    bool submitted(std::uint64_t id, std::uint64_t value);
    std::shared_ptr<SubmissionQueue> nativeQueue(std::uint64_t id, std::uint64_t required = 0) const;
    void retire(std::uint64_t id);
    void retireClient(std::uint64_t client);
    bool handle(const AsbGpuControlMessage &message);
    bool poll();
    bool pending() const;
    bool clientFailed(std::uint64_t client) const { return failedClients_.count(client)!=0; }

private:
    struct Publication {
        std::uint64_t reported = 0;
        bool failed = false;
    };
    struct PublicationDependency {
        std::shared_ptr<Publication> producer;
        std::uint64_t value;
    };
    struct WaitPublication {
        std::uint64_t marker;
        std::vector<PublicationDependency> dependencies;
    };
    struct Entry {
        std::shared_ptr<SubmissionQueue> queue;
        std::shared_ptr<Publication> publication = std::make_shared<Publication>();
        std::deque<WaitPublication> waitPublications;
        std::uint64_t client = 0, published = 0, serial = 0;
        std::uint32_t processId=0;
        bool retired = false, proxy = false, failureSent=false, drained=false;
    };
    struct WaitGroup {
        std::uint64_t consumer = 0;
        bool invalid = false;
        std::vector<NativeWait> waits;
        std::vector<PublicationDependency> publications;
        std::vector<std::shared_ptr<SubmissionQueue>> owners;
    };
    struct Future {
        id<MTLSharedEvent> event = nil;
        std::uint64_t consumer=0;
        bool woken = false;
    };
    bool notice(std::uint32_t type, std::uint64_t id, std::uint64_t value,
                std::uint64_t serial = 0);
    bool acceptWait(AsbGpuControlMessage message, const SubmissionResult &result);
    bool createProxy(const AsbGpuControlMessage &message);
    bool nativeWait(const AsbGpuControlMessage &message);
    bool futureWait(const AsbGpuControlMessage &message);
    void failQueue(std::uint64_t id,bool peerKnows);
    std::uint64_t epoch_, releaseSerial_ = 0, releaseAck_ = 0;
    Notify notify_;
    SubmissionQueue::CompletionWake completionWake_;
    std::unordered_map<std::uint64_t, Entry> queues_;
    std::unordered_map<std::uint64_t, WaitGroup> waits_;
    std::unordered_map<std::uint64_t, Future> futures_;
    std::unordered_map<std::uint64_t, std::uint32_t> earlyWakes_;
    std::unordered_set<std::uint64_t> failedClients_;
};

} // namespace asb
